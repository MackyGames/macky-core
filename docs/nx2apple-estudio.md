# NX2Apple study: what to reimplement in `macky-core`

Study requested by the performance rule in the `AGENTS.md` at the org root (`MackyGames/AGENTS.md`, bullet "NX2Apple is the guide for pipelines…"; see also [the rule for macky-core](../../AGENTS.md#performance-rule-translation-must-not-cost-extra)). The goal is to decide, not to summarize: each point says what NX2Apple does, what we do today, the gap and what I would do. Priority: what serves *The Sims 2* (D3D9, 32-bit x86).

The knowledge base (`kb`) does not cover Metal caches or recompilation; this comes only from the sources below and from the `macky-core` code.

## Sources (read-only)

| Alias | Path | What it is |
|---|---|---|
| `NXA` | `~/GitHub/personal-projects/NX2Apple` | Launcher and packaging (SwiftUI, Qt, iOS shell) around nxnative. It does not contain the engine: `AGENTS.md`, "Layout". The `-main`, `-base`, `-pr1471`, `-1518` and `-1546` copies only change game, audio and texture patches (`patches/0073`, `0074`); nothing about pipelines or CPU |
| `ENG` | `~/Library/Application Support/NX2Apple/engine/34a7b06a96d9…-5238bc98ae48/` | nxnative engine (MIT, seedds) in the newest version on disk (Nov 28). The other version (`99224562…`, Nov 20) says the same on these topics with less detail |
| `MNG` | `~/Library/Application Support/NX2Apple/upstreams/macnativegames/` | MacNativeGames (MIT): another engine the launcher can use. It includes **one x86 Windows game** (`windows_games/ra2`, Red Alert 2) |
| `X86R` | `MNG/windows_games/ra2/third_party/x86recomp/` | x86recomp (MIT, JTM-rootstorm, commit `1c90fe3` + MNG changes): static x86/x64 → C++ recompiler with a Win32 runtime. It is the closest peer to our `x86_recomp` |
| nxkit | `~/Library/Application Support/NX2Apple/nxkit/0.16.11/` | Binaries only (`nxb`, `nxkit-host`, `MANIFEST.json`). According to `NXA/BUILDING.md` ("nxkit (Beta)") it is a builder in Rust with its own runtime, Mac only, macOS 26+, that updates itself only with Ed25519-signed releases. No local code: not studied further |

**Key clarification.** NX2Apple does not translate CPU: the Switch is already ARM64. Its "recompilation" is an ARM64 binary rewriter (`ENG/AGENTS.md`, first point; `ENG/docs/reference/rewriter.md`). For x86 CPU, what is useful to us is `X86R`, which lives inside the same ecosystem.

---

## 0. Summary and recommended order

1. **Fix the archive design in `metal_backend.mm` (Sims 2, now).** Today we store `MTLBinaryArchive` *segments*, pass **all** of them to every pipeline and delete the oldest ones past 64. NX2Apple and MNG show that this scales badly (every archive passed to Metal is queried) and deleting violates the rule "nothing is ever evicted". Replacement: a per-user list `pso_user.tsv` + a parallel prepare step before the first frame + archive files **with a `.keys` index** and tiered compaction. Details in [§1](#1-pipelines-and-shaders).
2. **Metal 4 base pipelines + specialization, with a normalized key.** Compile the pipeline once without colour formats or blending (3–5 ms) and specialize it in microseconds. Normalize the key (blend off → factors at zero, RT without format → no mask). Evaluate *vertex pulling* to take the vertex layout out of the pipeline.
3. **Archive robustness.** Every error NX2Apple documented is a crash or a hitch that is going to happen to us: validate the Mach-O before opening, delete files Metal rejects (major macOS version change), do not compile while serializing, clean up the `gpuarchiver-*` folders, invalidate by library bytes and not by translator version.
4. **CPU: take from x86recomp what we are missing.** A list of functions and jump tables per SHA-256 of the `.exe` (complements the coverage map), `GuestSyncPoint` barriers for memory ordering, exact x87 as an oracle, and patches located by function fingerprint for the `.exe` versions of the Sims 2 expansions. Plus a local "build seed" to re-link after updating `macky-core` without reading the game disc again.
5. **Measurable diagnostics.** A summary line every 300 frames with pipeline waits, `[RED]` for what is not implemented, a single registry of environment variables, and a benchmark per game route with variants, medians and input recording.

Packaging (host as the bundle executable, data in nested bundles, signing) is in [§3](#3-packaging-and-distribution); it does not block Sims 2 today.

### Correction to the rule in `MackyGames/AGENTS.md`

The NX2Apple bullet (sub-bullet 3) says "a single pipeline archive regenerated from the list". **That is not what nxnative does on the device.** There is a single archive only in the one made *offline* with `metal-tt` + `metal-pack` and packaged (`ENG/docs/development.md`, "The pipeline archive made offline"). On the user's Mac it writes **one file per flush** (`NNNNN-<n>.mtl4a`), each with its `.keys` index, and compacts them in tiers (`development.md`, "Pipeline bases and the pipeline archive", paragraphs 3–4). MNG does something similar with 8 pipelines per file (`MNG/docs/first-launch-shaders.md`, "管线存档"). What is true: an archive object is written **only once** (Metal does not re-serialize), so nothing ever accumulates on an open archive. I suggest adjusting that bullet when point 1 is implemented.

---

## 1. Pipelines and shaders

### 1.1 What NX2Apple does

**Prewarm lists** (`ENG/docs/development.md`, "Prewarm lists"):
- `pso_user.tsv`, next to the saves. It only grows: one line per shader (`S`), render pipeline (`R`, hex of the `pso_skey` key), compute (`C`) or mesh (`M`). It is written when the game asks for something that was not there.
- `dm/games/<id>/pso_manifest.tsv`: the **seed** in the repo, same syntax, prewarmed before the user's list. Content keys only, no code: a list recorded on one machine works on any other.
- On load, duplicates are discarded, as are keys whose shader does not exist in this version of the game (old lists after an update); the `prewarm done` line counts them.
- The row is written **when the draw asks for it**, not when it finishes compiling (`ENG/docs/reference/shaders.md`, "A pipeline a hybrid draw stood in for listed only once built", `demand_record`). This way, a game shutdown in the middle of compiling does not lose the row.
- The key is **normalized**: blend off clears the factors and an RT without format clears its mask. It applies to live keys and to old rows when reading them (`shaders.md`, "Pipeline keys omit unused colour state", `pso_key_norm`).
- Community mailbox: `scripts/merge_prewarm_seeds.py` merges lists sent by players, checks SHA-256 and keys, and commits per game (`development.md`, "Prewarm lists"). MNG asks the player for permission once and sends rows over HTTPS (`MNG/README.md`, "Let's maintain the shader list together").

**Prepare step** (`development.md`, "The prepare step"):
- With a window, the first command submission (`mtl_sub_begin`) waits until **all** rows are compiled (`warm_prepare` in `dm/gfx/nvn/nvn_mtl.m`).
- Threads = the machine's cores (`hw.activecpu`), *user-initiated* QoS. One task = one shader, one compute or **all the pipelines of one shader pair** (they share a base, so no thread compiles the same base twice).
- It runs **on every launch**, without an "already prepared" stamp: a stamp would skip the step exactly when the system has deleted the Metal cache (macOS update).
- The "Preparing shaders" screen only appears if it has taken more than 0.5 s **and** 0.3 s or more remain. With a warm cache it takes less than a second and does not appear.
- It scales 3–7× with threads, not linearly: Metal's compiler service is shared.

**Bases and archive** (`development.md`, "Pipeline bases and the pipeline archive"):
- Pipelines through `MTL4Compiler`. A **base** leaves the colour attachments (format, blending, mask) unspecialized. Each real pipeline comes from its base by specialization: a few µs versus 3–5 ms. Metal 4 does not ask for a depth/stencil format, so one base serves all of them.
- Exception: a pipeline that rasterizes **without a fragment** goes through `MTLDevice` (Metal 4 requires a fragment with rasterization).
- Each flush has its own compiler and serializer ("epochs", `ArchEpoch`). A flush waits for nobody: the old epoch is written when its compilations return (`shaders.md`, "A compile that does not return stalls every flush and draw"). Measured reason: serializing while another thread compiles **crashes Metal** (3 out of 3 runs in a test; 0 out of 118 with epochs).
- The serializer must capture **binaries only**; with descriptors as well, it writes nothing and gives no error.
- Each file carries a `<file>.keys` index with the key of every pipeline. At launch all indexes are read and the lookup asks **only the file that has the pipeline**; a miss asks none.
- Tiered compaction (fewer than 8, 64, 512, up to 2,000 per file): when a tier exceeds 8 files, its bases are recompiled **from the original functions** (importing from old archives crashes Metal, issue #342) and written into files of 2,000.
- Sweep: if a launch requested everything it may need and a file contributed nothing, it is moved to obsolete. The key includes the library bytes, so a translator or macOS change leaves pipelines unreachable (`arch_sweep`).

**Stand-in pipelines ("hybrid")** (`development.md`, "Hybrid pipelines"): if a pipeline is missing and there is no base, the draw uses the *pulling* pipeline of its pair (it reads the vertices through a per-draw layout block, without a vertex descriptor) while the exact pipeline compiles in the background. Both compute the same positions, with no flicker and no *z-fighting*. Without a stand-in, it compiles and waits. In steady state the GPU time is the same with and without stand-ins (8.98 ms both in BotW).

**Archive made offline** (`development.md`, "The pipeline archive made offline"): `metal-tt` compiles a pipeline script per GPU architecture (`applegpu_g18p`…), in groups of 1,000 that are joined with `metal-pack`. The cache key is the **bytes of each library**, the GPU, the platform, the minimum macOS and the `metal-tt` version, not the translator version (`shaders.md`, "Offline pipeline archive rebuilt after a chain-only update"). A pipeline Apple's compiler cannot encode is isolated by splitting the group in half and is left for the device (`shaders.md`, "A base the GPU compiler cannot encode…").

**Memory cost** (`ENG/docs/reference/memory.md`):
- Metal maps each whole archive and keeps it open for the entire session. BotW: 910 MB in 16 files, footprint +850 MB (`development.md`, "Hybrid pipelines", last paragraph).
- On an external disk, Foundation reads the whole archive into memory instead of mapping it: 3.5 GB of `Malloc Large` in Ocarina. Fix: force mapping during the open ("A pipeline archive on an external drive is read into memory").
- Before opening, check that all archives + a 2 GiB reserve fit in the largest free gap of the address space; if not, go without archives ("Pipeline archives exhaust a restricted task map", `arch_admit`). It matters on iPhone; on Mac there is plenty of room, but the principle applies to our process with 4 GB reserved for the guest.
- Opening a cold archive reads it page by page (8 s for 4.4 GB). Fix: read ahead with `MADV_WILLNEED` in 8 MB chunks in parallel (`shaders.md`, "A bundled pipeline archive read a page at a time when it opens").
- MNG measured `MTLBinaryArchive` (Metal 3 API): when opening a file, Metal copies all its descriptors into a *flatbuffer* that grows almost with the square of the pipelines per file (32 → 1 MB, 1,024 → 777 MB) and is not freed. That is why it uses 8 per file on Mac (`MNG/docs/first-launch-shaders.md`, "管线存档", table of 1/8/32).

**Invalidation**:
- Metal opens an archive **only on the major macOS version it was made with**. A rejected file is deleted along with its index and rebuilt (`shaders.md`, "Pipeline archive files left behind by a major system update", "…made for another major version").
- `MTL4ArchiveImpl::loadFromURL` crashes with a file that is not an archive: `arch_file_ok` checks the Mach-O *load commands* before opening (`development.md`, "The pipeline archive made offline", second-to-last paragraph of `main.m`).
- MNG: if the GPU, macOS or the format changes, it deletes all of `pipelines/` (`identity.json`). If the translator changes, it **does not delete**: `FailOnBinaryArchiveMiss` fails only on the pipelines whose shader changed. Ocarina v27→v28: 18 of 18,661 shaders changed, and before this 19,700 pipelines were rebuilt (`first-launch-shaders.md`, same section).
- Each serializer leaves a `com.apple.gpuarchiver/gpuarchiver-*` folder that Metal never deletes: MNG reached 65,536 folders and 25 GB in one night. They must be cleaned up at launch under an `flock` (`shaders.md`, "Metal's build folders left by pipeline archive flushes"; `first-launch-shaders.md`, same section).

**Metal system cache** (`MNG/docs/first-launch-shaders.md`, "Metal 的缓存"): Metal stores the compiled libraries per *bundle ID*. A process without a bundle uses a shared cache whose key depends **on the length of the path** of the executable: moving the app (for example to `/Applications`) leaves the cache cold. In addition, only one process writes to that shared cache at a time. Practical conclusion: the process that compiles must be the bundle's executable, not a binary launched with `execv`.

### 1.2 What `macky-core` does today

- **Game path** (`src/render_core/metal_backend.mm`):
  - Translated MSL on disk by bytecode hash (`namespace shader_cache`, ~L66).
  - Pipelines through `MTLDevice` (`newRenderPipelineStateWithDescriptor`, ~L3126) with `MTLBinaryArchive` in **segments**: a new one per save, all passed to every lookup (`ReadArchives`, ~L638) and the oldest deleted past `kMaxSegments = 64` (`SegmentPaths`, ~L614).
  - No prewarm list, no prepare step and no per-file index.
  - `PipelineKey` in bytes (~L335): it includes vertex layout, strides, blend, mask, formats and depth. The blend factors are not cleared when blend is off.
- **AOT** (`include/macky/shader_aot.hpp`, `src/render_core/shader_aot.mm`): `ShaderAotPreparer` compiles shaders + pipelines to `MTL4Archive` (or `MTLBinaryArchive`), with a device+OS fingerprint and progress. **Nobody calls it** outside `tests/test_shader_aot.cpp`. Its `AotPipelineEntry` does not carry layout or blend ("Open:" comment in the header), so it does not match the game's key.
- `gpu_metal4.mm` (`GpuCompiler::OpenArchive`/`SerializeArchive`, ~L678) already knows how to use `MTL4Compiler`, `lookupArchives` and specialized functions, but the D3D9 bridge does not use it for pipelines.

### 1.3 Gaps and recommendation

| Topic | NX2Apple | Us | What I would do |
|---|---|---|---|
| Per-user list | `pso_user.tsv`, only grows, row on request | Does not exist | `pso_user.tsv` in `~/Library/Application Support/MackyGames/<Juego>/`, written with `WriteAtomic` or in *append* mode + `fsync`. The row is the normalized `PipelineKey` in hex + the VS/PS hashes. It is written on the miss, before compiling |
| Seed | `pso_manifest.tsv` in the repo | Planned (`shaders/manifest.tsv`, `PLAN.md`) | Same format as `pso_user.tsv`. In `sims2-mac/shaders/`. Recorded with prewarm off by playing the startup, Neighborhood and a lot |
| Preparation | On every launch, parallel, before the first frame, screen only if it takes long | Does not exist | New `PipelinePrewarmer` in `render_core` (used by `metal_backend.mm`, not by the game). It is triggered on the first `Present`/`BeginScene` of the D3D9 bridge, because before that the back buffer format and depth are not known. Threads = `hw.activecpu`, one task per VS/PS pair |
| Archive | File per flush + `.keys` + compaction | Segments without an index, all passed, deleted at 64 | Remove deletion by age (it violates the rule). A `.keys` index per file; pass to Metal **only** the file that has the key. Tiered compaction when there are more than 8 small files, recompiling from the original functions |
| Bases | Unspecialized colour + specialization | Full pipeline per key | Migrate the bridge's pipeline creation to `MTL4Compiler` via `gpu_metal4.mm` (it already has the piece). Base = functions + layout + samples; specialize format, blend and mask. Exception: depth-only pipelines stay on `MTLDevice` |
| Key | Normalized | Not normalized | `NormalizePipelineKey()` before lookup and when reading old rows: blend off → `blend_rgb = blend_alpha = 0`; RT without format → its mask nibble at 0 |
| Vertex layout | Outside the pipeline (*pulling*), stand-in without waiting | Inside the key | Open and measurable decision: D3D9 with FVF and declarations multiplies pipelines. First count in Sims 2 how many keys differ only in layout (`cache_stats`). If it is more than 30 %, do *vertex pulling* (x86recomp already does it in D3D9, `X86R/ARCHITECTURE.md`, "Graphics", point 2) |
| Invalidation | By library bytes + major OS version; delete rejected ones | Name with `kTranslatorVersion`: a translator bump throws everything away | The index key includes the hash of the MSL of each function, not the translator version. On open: validate the Mach-O; if Metal rejects the file, delete it with its `.keys` |
| Serialization | Epochs, never compile while writing | One `archive` per run, saved from the draw thread | One compiler + serializer per epoch; write when its compilations return |
| Metal garbage | Cleanup of `gpuarchiver-*` with `flock` | Not done | Clean up at launch, only if the exclusive lock is held |
| Memory | Admission, forced mapping, read-ahead | Not measured | Log the MB of open archives in the closing summary. Forced mapping only if one day we run from an external disk |
| AOT at install time | Offline per GPU with `metal-tt` | `ShaderAotPreparer` unused | **Do not use `metal-tt`**: it ships with Xcode and the player does not have it. "Preparing the game…" ("Preparando el juego") = the same `PipelinePrewarmer` over the seed, with the progress screen. Unify `AotPipelineEntry` with `PipelineKey` (or delete `ShaderAotPreparer` once the prewarmer covers it) |

**Order** (each step closes with `ctest` and a measurement in Sims 2):
1. Normalize the key and write `pso_user.tsv` on the miss. It only adds, it breaks nothing.
2. A `PipelinePrewarmer` that reads seed + user list and compiles in parallel before the first frame, still on `MTLBinaryArchive`.
3. `.keys` index, remove the deletion at 64, validate and delete rejected files, clean up `gpuarchiver-*`.
4. Migrate to Metal 4 bases with epochs and compaction (this is what the other session is designing in `metal_backend.mm`).
5. Measure whether *vertex pulling* and stand-ins are worth it.

### 1.4 What not to copy

- **Screen without a stand-in pipeline for effects that have no pair.** NX2Apple lets those draws wait. For us it is the same: never skip a draw (fidelity, [directx-arquitectura.md §3.1](directx-arquitectura.md#3-critical-findings-in-the-current-code)).
- **Speculative pipeline prediction** (`pso_pend_kick_next`, budget of 2 guesses). It is complexity for games with thousands of shaders per scene. Sims 2 has few; list + preparation should be enough. Revisit only if measurement shows hitches.
- **Offline `metal-tt` per GPU** and the archive inside the bundle: it requires Xcode and is derived from the game. It goes against "only metadata in the repo".
- **Forced mapping via a *swizzle* of a private `NSData` method.** It is a patch over a private method; only if one day we support running from an external disk.

---

## 2. CPU recompilation

### 2.1 What nxnative does (Switch, ARM64 → ARM64)

- **No ISA translation.** The game's code runs as is and is rewritten only where Apple's kernel requires it: use of `x18`, SVC to the host, jump tables, spin loops (`ENG/AGENTS.md`, point 1; `ENG/docs/development.md`, "How it works" and "Power", "Spin loops").
- **Patches per build.** Fixed addresses are tied to the module's *build ID* (`patches.py` in the profile). For unregistered builds there are **patches by function fingerprint**: size + SHA-256 of the normalized body (relocations removed, direct callees verified). Exactly one match or no change, with a red line (`ENG/docs/reference/rewriter.md`, "Function-matched cuts for unregistered builds").
- **Engine/data separation.** Generic engine in `dm/`. Per game, a profile `dm/games/<id>/` with `game.tsv`, shader tables, prewarm seeds and patches, all without game bytes (`ENG/AGENTS.md`, point "Each game's constants…"). The game's derivatives live in the user's NSP folder, never in the repo or in the home folder.
- **Build seeds and batch refresh** (`NXA/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch`, `dm/tools/build_seed.py`; `NXA/frontend/Sources/NXCore/BuildSeedCache.swift`):
  - After building a game, the derived data is saved in `~/Library/Application Support/nxnative/build-seeds/<id>/`: rewritten modules, packed MSL sources, RomFS identity and `seed.json` with the translator version and `inputs_digest`.
  - When the engine is updated, the launcher rebuilds **without the NSP or keys**. If the translator did not change, it repacks in about 15 s. If it changed, it recompiles from the saved MSL ("prefill").
  - Atomic writing with *staging* and *rollback*, a 32 GB quota and validation against the RomFS identity.
  - "Fast-first batch refresh" (`NXA/CHANGELOG.md`, v1.5.0) applies it to all built games.

### 2.2 What x86recomp does (Windows x86 → C++ → ARM64)

`X86R/README.md` and `X86R/ARCHITECTURE.md`:
- **Purely static.** Ghidra exports `functions.tsv` and `jumptables.tsv`; `recomp_lift` (Zydis) emits C++ per function and basic block; it is compiled and linked with the runtime. "No interpreter, no JIT, no fallback": an indirect jump to an untranslated address is **fatal** and names the VA so it can be added to the *manifest* ("Goals and hard constraints", point 2).
- **What goes into the repo.** The lists of functions and jump tables (addresses only), tied to the SHA-256 of the `.exe` (`MNG/windows_games/ra2/config/symbols/sha256.txt`). `scripts/lift.sh` rejects any other `.exe` and asks for your own to be exported. The translated C++ is generated on the player's Mac and is *gitignored* ("Distribution: users bring their own EXE").
- **Per-game manifest.** `replace <va> <nombre>` to replace functions with hand-written C++ (debug log, frame limiter, UI), `resume`/`setjmp` for non-local exits and extra entries, each line with its reason (`MNG/windows_games/ra2/config/game.manifest`).
- **Accuracy.**
  - Exact 80-bit x87 on Berkeley SoftFloat, tested bit by bit against a real x87. Straight-line x87 sequences run in host *doubles* with guards ("x87 runs").
  - SSE with x86 NaN rules.
  - Oracle tests: every instruction form of the `.exe` runs translated and native from the same state.
  - Flags in a single 32-bit `EFLAGS` so that *store-to-load forwarding* works: −44 % conflicts on Zen 5 ("Lifter", Flags point).
- **Memory ordering on ARM64** ("Memory ordering on weakly ordered hosts"):
  - `lock` and `xchg` → seq_cst atomics (`casal`, `ldaddal`).
  - Every Win32 synchronization call (events, mutex, `WaitFor*`, `Interlocked*`, `CreateThread`, `Sleep`) opens a `GuestSyncPoint` with a seq_cst barrier on entry and on exit.
  - `EnterCriticalSection` runs the XP algorithm over the guest's structure.
  - No per-instruction barrier.
- **Lazy memory for surface Lock**: `PROT_NONE` + page fault so as not to read the GPU on every `Lock` ("Lazy guest memory").
- **Multi-module**: the game's DLLs translated in the same run, each at its preferred base ("Multiple modules").
- **D3D9**: HLE device on `gfx::Device` with a fixed-function *uber-shader*, vertex pulling from a storage buffer and SM1–3 bytecode to GLSL → SPIR-V → MSL. It is "in progress".

### 2.3 What `macky-core` does today

- `X86HybridExecutor` (`include/macky/x86_hybrid.hpp`) **interprets** x86 and loads an ARM64 `.dylib` made by `macky_recomp` (`tools/macky_recomp.cpp`). That `.dylib` translates only the functions that the **coverage map** (`MACKY_COVERAGE`, `include/macky/x86_lifter.hpp`, `CoverageMap`) saw being executed, and compiles with `clang++ -O2` on the user's Mac.
- What is not covered is interpreted (hybrid), as the [CPU rule](../../AGENTS.md#performance-rule-translation-must-not-cost-extra) allows.
- x87 in `double` (`HybridCpuState::st`).
- Memory ordering (TSO) is still "to be confirmed" in [PLAN.md](../PLAN.md#rules-that-apply-to-both).

### 2.4 Gaps and recommendation

1. **Static list in addition to coverage.** Coverage only sees what was played. A Ghidra export (functions + jump tables) per SHA-256 of `Sims2.exe` and of each expansion `.exe` covers what was not played. It is numeric metadata, just as legal as the coverage map. `macky_recomp` would accept `--symbols <dir>` and join the two sources. It goes in `sims2-mac/config/symbols/<sha>/`.
2. **Synchronization barriers.** Adopt the `GuestSyncPoint` model in `src/x86_recomp/x86_shims_sync.cpp` and in `x86_shims_kernel*.cpp`: a seq_cst barrier on entering and leaving every Win32 synchronization primitive, and `lock`/`xchg` as seq_cst in the lifter. It closes the "to be confirmed" in `PLAN.md` without per-instruction barriers. Sims 2 has threads (audio, loading), so it is a priority.
3. **Exact x87 as an oracle, not as the fast path.** Sims 2 is x87. Use x86recomp's SoftFloat model (MIT, can be imported with its licence) **only in `tools/x86_difftest_fp.cpp`** to compare our `double`-based x87. If physics or AI diverge, that is where the test is (fidelity rule).
4. **Patches by function fingerprint.** The Sims 2 expansions change the `.exe`. Manifest entries (`replace`, patches) should be located by size + hash of the normalized body, with "exactly one match or nothing", like `nso_match.py`. It goes in `tools/` + `macky/x86_lifter.hpp`.
5. **Local build seed.** Store the translated C++ sources, the `.o` files and the MSL in `~/Library/Application Support/MackyGames/<Juego>/seed/` with an `inputs_digest`. When `macky-core` is updated: if the lifter did not change, only re-link; if it changed, re-translate from the already imported `.exe`. The `macky_recomp` *work dir* already does half of it (`WriteIfChanged`). What is missing is the stamp and the batch refresh from `macky-store`.
6. **Strict mode for development.** `MACKY_HYBRID_STRICT=1`: the first interpreted block outside the encrypted sections aborts with its VA, like x86recomp's "fatal". It is useful to measure how far we are from "purely static" without changing the production rule.

### 2.5 What not to copy

- **Fatal in production.** Our rule allows hybrid with an on-disk cache; x86recomp has no fallback and dies. Only as a development mode (point 6).
- **Its D3D9 on SDL_GPU + GLSL + SPIRV-Cross.** It is two hops and half done. Ours (bytecode → `macky::ir` → MSL, straight to Metal) already goes further and respects "a single layer".
- **Replacing the whole game with hand-written C++** ("Scaffold, not the destination"). It is a *source port* goal; ours is fidelity to the original binary.
- **nxnative's "recompilation".** It does not apply: it does not translate ISA.

---

## 3. Packaging and distribution

### 3.1 What they do

- **Mac app** (`ENG/docs/development.md`, "A Mac app"):
  - `Contents/MacOS/nxnative` is a C launcher that starts `dmhost` as a **child process with `posix_spawn`**. Measured reason: with `exec` from a script, TCC returned EPERM on external disks.
  - The large data (RomFS, shaders, archive, DLC) go in **nested data bundles** (`PlugIns/<n>.bundle`), signed separately. Signing the Ocarina app (38 GB) went from 7–8 min to ~1 s.
  - APFS clones (`cp -c`). `<app>.partial` is written and replaced at the end. Reuse key by size/times.
  - Ad-hoc or Developer ID signature **without hardened runtime**, because the host maps executable memory. That is why it is not notarized.
  - Saves, `pso_user.tsv` and temporary files in `~/Library/Application Support/nxnative/<id>/`. Log in `~/Library/Logs/nxnative/<id>.log` + `.prev.log`.
- **iPhone**: a shared *shell* app that loads via `dlopen` a signed `DmGame.framework` per game (`glueVersion: 2`). Validated with a probe on a sideloaded iPhone (`NXA/notes/probe-dlopen.md`). Each framework brings its own host, so an engine update does not force rebuilding all of them (`NXA/CHANGELOG.md`, v1.2.0 and v1.5.0).
- **Shaders in the `.img`**: MSL sources as a `DMMSLTR1` *trailer* inside `romfs.img` so that the shell weighs tens of MB (`NXA/CHANGELOG.md`, v1.5.0; `BuildSeedCache.swift`).
- **Signed engine**: the launcher installs the engine from a signed `latest.json`, and nxkit only if `SHA256SUMS.sig` verifies with its Ed25519 key (`NXA/BUILDING.md`, "nxkit (Beta)"; `NXA/CHANGELOG.md`, v1.0.0).

### 3.2 Us and recommendation

| Topic | Gap | What I would do |
|---|---|---|
| Metal cache per bundle | If the game runs in a process without a bundle or launched with `execv`, it falls into the shared cache that depends on the path length | The process that draws must be the `CFBundleExecutable` of the game's `.app` (or a child via `posix_spawn` inside `Contents/MacOS`, never `execv`). Note it in `docs/sintomas.md` once confirmed in Sims 2 |
| Local `.dylib` and signing | `macky_recomp` generates a `.dylib` in Application Support and we load it with `dlopen` | Unlike NX2Apple, **we can use hardened runtime** (there is no JIT). But loading an ad-hoc-signed `.dylib` on the user's Mac requires `com.apple.security.cs.disable-library-validation`. Decide it in `macky-store` before notarizing |
| Slow signing of large apps | Does not apply yet (the game data does not go in the `.app`) | If one day the `.app` carries data, nested data bundles |
| Shared shell | `macky-store` is the library; each game is its own `.app` | Do not copy now. On Mac, one `.app` per game is simpler and there is no sideload restriction |
| Updating the runtime | No plan for refreshing already prepared games | Build seed (§2.4 point 5) + "Preparing the game…" again, in batch from `macky-store` |

**Do not copy:** no hardened runtime / no notarization (we do not need it), the `NSData` *swizzle*, and MNG's daily telemetry ("Counting active players", on by default: it goes against privacy).

---

## 4. Development, diagnostic and measurement tools

### 4.1 What they have

- **Periodic summary in the log**: every 300 frames a `pipelines up to frame` line (pipeline time on the submission thread, archive hits, specializations, draws with a stand-in, **draws that waited and why**), a `power` line (CPU in W and per frame, *wakeups*, thermal) and a `residency set` line (`ENG/docs/development.md`, "Hybrid pipelines", "Power"). `DM_PSO_WAITLOG=1` logs every wait longer than 20 ms with its shader pair.
- **`[RED] `** as the prefix of every line about something unimplemented or wrong (`ENG/AGENTS.md`, "Language").
- **Single registry of variables**: `docs/env_switches.tsv` with all the `DM_*` ones, generated and verified (`NXA/CHANGELOG.md`, v1.5.0).
- **Bench** `scripts/bench.py`: fixed input route, variants (`--variant 'label:KEY=VALUE'`, another host, another archive), repeated runs, **medians with range**, p50/p95/p99, GPU time per frame, captures at fixed moments and a measurement lock (`development.md`, "A benchmark on the Mac").
- **Regression harness** `scripts/regress.py`: compares two revisions across all local games. The report carries only numbers, hashes and normalized `[RED]` lines, with no game data, so it can be pasted into a PR (`development.md`, "The regression harness").
- **Input recording** `DM_REC` and deterministic replay `DM_KEYS` + `DM_DETCLOCK` (`development.md`, "Recording input").
- **Single-frame capture and replay** (`DM_NVN_CAPTURE`, `nvn_replay`), with a pixel diff against the live frame (`development.md`, "Frame capture and replay").
- **GPU per pass**: `DM_NVN_GPUPROF`, Metal captures with `DM_GPU_CAPTURE`, and Apple's performance HUD with `DM_METAL_HUD` (`ENG/docs/settings.md`, "Performance HUD").
- **MNG**: on-screen overlay with key 1 (FPS, timings, shaders compiled on the spot) and `TOTK_STATE_REPORTING` + `metal_perf_report.py` per game state (`MNG/README.md`; `MNG/docs/metal-performance-diagnostics.md`).
- **Symptom index** generated by a script and verified by a test (`ENG/AGENTS.md`, "Where a new finding goes").

### 4.2 Us and recommendation

Today: `devconsole` (`include/macky/dev_console.hpp`: AppKit panel with steps, FPS and stalls), `tools/d3d9_bench.cpp` + [medicion.md](medicion.md), [sintomas.md](sintomas.md) and a cache summary line on close (`metal_backend.mm`, `~Impl`). There are 58 `MACKY_*` variables with no single registry.

What I would do, in order:
1. **Periodic pipeline line** in `metal_backend.mm`: every 300 `Present`s, archive hits and misses, compilations, ms of compilation on the game thread and draws that waited. With `MACKY_PSO_WAITLOG=1`, every wait longer than 20 ms with its VS/PS pair. It is the "zero hitches" metric of [PLAN.md](../PLAN.md#-how-it-is-measured). Also in the `devconsole`.
2. **`[RED] ` prefix** for every fallback, discarded draw or unimplemented API. It tackles finding 1 of [directx-arquitectura.md](directx-arquitectura.md#3-critical-findings-in-the-current-code).
3. **`docs/variables-entorno.tsv`** with every `MACKY_*` (name, type, what it does), plus a test that fails if the code uses one that is not listed.
4. **Bench per game route** in `sims2-mac`: input recording + fixed save + variants + medians of 5 runs, as `medicion.md` asks. It is the way to compare against CrossOver/Sikarugir repeatably.
5. `MTL_HUD_ENABLED` as a documented option (free, Apple provides it).

**Do not copy yet:** capture and replay of full frames (huge for what we need today; Xcode's capture covers Sims 2) and the multi-game harness (useful when there are several live D3D9 games).

---

## 5. Summary of what is not worth copying

| What | Why |
|---|---|
| "A single regenerated archive" as written in `MackyGames/AGENTS.md` | It is not what they do on the device. The correct approach: write once per object, several indexed and compacted files |
| `metal-tt`/`metal-pack` and an archive inside the `.app` | Requires Xcode on the player's Mac and is derived from the game |
| Speculative pipeline prediction | Complexity for thousands of shaders per scene; measure first in Sims 2 |
| *Swizzle* of private methods (`NSData`) | Fragile; only if we support external disks |
| Fatal without fallback (x86recomp) in production | Our rule allows hybrid with an on-disk cache; only as a development mode |
| x86recomp's D3D9 (SDL_GPU, GLSL, SPIRV-Cross) | Two hops and half done; ours is more direct |
| No hardened runtime / no notarization | They need it because of executable memory; we do not |
| Telemetry on by default (MNG) | Privacy |
| Code from GPL reimplementations | x86recomp and MNG read it only as a behaviour reference; so do we. x86recomp, nxnative and MNG are MIT: they can be imported with their licence and notice, but reimplementing while citing the source is preferred |
