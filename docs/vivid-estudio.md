# VIvid study: what is useful for `macky-core` and `gta6-mac`

VIvid runs the Xbox Series build of a game (GTA VI) on Apple Silicon without Wine: the game's x86-64 code in its own process, about 1,000 Windows/Xbox functions reimplemented in Rust, D3D12.X straight to Metal, and shaders GFX10 → DXIL → Metal Shader Converter (MSC). It is the closest thing we have studied to "an Xbox game on Metal 4 with no layers", and that is why it matters to `gta6-mac`. This document decides what we take (always reimplemented, never copied) and what we do not.

The facts, with exact sources (URLs pinned to the commit, and line numbers), are in the KB: `knowledge/vivid/cpu-and-windows-hle.md`, `knowledge/vivid/gpu-pipelines-and-memory.md` and `knowledge/vivid/assets-launcher-and-process.md` (`kb search "vivid"`). Only the decisions are here.

## Source and limits

| Alias | What it is |
|---|---|
| `VIV` | `gta6-mac/referentes/VIvid/` (Deya012/VIvid, formerly gta6-native-macos-metal-rust; commit `5957122b9de041a0927707b840c85ecb964f6afd`, 2026-12-02, GPL-3.0). Read-only: nothing was built or run. Read: `README.md`, `AGENTS.md`, `docs/*.md` (the long ones by section), `registry.rs`, the Swift launcher and `tester-report.sh`. |

Three warnings before reading the rest:

1. **The arm64 recompilation is not in the tree.** The README says "recompiled ahead of time to arm64", but `docs/native-host.md` (line 3) says that today the game's code runs as x86-64 under Rosetta, and the roadmap describes the recompiler as a contributor's branch (PR 115, 85 commits behind) that "lifts to C" the ~440,000 functions in seconds, compiles in ~80 minutes and reaches the intro at 30 fps. That is the project's claim, not verified. The launcher has `Arm64.confirmed = false`: every run uses Rosetta. **For CPU, VIvid is a reference project for interface design, not for implementation.**
2. **The game is not playable.** By its own estimate: ~1 to 3 fps in the world, a dark world with missing pieces, 55 % progress. None of its measurements proves performance "better than Wine".
3. **What the README says about itself is marked as claimed** in the KB.

## 0. Summary: the most useful parts, in order

| # | What | Destination | Priority |
|---|---|---|---|
| 1 | Asset policy with an allowlist and guards (type, 512 KiB, no binaries or long hex, runtime guard, tests that skip without env, `filter-repo` if something slips in) | `tools/` + a hook in every game repo (`gta6-mac` first) | High |
| 2 | Cache key with the converter's identity (path, size, mtime of `libmetalirconverter`) and a folder per translator version with pruning | `render_core` shader cache and "Preparing the game" (*Preparando el juego*) | High |
| 3 | Memory of Metal compiler crashes keyed by (stage DXIL + `kern.osversion`) and a per-frame budget that gets spent | "Preparing the game" and `shader_aot.mm` | High |
| 4 | Our own bundle identifier per architecture/game so Metal caches are not flushed between processes | CMake of each `.app` | Medium (verify first) |
| 5 | Pipelines off the render thread with a per-frame budget, counted "put off", and low-priority prewarm with a thread cap | D3D12/DXGI bridge and prewarm fallback | Medium |
| 6 | Local tester report: log scrubbed of path/user/Mac name, `.gz`, issue template, nothing uploaded; `run-summary` and a `--compare` mode | `tools/macky log` + shared-cache diagnostics export | Medium |
| 7 | GPU memory budget: always log `recommendedMaxWorkingSetSize`; suggested budget = that value minus the title's memory (minimum 1,536 MiB) | `render_core` D3D12/DXGI | Medium |
| 8 | Recompiler contract (guest address = host address, Windows registers from a register file, `gs:` → TEB base register, host PC → guest RIP table) | contrast with `X64HybridExecutor`; nothing new if we already do it | Low (review) |
| 9 | Evidence rule for progress ("a number only goes up with a measurement, a test that fails before and passes after, or paired captures") and `lockf` for one game run at a time | org `AGENTS.md` / `tools/macky` | Low |

## 1. CPU execution

**What VIvid does.** An x86-64 process maps the PE at its preferred base, links imports to Rust and runs under Rosetta. Each thread carries two GS bases: the host's (pthread TSD) and the title's TEB, which the bridge swaps on every crossing with the machdep call `thread_fast_set_cthread_self` (~190 ns each, ~370 ns per crossing). Crossings with floats are written separately as `extern "win64"`. Exceptions are signals (not a Mach port) that build a Windows `CONTEXT` and walk `.pdata`. There is no TSO, flags or SIMD to report: that belongs to the recompiler, which is not there.

**What we take.**
- *Nothing from the Rosetta path.* Our org rule forbids Rosetta and pure JIT.
- *The recompiler contract* (KB, section "The recompiler contract"): it serves as a checklist against our `X64HybridExecutor` and the x86 lifter: is the guest address the host address? Are imports called with the Windows registers read from a register file? Is `gs:[off]` lowered to `[teb_base + off]` with the same offsets (0x30, 0x58, 0x60, 0x68, 0x1480)? Is there a host PC → guest RIP table to deliver exceptions? The last one is exactly the AoM blocker we already have recorded; VIvid only describes it, it does not solve it.
- *The AVX finding:* a masked store (`vpmaskmovd`) that starts in writable memory and ends in a protected page hangs Rosetta. It does not affect us (we do not use Rosetta), but it confirms that a lifter must lower masked stores lane by lane if the game uses them to write over guard pages. Check whether `macky_recomp` does it.

**Difference from us.** We translate statically with a hybrid fallback and already have a lifter; VIvid has a solid host (loader, TEB, SEH over `.pdata`, threads, Xbox physical memory) and the CPU pending. We learn from its host, not from its CPU.

## 2. Windows and Xbox HLE

**What VIvid does.** The registry is a table of modules with the DLL names they serve (with `*` for API-set prefixes) and their exports, declared with a one-line macro; a test fails on duplicate names. Each import is resolved in order: our implementation (always wins), the host function if a policy allows that DLL, a DLL the game ships alongside, and finally a generated stub that names the import when called (`trap` aborts into the debugger, `zero` logs once and returns 0). When each image is linked, the list of unresolved imports is logged at warn level. `victory census` and `run --list-imports` classify without running anything. The title's storage paths are virtual drives mapped to a folder. Host errors are converted to Win32 codes with the `_dosmaperr` table in reverse (an errno collapsed into `ERROR_READ_FAULT` hid the cause of 179 failures).

**What we take** (all of it can be reimplemented):
- *A `trap`/`zero` policy for unimplemented imports* and the warning at link time, if `macky` does not have them: it goes from "hangs in a silent stub" to "says what is missing before calling it". It fits in `src/win32_shims`.
- *A single, shared errno → Win32 code table* for files, dstorage and UCRT, instead of converting at each call site.
- *Tag every assumption as "Guess:"* in the doc next to the code. It fits our main rule ("nothing is invented"): a marked assumption is pending, not an invention.

**Comparison with `tools/macky brechas`.** `brechas <exe>` lists imports against the real shims and does not see COM or `GetProcAddress`. VIvid adds what we are missing: classifying each import as `native (hle|host|title)` or `STUB`, counting the pending ones per DLL, and warning in the link log. Its doc has no dynamic coverage of `GetProcAddress` either.

**What we do not take.** The Xbox surface (`xgameruntime`, `QueryApiImpl`, DirectStorage with physical memory) is specific to Series X; it only goes into `gta6-mac` if the target game is the Xbox build.

## 3. Graphics

**What VIvid does.** D3D12.X → Metal with the title's memory wrapped by `newBufferWithBytesNoCopy` (zero copies, a GPU delta = title + per-region delta, residency with `MTLResidencySet`, primes each pool once at startup). Root signature → top-level argument buffer (slot 2), descriptor heaps as `MTLBuffer`s of 24 bytes per entry (slots 0 and 1), fences → `MTLSharedEvent`. Shaders GFX10 → SSA → structurization (EXEC is removed) → DXIL SM 6.6 → MSC; MSC was chosen over emitting MSL/AIR because MSC already carries D3D12 semantics. Wave64 on 32-lane GPUs: a console wave is two host waves exchanging through group memory.

**Caches and preparation (the most reusable part).**
- *Three on-disk layers:* translations (key = container bytes + options + the translator's build key), converted libraries (key = DXIL + root layout + entry + format + the converter itself by path/size/mtime) and pipeline states in `MTLBinaryArchive`s written only once, never rewritten (Metal lost pipelines when appending to an already written archive: 2 of 16 survived). Limits: 64 small archives and 2 GiB. **It confirms** the NX2Apple rule already in the KB and adds the key with the converter's identity, which the MSC manual does not define.
- *The build key* uses only the lock entries the translator depends on (the first version used the whole lock, and every workspace dependency cooled the cache, issue 334) and the translator's environment switches. The folder is named with the start of the key: a different translator reads nothing old, and old folders are deleted whole. Pruning: the last 3 are kept, never one used in the last hour.
- *Metal compiler crashes:* some pipelines kill the compiler service (`XPC_ERROR_CONNECTION_INTERRUPTED`) and Metal retries ~0.7 s (macOS 27) or ~30 s (macOS 15) per pipeline. VIvid remembers it by (stage DXIL, `kern.osversion`), rejects that pipeline immediately in future runs, and retries only after a macOS update. A crash also spends the remaining frame budget (nine crashes spent 7.3 s of a frame). **We do not have it**: it is the fastest way to save us a blind wait in "Preparing the game".
- *Off the render thread:* every pipeline is converted and compiled on its own threads (as many as cores, the most recently requested first, `shouldMaximizeConcurrentCompilation`); the frame waits only while budget remains (10 s of translation, then 20 ms per pipeline, then nothing); after that the draw is dropped for that frame and counted (`put_off`). Prewarm uses low-priority threads (performance cores minus two). Measured by them on a cold M5 Pro: ~21,600 shaders, ~640 s of CPU. Thread cap because a pool of all cores minus two starved the game itself of CPU on an M5 Max.
- *Warm-up before playing* (`victory translate --cache`): re-translates the containers that earlier runs saved (322 MB for 21,596), on all cores; 67.9 s on an M5 Pro after changing the translator. It does not cover Metal libraries or pipeline states: a run is needed. It is the same design as our "Preparing the game", without a per-user pipeline list or signed seeds.

**Difference from us.** NX2Apple (our guide) builds in parallel, before the first frame, everything a per-user list names. VIvid does not have that list: it recognizes the pipeline when the game asks for it and compensates with a per-frame budget. For pipelines that are not on the list, its per-frame budget is a reasonable fallback; for those that are, we already have them ready before the first frame and it is not needed.

**Memory on 16 GB Macs.** It fails for lack of GPU memory in the world even with the lowest profile: ~13,000 texture copies on the first load (+7.6 GB) on a 16 GB M4, and on a 24 GB M4 Pro, 8.5 GB of copies over 1.7 GB of distinct title memory. Its levers, all off by default: a byte budget for copies (the suggested value comes from `recommendedMaxWorkingSetSize` minus the title's memory, floor 1,536 MiB), dropping the top mip levels (−75 % or −94 % of the texture; blurry up close) and a texture side cap in the launcher presets. Useful data point: the `recommendedMaxWorkingSetSize` of a 16 GB M2 Pro was 12,124 MiB, so a fixed 10 % margin does not warn where it matters. Our test Mac has more (19.07 GB according to `hardware.md`), but a user with 16 GB does hit this: **always logging the value** in the GPU startup line is free.

**What we do not take.** The GFX10 translator (it is RDNA2 and only matters if the game is the Xbox/PS5 build), the EXEC structurization, the "guessed" pipelines (`VICTORY_GUESS_GRAPHICS`, over undocumented register formats) or the wave64 emulator. We already have DXIL → MSC in the D3D12 bridge; VIvid only confirms the same pitfalls (see below).

**MSC/D3DMetal pitfalls that confirm or extend the KB.**
- MSC before 3.0 treats 1D/2D textures as arrays; with 1.1 and 2.1, compute writes to a plain 2D view are lost **without an error**. VIvid rejects a converter older than 3.0 by detecting an export that 3.0 added. A converter bundled with another tool (Unreal 5.6, GPTK) is not usable. Not checked against the 4.0 manual in the KB.
- D3DMetal ignores the sampling bias in compute, leaves 64-bit image atomics at zero even though it advertises support, and stores 24-bit depth as float32. Its shader cache uses the DXIL container hash: with a zero hash on all of them, two shaders of the same size shared an entry.

## 4. Assets, legal, launcher, reports and multi-agent work

**Asset policy (the most reusable part of all of VIvid).** Rule 1: nothing from the game in the repo. Not allowed: assets, the executable or parts of it, derivatives (decompiled code, shader dumps, captures). Allowed: own code, BLAKE3 hashes of the executable and the CodeView GUID, per-build offsets under our own names, byte signatures to locate functions, small interoperability constants, synthetic test data. It is enforced at four levels: `.gitignore`, an **allowlist** in the pre-commit hook (allowed type, < 512 KiB, no binaries or long hex/base64), a runtime guard (every writer of derived data fails if the destination is inside the repo), and tests that read paths from an environment variable, skip if missing, and assert properties, not snapshots. If something slips in: `git filter-repo`, force push, and everyone re-clones. **It is what we most want to copy** (reimplemented in a `tools/` script): our org rule says "metadata only", but I do not see a hook that enforces it.
- **An exception we do not follow:** VIvid versions ~78 KB of BCPack format tables (without them the texture cannot be decoded) by the owner's decision, and says its license does not cover them. We do not: the tables would be bytes derived from the game or from Microsoft. If `gta6-mac` needs them, they are generated locally.
- **Legal:** the README states "no code, assets, keys or SDK files from Microsoft or Apple, ever"; clean analysis from documentation and observation; the user brings their own copy; Apple's converter is installed by the user and loaded through `dlopen` without vendoring anything; GPL-3.0 and provenance credits with author and commit. It is the same stance we already have; nothing changes.

**macOS launcher (Swift).** A SwiftUI app built with only the Command Line Tools; it drives the same scripts as the terminal; checks requirements with their fix (Rosetta, MSC ≥ 3.0, rustup/cargo, binary); a "Loading → In the world" status read from the log (frames, fps, Metal memory); **Stop** sends SIGINT to the process group, then SIGTERM at 10 s and SIGKILL at 20 s, and respects `lockf`; presets as sets of environment variables with an honest validation status ("not measured yet"); "Advanced" shows the variables and copies the run as a terminal command. All the windowless logic lives in a tested library. **What we take:** the "launcher = a thin layer over scripts, with no logic of its own" model and the "In the world" signal read from the log, for the `macky-store` app; the staged shutdown by process group to stop a game. **We do not take** the flow of building with cargo from the app (we distribute signed binaries).

**Tester reports.** `tester-report.sh` copies the log, replaces the user folder, user name and Mac names with placeholders (literal, with word boundaries), compresses it, prints the path, the SHA-256 and a body for the issue (Mac, commit and whether there are local changes, how far it got, profile, converter, `VICTORY_*` variables, run summary). It uploads nothing; it requires the reports folder to be outside the repo; it warns that other personal paths are not scrubbed. **It fits our diagnostics export** from the shared cache: reimplement the local scrubbing and the summary (fps per 64 frames, shader stalls, rejections, discarded work, GPU errors, how it ended) and the before/after `--compare` mode.

**Multi-agent flow (`docs/multi-agent.md`).** One branch per agent in its fork (`vibe/<slug>-<id>`), never push to someone else's, `--force-with-lease` only on your own; claim with `/claim` and a draft PR within 24 h; `lockf` for one game run at a time and `-j6` under `nice`; whoever merges second rebases; no AI attribution lines. We already use worktrees and per-session branches and the "nothing on main" rule. **What we take:** `lockf -k` + `timeout` to serialize game runs when several sessions share a single Mac (the repo already suffers from this with `sims2-mac` and `aomretold-mac`). **We do not take** claiming by `/claim` comment (we have no public issues) or the ban on attribution (our commit instructions require it).

## 5. Published measurements

| Data point | Source | Note |
|---|---|---|
| ~1 to 3 fps in the world (M4 16 GB) | `README.md` L79 | claimed; target 10 and then 30 |
| fps from ~15 to ~7 in 4 min | `docs/ROADMAP.md` L28 | older; ~26,000 texture copies at frame 4096 |
| ~2 fps, 30 min prologue without running out of memory (16 GB) | `apps/launcher-macos/README.md` L47 | the only validation of the presets |
| 21,617 shaders, 636 rejected | `README.md` L70 | claimed |
| ~21,600 shaders, ~640 s of CPU cold, M5 Pro | `docs/native-host.md` L457 | measured by them, not reproduced |
| warm-up of 21,596 containers in 67.9 s | `docs/native-host.md` L458 | M5 Pro, all cores |
| 3,600–4,600 slow translations cold, 0–1 warm | `docs/native-host.md` L454 | ~20 groups of their own runs |
| 12+ GB → ~9.4 GB with per-encoder residency (18 GB) | `docs/native-host.md` L2020 | |
| GPU hang at +92..+112 s in the cinematic | `docs/hang-notes.md` L1-40 | cause open; "MMU interrupt" in one case |

No measurement compares against Wine/D3DMetal: there is no evidence here that their path is faster.

## 6. Against what we already do

| Topic | macky-core today | VIvid |
|---|---|---|
| CPU | Static to ARM64 with a hybrid fallback; never Rosetta or pure JIT | Rosetta today; arm64 on a branch |
| HLE | `macky brechas` by imports against shims | Registry with a resolution order, `trap/zero`, census, warning at link time |
| Graphics | DirectX → Metal 4, one layer, `MTLBinaryArchive` on the legacy path | D3D12.X → Metal with zero copies; MSC; archives written once |
| Preparation | "Preparing the game" with a per-user list and signed seeds | Prewarm on threads + warm-up from saved containers; no list or seeds |
| Game data | Metadata only | Metadata only, except ~78 KB of BCPack tables |
| Distribution | No game bytes | No game bytes; the user builds with cargo |
| Reports | Diagnostics export with consent, and shared cache | Local script with no upload |

## 7. What I could not verify

- That the arm64 recompilation branch exists, builds or runs at 30 fps (only `ROADMAP.md` describes it).
- All fps, timing and memory figures: they come from their docs, not reproduced.
- Whether the converter older than 3.0 really loses the writes; not checked against the 4.0 manual in the KB.
- That `macky_recomp` lowers AVX masked stores lane by lane, and that our D3D12 bridge already logs `recommendedMaxWorkingSetSize` in the startup line (there are references in `metal_backend.mm` and `dxgi_device.cpp`; I did not read whether it is printed).
- Whether our `.app`s share a bundle identifier between arm64 and x86_64 (I did not check the games' CMake files).
- Rust code: only `registry.rs` was read; the implementation of the 1,000 hooks, the GFX10 translator and the shaders were not read.

## 8. Graphics and shaders, read in the code (2026-12-06)

The first pass (sections 1–7) came mostly from VIvid's documentation. This one reads the code and compares each idea with ours, with file and line. It corrects two things above: **VIvid does not use the Metal 4 API** (Metal 3 queues plus `MTLResidencySet`; we do use Metal 4), and the question "does our bridge log `recommendedMaxWorkingSetSize`" is answered: **it does not log it**. The tasks that come out of this are consolidated in [KANBAN.md](../KANBAN.md), section "Gráficos y shaders de VIvid" (VIvid graphics and shaders).

### Shader translation (VIvid, commit 5957122b, read in the code)

KB: `knowledge/vivid/shader-translation.md`. What was already in `gpu-pipelines-and-memory.md`
(library cache key with the converter's identity, prewarm, compiler-crash memory, 3.0 as the
floor) is not repeated.

#### The exact chain

Xbox DXBC container → `DXIL` part with `XDAT`/`xbop` and the GFX10 code compressed with zlib
(`lib.rs` L1-7; the GFX10 is translated, not the bitcode, because the bitcode calls console intrinsics)
→ one-to-one SSA IR (each instruction keeps its opcode; explicit SCC, M0 and EXEC; `ir.rs` L1-18)
→ structurization: masks to per-lane booleans, whatever is not proven stays as a per-instruction `if`
(`structure.rs` L1-25) → resource tracing back to the root parameter (`resource.rs`) → I/O
(`io.rs`) → *lowering* with a retry ladder (`emit/mod.rs` L1288-1298, L1455-1490) →
its own LLVM 3.7 bitcode writer (`bitcode.rs`) → SM 6.6 container with an MD5 `HASH`
(`container.rs`) → translation cache → `RootLayout` without tables → MSC (`msc.rs`, one `IRCompiler`
per conversion) → metallib cache → pipeline. On macOS the DXIL does not go through a validator
(`validator.rs` is Windows only).

**Why DXIL and not MSL:** MSC already carries D3D12 semantics (heaps, binding, waves, mesh); MSL
would require the `metal` compiler at runtime, and AIR is not documented. Plan: "A first, B later and
narrow" (MSL/AIR only for page tables and 64-bit atomics). For us: in D3D9, emitting MSL directly is
correct (SM1–3 has no heaps or waves); in D3D12 the DXIL already comes from the game.

**Watch out for the word "halves":** in VIvid they are the two 32-lane waves of a 64-lane wave, not
16-bit `half`. 16-bit precision is separate (`half_views.rs`, `narrow16`, rejection of
minimum-precision signatures).

#### Table

| idea | VIvid (file) | us (file:line) | status | destination | priority |
|---|---|---|---|---|---|
| One `IRCompiler` per conversion (the manual says it is not reentrant) | `crates/victory-metal/src/msc.rs` L580-620 | a single `compiler_` and a `memory_` with no mutex: `dxil_translator_msc.cpp:145`, `:202-203`, `:283-287`; today the guest uses one thread (`x64_d3d12_bridge.cpp:1358`) | missing | D3D12 | high (before translating in the background) |
| Compatibility flags `SamplerLODBias` + `TextureMinLODClamp` (without them MSC ignores the descriptor entry's bias and clamp) | `msc.rs` L86-95, L616 | `IRCompilerSetCompatibilityFlags` is not called: `dxil_translator_msc.cpp:145-146` | missing | D3D12 | high (goes into the cache key; decide before the cache grows) |
| `BoundsCheck` when D3D12 promises to read 0 out of range | `crates/victory-gpu/src/native/list.rs` L560-567 | no | missing | D3D12 | medium (measure the cost; the manual says every flag costs) |
| NaN/Inf: MSC 4.0 enables the optimization by default; `DisableNanInfOptimization` removes it per shader | VIvid does not set it; manual p. 7 | not set; our D3D9 MSL uses `MTLMathModeSafe` (`metal_backend.mm:357`) | to be decided | D3D12 | low (only with a NaN symptom in AoM) |
| Error text (`IRErrorGetPayload`) in the log and in the reason | `msc.rs` L630-645 | only the code: `dxil_translator_msc.cpp:69-75` | missing | D3D12 | high (cheap; gives the reason only the CLI gives today) |
| Converter version: 3.0 floor | by export (`msc.rs` L253-276) | linked against 4.0.3 headers, `IR_VERSION_*` in the key (`dxil_translator_msc.cpp:175-176`); the identity of the loaded dylib is already in `KANBAN.md:11` | different | D3D12 | low (`static_assert(IR_VERSION_MAJOR >= 3)`) |
| Dual-source as a separate conversion with its own cache entry | `msc.rs` L384-388, L589-600 | no | missing | D3D12 | low (only if AoM uses dual-source blending) |
| Root signature without tables (tables as offsets in constants; heaps indexed directly) | `crates/victory-backend/src/backend.rs` L44-70, `emit/mod.rs` L9-24 | we pass the game's signature with tables (`dxil_translator_msc.cpp:182-203`) | does not apply (they write the DXIL; we do not) | D3D12 | — |
| Bounded heap index and a null view for bad data | `emit/mod.rs` L97-113 | we cannot touch the game's DXIL; equivalent: a heap with spare null entries (handled by the pipelines/textures agent) | different | D3D12 | low |
| Translator identity computed at build time (hash of the sources, excluding tests) instead of a hand-written version | `crates/victory-shader/build.rs` L1-45, `lib.rs` L56-86 | `kTranslatorVersion = 8` by hand: `include/macky/d3d9_shader_translator.hpp:118`, used in `metal_backend.mm:120,145` | different | D3D9 | medium (forgetting to bump the version serves stale MSL) |
| Environment switches that change the translation, inside the key | `emit/mod.rs` L408-431; `shader_cache.rs` L213-251 | the D3D9 translator does not read `getenv` (only `shader_aot.mm:186`, `MACKY_GPU_LEGACY`, outside the translation) | done (not needed) | D3D9 | — |
| Negative cache: the rejection is stored with its reason | `shader_cache.rs` L187-192 | D3D9 only stores successes (`metal_backend.mm:979-983`); D3D12 the same (`dxil_translator_msc.cpp:208-212`) | missing | both | low (D3D9 translates fast; in D3D12 it weighs more) |
| Cache file with a checksum of the contents | `disk.rs` L34-69 (BLAKE3) | D3D12: magic + format + size, no checksum (`dxil_translator_msc.cpp:253-266`); D3D9: recompiles the MSL and discards it if it does not compile (`metal_backend.mm:3329-3339`) | partial | D3D12 | low |
| What the game sees if a shader is rejected | the PSO is created; the draw is dropped and counted per frame (`glue.rs` L3683-3689) | D3D9: `ValidateDevice` fails and the draw returns `INVALIDCALL` so Sims 2 uses its fallback, and the backend falls back to the reference rasterizer (`metal_backend.mm:3321-3326`); D3D12: `E_NOTIMPL` when creating the PSO (`x64_d3d12_bridge.cpp:1325-1327`) | different | D3D12 | high (a D3D12 engine usually treats a failed PSO as fatal) |
| Per-loop iteration limit | 2^14 per entry (`lower.rs` L953-962) | D3D9 caps `rep`/`loop` at 255 (`shader_ir_msl.cpp:586-600`) | done | D3D9 | — |
| 0 × Inf = 0 in the multiplier (select on a zero factor) | `lower.rs` L6376-6389 | the Infs produced by `rcp`/`rsq`/`log`/`pow` are clamped (`shader_ir_msl.cpp:20-54`, `shader_ir_interp.cpp:39-53`); `mul`/`mad`/`dp` are plain products (`shader_ir_msl.cpp:459-464`); `docs/vulkan-proton-referentes.md:81` says "nothing to do" | different | D3D9 | low (optional strict mode only if a NaN shows up with Inf from constants or textures) |
| Denormals, -0 in max/min, median with NaN decided at the bit level | `lower.rs` L6322-6346, L6634-6648 | not modeled (SM1–3 does not require it) | does not apply | — | — |
| Corpus sweep with a per-shader fingerprint (ok/refused/panic/timeout) and a new/regressions/changed output/changed reason comparison | `examples/sweep.rs` L1-5, `tools/corpus/compare.sh` L1-13, `native-host.md` L702-722 | golden table of 55 synthetic shaders (`tests/test_shader_ir.cpp:1-9, 544-577`); we already save the bytecode seen while playing in `<caché>/bytecode/<hash>.bin` (`metal_backend.mm:950-969`), but there is no tool that sweeps it | missing | both | high |
| Test executor for the emitted code | DXIL executor for tests only (`bitcode/execute.rs` L1-4) | CPU interpreter of the IR that also serves in production, and a differential against the GPU with 0 differing pixels (`shader_ir_interp.cpp:1-3`) | done (different, stronger) | D3D9 | — |
| Rejection tests that must keep rejecting | `gfx_refusal_tests.rs` L1-5 | `fail_*` cases in the golden table (`tests/test_shader_ir.cpp:557-562`) | done | D3D9 | — |
| If-conversion, synchronized loops, LDS phase proof and atomics chosen by full EXEC | `docs/shadow-*.md`, `emit/lower/predicate.rs`, `synchronized.rs` | does not apply: AoM arrives as wave-32 DXIL and MSC resolves control flow; D3D9 has no waves or LDS | does not apply | — | — |

#### Proposed tasks for the KANBAN

1. **D3D12, `IRCompiler` per thread** (high): one compiler per call or per thread in
   `MscTranslator`, and a `std::mutex` over `memory_` and `root_sigs_` (`dxil_translator_msc.cpp:145, 283-287`).
   Done when a test translates the same batch from 4 threads with no races (TSan) and the same bytes.
2. **D3D12, compatibility flags** (high): `IRCompatibilityFlagSamplerLODBias |
   IRCompatibilityFlagTextureMinLODClamp` always; the flags go into the key and bump `kCacheFormat` to 2.
   `BoundsCheck` stays behind a measurement in AoM. Done when `ctest` passes and the key changes.
3. **D3D12, readable reason** (high, 1 h): `Describe()` adds the text from `IRErrorGetPayload` and the
   log groups by that text (which today only the second-to-last line of the CLI gives).
4. **D3D12, rejection without breaking the game** (high, Esteban's decision): when MSC rejects a shader,
   return `S_OK` with a PSO marked "rejected", drop its draws/dispatches and count them by
   reason, instead of `E_NOTIMPL` (`x64_d3d12_bridge.cpp:1325-1327`). I would choose this: a failed
   PSO cuts loading short in most D3D12 engines; a missing draw is visible and counted.
5. **Both, corpus sweep** (high): `tools/macky barrer-shaders <carpeta>` that translates each
   `.bin` in `<caché>/bytecode/` (D3D9) or each DXIL in AoM's `.bar` with its captured root signature
   (D3D12) and writes `nombre \t ok|rechazado|cuelgue|tiempo \t huella|motivo \t ms`, plus
   `comparar` with the four groups (new, REGRESSIONS, changed output, different reason). The
   sweeps live outside the repo (they are game data).
6. **D3D9, automatic translator version** (medium): CMake computes a hash of
   `d3d9_shader_translator.cpp`, `shader_ir*.cpp` and their headers and uses it in the key instead of
   `kTranslatorVersion`; the golden table keeps warning when the MSL changes.
7. **Both, negative cache** (low): store the rejection with its reason under the same key.
8. **D3D12, MSC 4.0 NaN/Inf** (low, only with a symptom): try `DisableNanInfOptimization`
   on the AoM shaders that produce NaN.

Already in the KANBAN and not duplicated: converter identity in the key (`KANBAN.md:11`) and
compiler-crash memory (`KANBAN.md:12`).

#### Corrections to the existing KB (`knowledge/vivid/gpu-pipelines-and-memory.md`)

- L44 ("operations that cross halves in divergent code are rejected"): incomplete. In the code
  there is a retry ladder (lanes to the end with EXEC off, lockstep for single-wave groups,
  if-conversion, synchronized loops and LDS phase proofs for several waves); on the shadows corpus
  it recovered 31 of 38 of those rejections.
- L48 ("EXEC is removed by structurization"): true for the fast path; in lockstep and in the
  fallbacks EXEC stays as a predicate on every vector instruction.
- L50 (3.0 floor): the 4.0 manual confirms it (pp. 6-7: before 3.0 every 1D/2D texture was allocated
  as an array; `IRCompatibilityFlagForceTextureArray` exists). The silent loss of writes
  is a VIvid test, not a sentence from the manual.
- L56 (636 of 21,617 rejected, README) and the shadows reports (23 of 19,104 after round 3)
  measure different corpora; they do not contradict each other, but they must not be mixed.
- `knowledge/INDEX.md` needs a row for `vivid/shader-translation.md` (I did not touch it: out of my scope).

### Metal backend and resources (reading VIvid's code at 5957122b)

Source: `crates/victory-metal/src/{metal,gfx,present}.rs`, `crates/victory-gpu/src/native/{glue,host}.rs`, `crates/victory-gpu/src/list.rs`, `docs/{metal-backend,native-host,hang-notes,host-lock-*}.md`. KB: `knowledge/vivid/metal-backend-and-resources.md`.

**What runs in VIvid today, not what is designed:** it does not use the `MTL4*` API. It uses `MTLCommandQueue` queues, `MTLCommandBuffer`s with Metal 3 encoders, `setBytes` in slot 2 and `MTLResidencySet` (macOS 15). While residency is per encoder, it relies on Metal 3 hazard tracking; where the sets hide resources from it, it serializes the queue with an `MTLEvent` between command buffers and an `MTLFence` between encoders. `ResourceBarrier` does nothing on macOS. The title's pools are wrapped lazily (one per pool, the first time the GPU uses it), without priming. Our baseline is newer than theirs: real Metal 4 with `MTL4CommandQueue`, allocators, `MTL4ArgumentTable` and explicit barriers.

| idea | VIvid (file) | us (file:line) | status | destination | priority |
|---|---|---|---|---|---|
| Log `recommendedMaxWorkingSetSize` when creating the device (along with the declared memory and the budget) | `victory-gpu/src/native/glue.rs` L231-262, `victory-metal/src/metal.rs` L598-603 | `gpu_metal4.mm:1453` reads it for DXGI (`dxgi_device.cpp:57-59`); `metal_backend.mm:5331-5338` reads it for `GetAvailableTextureMem`, truncated to 32 bits. Neither path prints it: `metal_backend.mm:2386-2390` only prints the path and the device name, and `gpu_metal4.mm:1112-1180` prints nothing | **missing** (only read) | both | High |
| Periodic memory line: `currentAllocatedSize`, process footprint, set bytes | `metal-backend.md` L460-466, `hang-notes.md` L141-153 | none; `docs/medicion.md` uses Instruments | missing | both | Medium |
| One Metal queue per D3D12 queue, with `MTLSharedEvent` for Signal/Wait | `metal-backend.md` L657-661 | `x64_d3d12_bridge.cpp:1408-1416`: a single `MTL4CommandQueue` executes all queues in submission order; a Wait only the CPU could reach stays `Pending` | different (fine while AoM uses one queue or waits in order) | D3D12 | Low |
| Waits on a value in memory stay on the CPU and the rest of the work continues | `metal-backend.md` L653-656 | does not apply to PC D3D12 (`Wait32BitValueX` does not exist) | does not apply | — | — |
| Barriers: does not translate `ResourceBarrier`; serializes with events and fences | `list.rs` L624-660, `gfx.rs` L2004-2025 | `d3d12_device.cpp:402-424` + `gpu_metal4.mm:743-748`: conservative queue barrier when opening each encoder, and an explicit intra-blit barrier | different (equivalent in effect, already conservative) | both | — |
| Residency: a set per heap only if the Mac has ≥ 32 GiB; otherwise `useResource` limited to the DXIL accesses | `metal.rs` L443-466, `metal-backend.md` L425-440 | `gpu_metal4.mm:1135-1146`, `metal_backend.mm:1104-1116`: one long-lived set on the queue with everything in it | different. Our scale (Sims 2, AoM) is much smaller than 17 GB, so it does not apply today; watch it with AoM on 16 GB | both | Low |
| A single add or remove per allocation in each `commit` of the set (avoids the IOGPUGroupMemory panic) | `metal-backend.md` L407-416, `gfx.rs` L161 | `gpu_metal4.mm:1336-1349`: deferred release requires a `Submit` (which does `commit`) between `AddResident` and `RemoveResident` | **we already do it** (by construction, without a test) | both | Low (add a test) |
| Do not release what only a set or an argument buffer names before the GPU finishes (work mark) | `hang-notes.md` L43-84 | `gpu_metal4.mm:1065-1086` (`deferred` by timeline), comment in `metal_backend.mm:372-377` | we already do it | both | — |
| Title pools through `newBufferWithBytesNoCopy`, no mirrors | `metal.rs` L825-848, `native/host.rs` L2421-2430 | `ddraw_presenter.mm:307` (DDraw does it). `x64_d3d12_bridge.cpp:1340-1356` and `:1508-1531`: `Map` returns a **mirror** in the guest heap; UPLOAD is copied **whole before every `ExecuteCommandLists`** and READBACK after every wait (the code itself notes it as pending) | **missing**, and it breaks the zero-copy rule | D3D12 | High |
| No-copy deallocator that only sets an atomic (runs on a GCD thread) | `metal.rs` L850-885 | `ddraw_presenter.mm:307` uses `deallocator:nil` (the guest owns it) | we already do it (no deallocator) | both | — |
| A pass that cannot be encoded: it is dropped by itself and the command buffer keeps its fence signals | `gfx.rs` L2026-2050 | `d3d12_device.cpp:691-695` drops the draw; signals go through the queue's `signalEvent` (`gpu_metal4.mm:1423`) | we already do it | D3D12 | — |
| GPU fault in a command buffer: log it and pay on the CPU what it owed | `gfx.rs` L2224-2275 | `metal_backend.mm:1131-1136` logs errors with `MTL4CommitOptions addFeedbackHandler` (D3D9). `gpu_metal4.mm:1414-1416` does `commit:count:1` **without options**: on the D3D12 path a GPU fault is invisible | **missing** in D3D12 | D3D12 | High |
| Lost command buffers (no response): give them up as lost after 5/30 s and continue | `gfx.rs` L3070-3125 | `gpu_metal4.mm:1088-1100` (`BeginFrame`) and `:1441-1449` (`Wait`) wait forever and repeat the warning every 5 s | different (no recovery) | both | Low |
| Split long submissions into command buffers of N passes (macOS timeout) | `native-host.md` L2121-2127 | one command buffer per frame or list | missing (the timeout has not been seen with our workloads) | D3D12 | Low |
| 24 B heap entry per type (VA / `gpuResourceID` / metadata) written without the runtime header | `metal-backend.md` L377-395 | `d3d12_device.cpp:177-209`: the heap is a CPU array; "descriptor tables are open in this slice"; `x64_d3d12_bridge.cpp:1157-1163`: `CreateShaderResourceView` and the others are pending and return 0 | missing (covered by the pipelines agent) | D3D12 | Medium |
| Root constants inline in the top-level argument buffer (slot 2, `setBytes`) | `metal-backend.md` L514-526 | `d3d12_device.cpp:718-722`: each root constant goes to a ring block, bound through `MTL4ArgumentTable` | different (valid in Metal 4: there is no `setBytes`) | D3D12 | — |
| A single host lock; read and hash title memory outside the lock; the timer does not take the lock if nothing is pending | `glue.rs` L1-30, L271-297; `host-lock-second-pass.md` L90-106 | The x64 guest is single-threaded (`x64_d3d12_bridge.cpp:1358-1360`); D3D9 with its own mutexes | does not apply to D3D12; D3D9 not measured | D3D9 | Low |
| `nextDrawable` on its own thread; with the window hidden, present without drawing | `present.rs` L44-56, L304-345, L376-440 | `gpu_metal4.mm:1585`, `metal_backend.mm:2581`, `ddraw_presenter.mm:545`: `nextDrawable` on the game thread (Apple: blocks up to 1 s if there is no drawable) | **missing** | both | Medium |
| Vsync and frame pacing | `present.rs`: the layer's default vsync; no frame pacing | the same: nobody sets `displaySyncEnabled` | the same | both | — |
| HDR PQ (BGR10A2 + BT.2100 PQ + EDR) behind a variable | `present.rs` L74-94 | none | missing (no game asks for it) | — | Low |
| Labels on command buffers and encoders; per-encoder execution state only on request (it changes how the GPU runs) | `metal.rs` L36-41 | only queue, event and set labels (`gpu_metal4.mm:1125`, `:1135`) | missing | both | Low |
| Per-pass time with timestamp counters | `pass_time.rs` L1-5 | `docs/medicion.md:151-178` with `xctrace` Metal System Trace | different (ours is enough) | both | — |
| Skip zero-size dispatches, draws and copies (Metal validation rejects them) | `native-host.md` L2152-2160 | `d3d12_device.cpp:730,738` skips empty draws; `CopyBufferRegion` (`:755-759`) does not check `bytes == 0` | partial | D3D12 | Low |
| Unimplemented things: the work is dropped, counted by reason, warned once, and a periodic line summarizes it | `glue.rs` L2036-2054 | `x64_d3d12_bridge.cpp:235-240` (`Pending`: warns once, counts in `PendingCalls()` and returns `E_NOTIMPL` or another HRESULT); in `:455-468` every method without a body is `Pending`. But `d3d12_device.cpp:694` prints **every** skipped draw, and there is no periodic line or summary on exit | partial | D3D12 | Medium |

#### Answers to the two open questions

1. **Do we log `recommendedMaxWorkingSetSize` when the GPU starts?** No. It is only read to report memory to the game: `gpu_metal4.mm:1453` uses it for `DXGI_ADAPTER_DESC1` (`dxgi_device.cpp:58-59`; it also puts the same value in `DedicatedVideoMemory` and in `SharedSystemMemory`, so a game that adds them up sees double), and `metal_backend.mm:5336` uses it for D3D9, truncated to 32 bits. No startup line prints it (`metal_backend.mm:2386-2390`, `gpu_metal4.mm:1112-1180`).
2. **What does our D3D12 bridge do with unimplemented things?** `Pending()` (`x64_d3d12_bridge.cpp:235-240`) prints `[x64 d3d12] pendiente: <método> -> 0x<hr>` **once** per text, counts it in `PendingCalls()` and returns whatever HRESULT the call chooses. A method without a body returns `E_NOTIMPL` (`:455-468`); the views (`CreateShaderResourceView` and friends) return 0 and do nothing (`:1157-1163`); barriers on non-bridged resources are skipped (`:1694`). In the frontend, a draw that cannot be prepared is dropped and added to `skipped_draws_`, but it prints one line **per draw** (`d3d12_device.cpp:691-695`), and nothing summarizes the counters during the session. VIvid does essentially the same (drop without losing the signals) and additionally warns once per reason and prints a periodic line with the counts.

#### Concrete tasks for the KANBAN

1. **gpu: memory line at startup** (High, both). In `GpuDevice::Create` and in `MetalBackend::InitializeHeadless`, print `recommendedMaxWorkingSetSize`, `hw.memsize` and `currentAllocatedSize` in the startup line. For D3D9 the real value is printed; the 32-bit truncation is only for the game. Test: the line shows up in `d3d9_bench`.
2. **gpu_metal4: visible GPU errors** (High, D3D12). Pass an `MTL4CommitOptions` with `addFeedbackHandler` in `GpuDevice::Submit` (`gpu_metal4.mm:1416`), just like `metal_backend.mm:1131`, and label the command buffer (serial and frame). Verify with `MTL_DEBUG_LAYER=1` and `MACKY_GPU_LEGACY=1`.
3. **x64 D3D12 bridge: `Map` without copies** (High, D3D12/AoM). Replace the UPLOAD and READBACK mirror (`x64_d3d12_bridge.cpp:1340-1356`, `:1508-1531`) with an `MTLBuffer` `newBufferWithBytesNoCopy` over a guest block aligned to 16 KiB, i.e. the guest segment backed by the buffer itself. That removes `FlushUploads` and `RefreshReadbacks`. Keep the work-mark rule: the guest block is not freed until the timeline passes the last submission that used it.
4. **D3D12: unimplemented things are summarized instead of flooding the log** (Medium, D3D12). `d3d12_device.cpp:694` must warn once per reason and count, not print every draw. Also, one line every N frames, and another on exit, with `SkippedDraws()` and the `PendingCalls()` totals.
5. **Presentation: `nextDrawable` off the game thread, and hidden window** (Medium, both). Request the drawable on its own thread or, at the very least, skip presentation when `NSWindow.occlusionState` is not visible (`gpu_metal4.mm:1585`, `metal_backend.mm:2581`, `ddraw_presenter.mm:545`). Test by minimizing Sims 2.
6. **Test for the "one add or one remove per commit" rule** of the residency set (Low, both). Create and destroy a buffer without a `Submit` in between and check that both operations are not done in the same `commit`.
7. **Waits that never finish** (Low, both). In `BeginFrame` and in `Wait` (`gpu_metal4.mm:1092`, `:1446`), after ~30 s, log "lost command buffer" once, treat the value as reached and continue. First check whether `signalEvent` on an `MTL4CommandQueue` fires when the previous command buffer failed.
8. **`CopyBufferRegion` with 0 bytes is a no-op** (Low, D3D12), like empty draws.

#### What I did not read

`gfx.rs` in full (7,765 lines: I read command buffer creation, `submit_passes`, recovery, residency and fences, not the encoding of each pass or the `ExecuteIndirect` gate), `native/host.rs` except `pool_buffer`, `victory-gpu/src/host.rs` and `resource.rs` (they are the Windows/D3D12 path, which does not run on macOS), `victory-backend` except what `metal-backend.md` cites, the internals of `residency.rs`/`dense.rs`, and `native/textures.rs` (it belongs to the textures agent). I did not check whether our x64 guest maps the VA to the same host pointer (needed for task 3).

### Pipelines, caches and textures (reading VIvid's code and MetalHorizon's graphics side)

Sources: VIvid `5957122b` (GPL-3.0) and MetalHorizon `e21b54be` (GPL-3.0), read-only, nothing built or run. The facts with pinned URLs are in `knowledge/vivid/gpu-pipelines-and-memory.md` (extended: section "What the code shows"), `knowledge/vivid/textures-and-formats.md` (new) and `knowledge/metalhorizon/rosetta-drm-hitch-and-performance.md` (new section "Shader caches and GPU settings on the native route"). "Us" paths are relative to `macky-core/` unless they say otherwise.

#### What VIvid does, in short

- **Two hosts, two caches.** On the native Metal host: GFX10 → DXIL translations in a content-addressed cache (BLAKE3 of the converter id + manual version + bytes), MSC libraries in `disk.rs` (key = DXIL + entry + root layout + **converter identity: path, size and mtime of the `.dylib`**, plus a literal label changed by hand), and pipelines in many small `MTLBinaryArchive`s, written only once, named by a hash of the GPU name **+ CPU architecture**. On the Wine/D3D12 host: `ID3D12PipelineLibrary` + "early list".
- **No `.keys` index.** Every lookup goes through all loaded archives (up to 64 small ones and 2 GiB) with `FailOnBinaryArchiveMiss`. They compensate with caps and spaced writes (60 s, doubling up to 32 times).
- **Capped lists, not lists that only grow:** first binds 16,384 (prewarm), early list 8,192 with the current run first.
- **"Guessed pipelines" is not prediction:** it is inferring the graphics state without the console's register file. The real pre-warming is: prewarm of translations as each shader is created (threads = performance cores − 2, low priority), pipeline compilation on `pipeline-compile` threads (LIFO: the last request first) and, offline, `translate --cache` (translations only) and `--pipelines` (the game's whole shader pack, only on the Wine host).
- **Per-frame budget:** 10 s from the frame's first new pipeline; then 20 ms per pipeline until one is deferred ("put off"), then zero; a compiler crash spends the rest of the frame.
- **Crash memory:** an empty file `crash-<hash("compiler crash", kern.osversion, stage DXIL)>`; a macOS update forgets it. Pipeline > 60 s: rejected for that run and not archived.
- **Textures:** detiling on the CPU (addrlib tables, MIT; XOR equations generated by a script) to a linear staging buffer and upload; change detection by hashing the title's memory with a scanner thread and probes with a 2 ms budget; BCPack is decompressed to BCn in the DirectStorage layer at load time; identical copies share a texture; optional LRU budget; optional dropping of top mips.
- **MetalHorizon:** frame generation through window capture + `VTLowLatencyFrameInterpolation` (it does not touch the engine); MetalFX is D3DMetal's (`D3DM_ENABLE_METALFX`); vkd3d-proton's cache requires the folder to exist or it recompiles everything; Mesa cache at 4 GB; DXVK reports 3/8 of memory as VRAM.

#### Verified open questions

1. **Bundle identifier and Metal cache across architectures.** `sims2-mac/resources/Info.plist` declares `CFBundleIdentifier = com.mackygames.sims2` and `sims2-mac/CMakeLists.txt:27-38` uses it as `MACOSX_BUNDLE_INFO_PLIST`; it does not set `CMAKE_OSX_ARCHITECTURES`, so the `.app` is single-architecture (arm64, no Rosetta by org rule). **VIvid's problem (arm64 and x86-64 with the same id flushing each other's cache) does not apply to our `.app`.** It does apply to what runs outside a bundle (tests, `d3d9_bench`, `macky_recomp`, a binary launched without an `.app`): without an id they share the Metal cache folder with any other unbundled process. `aomretold-mac` does not have a `CMakeLists.txt` or `Info.plist` yet. Our archive stamp (`src/render_core/metal_backend.mm:682-686`) stores the macOS version + GPU name, without architecture: correct as long as there is only arm64.
2. **KB claim (key with converter identity, and crash memory).** **The code backs it**: identity = `"{path} {len} {mtime}"` (`crates/victory-metal/src/msc.rs:329-331`), part of the key (`msc.rs:386-399`); crash memory in `crates/victory-metal/src/disk.rs:71-88`, keyed by the stage DXIL (`gfx.rs:1912-1923`, `metal.rs:701`). Nuance corrected in the KB: the generic cache `victory-pipeline/src/cache.rs` uses id + a manual numeric version, not path/mtime; the path/size/mtime part is only for the MSC cache.

#### Table

| idea | reference project (file) | us (file:line) | status | destination | priority |
|---|---|---|---|---|---|
| Archives written only once; never append to one already written | VIvid `crates/victory-metal/src/archive.rs:10-14` | `src/render_core/metal_backend.mm:655-660` (D3D9) yes; `src/render_core/shader_aot.mm:740-760,866,888` opens the existing archive, appends and rewrites (exactly what loses pipelines) | done in D3D9; **different** in `shader_aot` (unused, `docs/nx2apple-estudio.md:91`) | delete or rewrite `shader_aot` before using it | Medium |
| `.keys` index per archive and lookup only in the archive that has it | VIvid does not have it (searches all, `archive.rs:1-8`) | `metal_backend.mm:647-653,4120-4135` (D3D9) yes; `src/render_core/gpu/gpu_metal4.mm:644-653` (D3D12) walks all archives | D3D9 better than VIvid; **missing** in D3D12 | D3D12 (AoM) | High |
| Per-user list that only grows + a seed in the bundle | VIvid: lists capped at 16,384/8,192 (`prewarm.rs:17-20`, `library.rs:118,490-496`) | `src/render_core/pso_list.cpp:158-165,228-256`; seed copied into the `.app` in `sims2-mac/CMakeLists.txt:68-73` | done (D3D9); VIvid different and worse for our rule | **missing** for D3D12 | High |
| Parallel preparation step before the first frame | VIvid: `translate --cache` and `--pipelines` offline (`apps/victory/src/warm.rs:1-13`, `prebuild.rs:1-13`) | `metal_backend.mm:3596-3633` (`Prepare`, threads = `hardware_concurrency`, QoS user-initiated) | done (D3D9); **missing** D3D12 | D3D12 | High |
| Prewarm priority: first what the previous run used in its first frames | VIvid `crates/victory-gpu/src/prewarm.rs:1-20` | `Prepare` builds the whole list in file order (`metal_backend.mm:3625-3626`) | different (we block until we have everything) | both, only if the list grows a lot | Low |
| Pipeline missing in game: compile off the render thread with a per-frame budget and a counted "put off" | VIvid `metal.rs:624-676`, `glue.rs:1724-1748`, `prewarm.rs:62-64` | D3D9 compiles synchronously in the draw (`metal_backend.mm:4136-4145`); D3D12 compiles at the first draw of each topology (`frontends/d3d12/d3d12_device.cpp:256-265`) | **missing** | both (D3D12 first: it creates it in `CreateGraphicsPipelineState`, so it can be compiled in the background from there) | Medium |
| LIFO compile queue (the last request first) | VIvid `metal.rs:624-626` | no queue | missing | together with the previous row | Low |
| Compiler-crash memory keyed by (stage DXIL/MSL + macOS build) | VIvid `disk.rs:71-88`, `gfx.rs:1912-1923`; NX2Apple `prebuild_failed.tsv` | nothing (`grep crash` only returns comments) | **missing** | both; D3D12 more exposed (MSC) | Medium |
| 60 s cap per compilation, rejected and not archived | VIvid `archive.rs:783-840` | nothing | missing | both | Low |
| MSC key with the converter's runtime identity | VIvid `msc.rs:329-331,386-399` | `frontends/d3d12/dxil_translator_msc.cpp:169-178`: `IR_VERSION_*` from the build header + deployment target | different (enough if the `.dylib` ships inside the `.app`, `CMakeLists.txt:199-201`; fails if `/usr/local/lib` is updated without recompiling) | D3D12 | Low |
| Reject MSC < 3.0 by a symbol that 3.0 added | VIvid (`gpu-pipelines-and-memory.md`, the `IRCompilerSetFunctionConstantResourceSpace` rule) | linked, no minimum version check | missing | D3D12 | Low |
| Spaced archive writes (60 s, doubling) | VIvid `archive.rs:42-51` | every 10 s or 32 pending (`metal_backend.mm:5123-5126`) + tiered compaction (`metal_backend.mm:661-663`) | different; compaction covers it | — | — |
| Delete old `com.apple.gpuarchiver` folders | NX2Apple | `metal_backend.mm:3570-3596` | done (VIvid does not do it) | — | — |
| Lookup with an empty archive list = miss without calling Metal | VIvid `archive.rs:456-463` | D3D9 attaches nothing if the index does not have it (`metal_backend.mm:4126-4141`) | done | — | — |
| BC4/BC5/BC6H/BC7, RG11B10, RGB9E5 and integer formats in D3D12 | VIvid table in `docs/guessed-pipelines.md:984-1014` | `include/macky/gpu/gpu_types.hpp:27-34` and `gpu/gpu_metal4.mm:105-130`: only BC1-3, no BC4-7 | **missing** | D3D12 (AoM almost certainly uses BC7/BC5) | High |
| BC6H: DXGI 95 (UF16) → `BC6H_RGBUfloat`, 96 (SF16) → `BC6H_RGBFloat` | VIvid `docs/guessed-pipelines.md:1008` | does not exist yet | missing (a pitfall to avoid when adding it) | D3D12 | High (together with the previous row) |
| A4R4G4B4 to `ABGR4Unorm` | VIvid rotates 4 bits of each texel on upload (`textures.rs:621-630`) | texture swizzle, no CPU cost (`metal_backend.mm:2707-2714`) | done, and better | — | — |
| Missing formats: a warning with the name + a per-format size test | VIvid `docs/guessed-pipelines.md:984-986` | `dxgi_device.cpp:148,185` return `DXGI_ERROR_INVALID_CALL` | different | D3D12: log the missing DXGI_FORMAT, once | Medium |
| Capped backup copies | VIvid optional LRU budget (`docs/guessed-pipelines.md:412-432`) | fixed 8 MB cap (`metal_backend.mm:527`) | done (simpler) | D3D9 | — |
| VRAM budget reported to the game | VIvid: `recommendedMaxWorkingSetSize` − title memory (min. 1,536 MiB); MetalHorizon: 3/8 of RAM (`metalhorizon-common.sh:92-94`) | `frontends/dxgi/dxgi_device.cpp:57-59` reports all of `recommendedMaxWorkingSetSize` as dedicated **and** shared | different | D3D12 (AoM on 16 GB Macs) | Medium |
| Console texture detiling, BCPack, addrlib XOR | VIvid `crates/victory-formats/src/{texture,texture_xor,bcpack}.rs` | does not apply: PC D3D9/D3D12 deliver linear data and BCn | does not apply | only `gta6-mac` if it targets the Xbox build | — |
| Change detection by hashing memory with a budget | VIvid `textures.rs:847-856,1133-1179` | D3D9 uploads through `LockRect`/explicit dirty region (`metal_backend.mm:2985-3018`) | does not apply (we know when the game writes) | — | — |
| Frame generation with Apple's interpolation | MetalHorizon `FrameGeneration/*` (capture + `VTLowLatencyFrameInterpolation`) | none | missing; optional | both, as a launcher switch; never for measuring "beating CrossOver" | Low |
| Pipeline cache folder created before startup | MetalHorizon `metalhorizon-common.sh:80-84` | `metal_backend.mm:751,827` creates `pso_archive` when reading or writing | done | — | — |

#### Tasks for the KANBAN

1. **D3D12: pipeline list and "Preparing the game" (AoM).** Reuse `PsoList` with a D3D12 key (hash of each stage's DXIL + root signature + normalized state), record it in `CreateGraphicsPipelineState`, prepare in parallel before the first frame, and write archives with a `.keys` index instead of walking all of them (`gpu/gpu_metal4.mm:644-653`).
2. **D3D12: BC4/BC5/BC6H/BC7 (+ sRGB), RG11B10, RGB9E5 and 8/16/32 integer formats** in `gpu_types.hpp`/`gpu_metal4.mm`/`dxgi::ToGpuFormat`, with a per-element size test and a GPU test of signed and unsigned BC6H; log the unsupported `DXGI_FORMAT` once.
3. **Compiler-crash memory** (both backends): a `crash-<hash(macOS build, stage MSL/metallib)>` file in the cache; `Prepare` and the draw skip it; 60 s cap per compilation.
4. **Pipeline missing in game, off the render thread**: LIFO queue, a wait with a per-frame budget, and a skipped draw with a "put off" counter (D3D12 first; D3D9 after measuring whether there are hitches with the seed).
5. **`shader_aot.mm`**: delete it or redo its legacy path to write only once (today it opens, appends to and rewrites the same archive). Confirm with Esteban before deleting.
6. **DXGI on 16 GB Macs**: do not report all of `recommendedMaxWorkingSetSize` as both dedicated and shared VRAM; try "recommended − process memory" or a fraction, measuring in AoM.
7. **Tools without a bundle**: give `d3d9_bench` and the test binaries that compile pipelines an embedded `Info.plist` (`-sectcreate __TEXT __info_plist`) with their own identifier, so they do not share the Metal cache folder with other unbundled processes.

#### What was not read

`docs/dxmt-metal4-estudio.md` and `docs/nx2apple-estudio.md` only through targeted searches; `texture_tests.rs` only the test names; from `textures.rs` (5,316 lines) the header, probe constants, mips and `to_host`; VIvid's `metal.rs`/`gfx.rs` only the cited stretches; `FrameOverlay.swift`, `FrameGenerationSection.swift` and the `metalhorizon-steam.sh`/`-tool.sh` scripts only skimmed.
