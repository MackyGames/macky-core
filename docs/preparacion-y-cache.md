# Shader preparation and pipeline cache

A single module for "Preparing the game…" (`macky.prepare.title`): translate and compile everything known before playing, remember it on disk and never repeat what already failed. Today it is used by the D3D9 bridge (`metal_backend.mm`), the AOT preparer (`shader_aot.mm`) and the D3D12 path (Metal Shader Converter and Metal pipelines of the x64 bridge).

| Piece | File | What it is for |
|---|---|---|
| Generic module | `include/macky/shader_prep.hpp`, `src/shader_prep/` (`namespace macky::prep`) | Parallel jobs, screen rule, manifest, negative cache, crash memory, D3D9 and DXIL paths |
| AOT preparer | `include/macky/shader_aot.hpp`, `src/render_core/shader_aot.mm` | Write-once pipeline archives (Metal 4 and `MTLBinaryArchive`) |
| D3D9 bridge | `src/render_core/metal_backend.mm` | Per-user pipeline list, preparation step on every launch, archives of 8 |
| Translator identity | `cmake/translator_identity.cmake` → `build/generated/macky/translator_identity.hpp` | Hash of the translator's sources, computed at build time |

## How a game uses it

### D3D9 (the normal case: nothing new to call)

The bridge already does everything inside `MetalBackend`:

1. `SetShaderCacheDir(dir)` (or `MACKY_SHADER_CACHE_DIR`) sets the folder; without it, it uses `~/Library/Application Support/MackyGames/<CFBundleName>/shader_cache`.
2. `SetPrepareProgressCallback(fn)` receives `(done, total)` only when it is worth showing the screen (rule below). The game draws "Preparing the game…" there.
3. `PreparePipelines()` (or the first `SetShaderCacheDir`) runs the preparation step. It runs **on every launch**, with no "ready" marker: if macOS wiped its Metal cache, the marker would skip the step exactly when it is needed.
4. `ShaderCacheStats()` returns the counters; on exit a line `[macky-core] shader cache: ...` goes to stderr.

New variables:

| Variable | Value | Effect |
|---|---|---|
| `MACKY_PSO_ASYNC` | `1` | Compiles on another thread the pipelines that are missing at draw time. Off by default |
| `MACKY_PSO_ASYNC_WAIT_MS` | ms, default `20` | How long a draw waits for its pipeline before it is put off |
| `MACKY_PSO_ARCHIVE_MAX_MB` | MB, default `1024` | Cap for `pso_archive/` before the oldest unused archives are pruned |

`MACKY_PSO_PREPARE=0`, `MACKY_PSO_PREPARE_THREADS` and `MACKY_NO_SHADER_CACHE` stay the same.

### Your own preparation (tools, games without the bridge, D3D12)

```cpp
#include "macky/shader_prep.hpp"
using namespace macky;

// D3D9: bytecode or asm → MSL on disk + manifest.
std::vector<prep::D3D9Input> in = {{"water.vso", "vs", "vs_3_0", "", bytecode}};
prep::D3D9Options opt;
opt.cache_dir = cache;                                   // <cache>/msl/<translator id>/
opt.manifest_path = repo + "/data/shaders_manifest.tsv"; // metadata only: it can be committed
opt.compile = [](const std::string& msl, const std::string& entry) {
    return prep::CompileMslWithMetal(msl, entry);        // optional: check that Metal compiles it
};
opt.run.on_progress = [](uint32_t done, uint32_t total) { /* screen */ };
prep::PrepStats st = prep::PrepareD3D9(in, opt);

// DXIL: containers → metallib in parallel with metal-shaderconverter.
prep::MscCliConverter msc;                       // looks for the CLI: $MACKY_MSC_BIN, PATH, /usr/local/bin, /opt/...
prep::DxilOptions dopt{cache, manifest, {}};
prep::PrepareDxil(dxil_inputs, msc, dopt);       // <cache>/metallib/<converter id>/<sha256>.metallib

// DXIL with the D3D12 runtime's converter (in process): what gets prepared is what the game asks for.
auto translator = d3d12::CreateMetalShaderConverterTranslator(cache);   // the same one the game uses
d3d12::DxilTranslatorConverter conv(*translator);                       // macky/d3d12/dxil_prep_converter.hpp
// each input carries stage ("vs", "ps", "cs"...) and root_signature_blob (the game's RTS0)
prep::PrepareDxil(dxil_inputs, conv, dopt);      // ends up in <cache>/dxil/<key>.mkdx, the game's cache
```

**In-process `PrepareDxil`.** `d3d12::DxilTranslatorConverter` wraps the runtime's `DxilTranslator`: `Convert` calls `Translate` (Metal Shader Converter in the process, one `IRCompiler` per worker thread), `Key()` is `DxilTranslator::TranslationKey` (the same `DxilTranslation::hash` the game computes: whole DXIL, stage, serialized root signature, converter version and settings, library identity) and `Identity()` is the translator's. The output stays in the translator's cache (`OwnsOutput()`), so a new translator over the same folder finds it without converting (`HasTranslation`): zero misses because of a different key. `PrepareDxil` deduplicates by key (same DXIL with another root signature = another entry) and stores its refusals and markers in `<cache>/metallib/id-<16 hex>/` (digested identity: it carries the library path). Test: `tests/test_prep_dxil.cpp`.

**Converter settings in the key.** The ones that change the metallib (MetalHorizon `docs/PASSATION-IA.md:724-726`): dual-source blending, *depth feedback*, integer render-target mask, sample mask. They live in `OutputConfig` (`dxil_translator_msc.cpp`), which is applied before each compilation (the converter resets them after each one) and goes whole into the key (`kCacheFormat` 4). Today none of them is set: they are the converter's defaults, the usual ones. `SetUnorm8RTMask` does not exist in MSC 4.0.3. The key uses the whole DXIL container, not the `HASH` part: a rewritten shader is another key even if nobody updates its `HASH` (the trap MetalHorizon documents for the D3DMetal cache).

**Stage names.** `macky::ShaderStage` (D3D9) and `macky::d3d12::ShaderStage` clash when a file opens both `using namespace`. Use `D3D9ShaderStage` and `DxilShaderStage`; the old names remain as aliases.

Loose pieces for anyone who builds their own step:

- `prep::RunJobs(n, job, opts)`: `hw.activecpu` threads with *user-initiated* QoS, progress on the calling thread, cancellation with `std::atomic<bool>`.
- `prep::ScreenRule`: the screen appears only after 0.5 s and if ≥ 0.3 s remain at the current pace. It never "flickers".
- `prep::Manifest`: sorted TSV `hash, name, stage, profile, size, status, reason`. Cleans absolute paths (`<path>`) and keeps only the file name.
- `prep::NegativeCache`: what already failed, with its reason. It clears itself if the identity of the translator or the tool changes. Crashes, timeouts and pipelines that Metal refused are valid only for the same macOS build.
- `prep::CompileGuard`: crash memory. See the D3D12 section for a complete example.
- `prep::IdentifyTool(path)`: which build of an external tool this is (the Mach-O `LC_UUID`, or the SHA-256 of any other file). Never its path or date: moving, signing or restoring the converter keeps the cache, a new version redoes it.
- `prep::PruneVersionDirs`: keeps the 3 most recent version folders (always the current one).

### D3D12 (wired)

A single `CompileGuard` + `NegativeCache` per cache root, in `<cache>/d3d12_guard/` (next to `pso_archive_d3d12`), opened with `d3d12::OpenD3D12CompileGuard(cache, translator->Identity())` (`d3d12_pso_list.hpp`). The converter and the GPU core share it; the keys carry a prefix:

1. **Launch** (`Bridge::CreateDevice`, `x64_d3d12_bridge.cpp`): opens the guard **before** the preparation step; `RecoverCrashes()` turns the markers left by a dead process into a "crash" verdict (valid only for that macOS build). It is passed to the translator (`DxilTranslator::SetCompileGuard`) and to the compiler (`GpuCompiler::SetCompileGuard`).
2. **Metal Shader Converter** (`MscTranslator::Translate`, key `msc:<hash>`; the hash already includes DXIL, stage, root signature and the converter's `Identity()`): if there is a verdict it does not convert and fails with the stored reason (`prep::RememberedReason`: a refusal keeps its text; a crash says `crashed compiler (remembered)`). Otherwise it converts inside a marker (the converter runs in the process: a crash takes down the game) and stores each refusal with its reason. The header of the negative file carries `kD3D12GuardVersion` and the converter identity: if the library changes, everything is retried. Conversion is synchronous and cannot be interrupted: if it goes past 60 s, a "timeout" is recorded afterwards.
3. **Metal pipeline** (`GpuCompiler::GetPipeline`, key `pso:<PipelineIdentity>`; compute: `GetComputePipeline`, key `cpso:<ComputePipelineIdentity>`): before the archive and the compiler it checks the verdict; if there is none, it compiles on a separate thread inside `guard.Run` and waits at most 60 s (after that it records "timeout" and moves on; a compilation that is still alive blocks writing pipeline archives until it finishes). The asynchronous `MTL4Compiler` call was tried and crashed inside Metal, hence the thread. If Metal **refuses** the pipeline (returns an error), the refusal is stored with Metal's message (`gpu pipeline build failed: <Metal>`) for this macOS build; the next launch does not compile it and the reason is `gpu pipeline build failed (remembered)` (`gpu compute pipeline build failed ...` for compute). Compute PSOs also go through the indexed archive (segments + `.keys`) and through the preparation step.
4. **PSO** (`CreatePipelineStateFromMetallib`): it is the same compilation as point 3, it is not wrapped twice; only the reason is passed along. A PSO with a verdict is created **unusable** with that reason and its draws are discarded and counted (`D3D12DropCounter`), just like a refused shader ("vertex shader rejected: crashed compiler (remembered)").

The preparation step (`PrepareD3D12Pipelines`) counts separately what it skipped because of a verdict (`remembered`) and also builds the compute PSOs from `pso_user_d3d12.tsv` (the `c` line the bridge already wrote), the same way as `CreatePipelineStateFromMetallib`: same library, same `[numthreads]`, same key. Tests: `tests/test_d3d12_msc.cpp` (crash marker → unusable PSO; remembered refusal without reconverting; another tool identity clears it) and `tests/test_prep_dxil.cpp` (Metal refusals in render and compute, compute prepared and served from the archive), without game files.

**D3D9.** `metal_backend.mm` likewise stores the pipelines Metal refuses (at draw time, in asynchronous mode and during preparation) in `pso_guard/negative.tsv`, with the reason `metal pipeline: <Metal>` and the macOS build; the file header carries the D3D9 translator identity, so a new translator retries them. The next launch neither prepares nor compiles them, and the reference rasterizer draws them.

**Measuring.** `macky_prep_bench [--rounds N]` (in `tools/`) builds a list of 34 PSOs (32 render and 2 compute) from the test fixtures and measures `PrepareD3D12Pipelines` cold and warm, the way the bridge runs it.

## One bar for the whole start (`macky::progress`)

`include/macky/progress_plan.hpp`, test `ctest -R progress_plan`. A game shows **one** bar split into the stages of its launch, and supplies only its look.

- **Length = real cost.** Each segment is as long as the median of that stage's last 5 runs on this Mac (a TSV next to the caches). The first run uses the game's defaults, which are measured, never guessed. Lengths are fixed when the plan is created: nothing moves under the player's eyes.
- **A stage already done can stay on the bar, full** (`Plan::Skip` before it begins): The Sims 2 keeps its three stages on every launch, with a single history. The alternative is to leave it out, as Age of Mythology does.
- **A game can keep its second line for itself** (`ScreenParams::brief`): the count joins the status line (`State::count`, `StatusLine`), and the build offers no way to skip it.
- **One history per kind of launch.** A launch that compiles everything and one that finds it done have nothing in common: each keeps its own file (`loading.tsv`, `loading_first.tsv`, `loading_build.tsv`…).
- **Honest numbers.** `Count(done, total)` when there is a real count. `CountLikeLastRun(done)` when the work announces no total (files the guest opens while it starts, `Win32Vfs::FilesOpened()`): the total is what the same stage reached before, and the segment stops at 97 % until the stage really ends. No history and no count: the segment shows activity, never an invented percentage.
- **Never backwards, 100 % only after `Finish()`**, no remaining time until there is evidence. `Cancel()` keeps what is finished; `Fail()` closes the segment and the game goes on. In AoM one pipeline that cannot be prepared (`X64D3d12BridgeConfig::on_prepared`) is enough: the second line says that some graphics are missing and that the player can still play. A verdict remembered from an earlier launch is not announced again.
- **VoiceOver:** `DescribeLoading(window, state)` (`loading_overlay.hpp`) exposes the drawn screen as a progress indicator and reads out a stage when it changes, not every percentage.
- **Reduce Motion** (`ReduceMotionEnabled()`, `MACKY_REDUCE_MOTION=0|1` for tests): no travelling light and no falling pieces; a slow fade shows that a stage without a count is alive.

Two looks use it today:

| Game | Look | Stages |
|---|---|---|
| The Sims 2 | `Style::render` on the CPU over the host's D3D9 device (`sims2-mac`, `src/boot_screen_original.mm`), with the art of the player's own copy | `shaders`, `native` (only when a module is built), `engine` |
| Age of Mythology: Retold | `LoadingOverlay`: a stone wall drawn with Metal over the game's window; it cracks with the progress and opens on the game's first `Present` | `start` (C++ initializers), `graphics` (pipelines), `first_picture` (files) |

`LoadingOverlay` rules: our window opens before the guest starts and becomes the game's first window; sizes the game asks for meanwhile wait until the wall opens (AoMRT starts at 853x480 and grows); `FindWindowMetalLayer` never returns the overlay's layer. Previews without a game: `macky_aom_loading_preview <game folder>` and `sims2_loading_preview <game folder>` (`--png <dir>` for captures; they contain the player's art, so they stay out of git).

## Files on disk

Everything lives outside the `.app`, in the game's cache folder.

```
<cache>/
  pso_user.tsv              the user's pipeline list (grows, never trimmed)
  bytecode/, bytecode_msl/  bytecode seen and its MSL (format 2: stamp with the translator identity)
  negative_msl.tsv          refused translations, with reason
  pso_archive/NNNNN-n.binarchive (+ .keys)   archives of ≤ 8 pipelines, write-once
  pso_guard/negative.tsv, pso_guard/inflight/ the bridge's crash memory
  pso_archive_d3d12/, d3d12_guard/   D3D12 pipeline archives and their crash and refusal memory
  aot_mtl4/, aot_legacy/    AOT preparer segments (+ .keys, validated.keys, negative.tsv, guard/)
  msl/<translator id>/      MSL from PrepareD3D9
  metallib/<converter id>/  metallib from PrepareDxil (in process: only negative.tsv and guard/; the output goes to dxil/)
  dxil/<key>.mkdx           Metal Shader Converter translations from the D3D12 runtime
```

**What can be committed:** metadata only. The `prep::Manifest` manifest, the community `AotManifest` (`<game>-mac/shaders/manifest.tsv`) and the `PsoList` seed list (hashes and pipeline state). **Never** MSL, bytecode, metallib or pipeline archives: they depend on the GPU and on macOS and they contain the game's bytes. It is the same rule as the shared cache (`AGENTS.md`).

## What improved and where it comes from

| Improvement | Where | Source (KB) |
|---|---|---|
| Preparation step on every launch, with no "ready" marker; `hw.activecpu` threads, *user-initiated* QoS | `prep::RunJobs`, `metal_backend.mm` | `macky-core:nx2apple/pipelines-and-prewarm#the-prepare-step` |
| Screen rule 0.5 s / ≥ 0.3 s remaining | `prep::ScreenRule` | `macky-core:nx2apple/pipelines-and-prewarm#the-prepare-step` |
| Translator identity = hash of its sources at build time, without bumping a version by hand | `cmake/translator_identity.cmake`, `D3D9TranslatorIdentity()` | `macky-core:vivid/shader-translation#translation-cache-keys-and-refusals` |
| The identity goes into the MSL on disk and into the stamp of the pipeline archives | `shader_cache` (format 2), `ArchiveStamp` | same |
| Negative cache: a refusal is stored with its reason and is not retranslated | `prep::NegativeCache`, `negative_msl.tsv` | `macky-core:vivid/shader-translation#translation-cache-keys-and-refusals` |
| External tool identity (its build, not its path or date) in the key | `prep::IdentifyTool`, `MscCliConverter::Identity` | `macky-core:vivid/gpu-pipelines-and-memory#pipeline-shader-and-library-caches-on-disk` |
| Crash memory per pipeline + macOS build; 60 s cap | `prep::CompileGuard`, `pso_guard/`, AOT `guard/` | `macky-core:vivid/gpu-pipelines-and-memory#pipelines-off-the-render-thread-prewarm-and-warm-up` |
| Pipelines off the render thread, draws put off and counted (optional) | `MACKY_PSO_ASYNC`, counters `put_off`, `timeouts` | same |
| Write-once archives with a `.keys` index; stamp that does not match → discarded | `shader_aot.mm`, `metal_backend.mm` | `macky-core:nx2apple/pipelines-and-prewarm#pipeline-archive-files` |
| Pruning: archives unused for more than 14 days (30 in AOT) or above the size cap | `PruneArchives`, `AotPruneOptions` | same |
| DXIL → metallib in parallel with `metal-shaderconverter`, with a time cap per process | `prep::PrepareDxil`, `MscCliConverter` | `macky-core:metal-shader-converter/measured-dxil-conversion#throughput` |
| Common TSV manifest, sorted and without paths | `prep::Manifest` | Org base rule (metadata only) |

## Decisions and costs

- **Translator identity in the archive stamp.** A translator change rebuilds every pipeline archive on the next launch (one cold preparation). I chose this because pipeline identities already carry the MSL hash, but a change that alters the meaning without altering the bytes cannot reuse an old archive. The cost is a single preparation per update.
- **The 60 s cap only applies to asynchronous mode.** A synchronous Metal compilation cannot be interrupted; there only the crash memory remains.
- **`MACKY_PSO_ASYNC` off by default.** With preparation on every launch, a pipeline miss while playing is rare; putting off draws changes what is seen in the first frame of a new pipeline. It is turned on for measuring.
- **While asynchronous compilations are in progress no archive is serialized** (Metal crashes if it serializes while compiling): `Flush` leaves it for later and `Shutdown` waits up to 60 s.
- **Metal 4 in AOT:** one compiler and one serializer per group of 8, because the serializer captures everything its compiler compiles.
- **The usage `touch`** only moves the mtime of archives older than one day, once per session: a freshly written archive is not written again.

## Pending

- In-process `PrepareDxil` exists (`DxilTranslatorConverter`); a D3D12 game (`aomretold-mac`) still has to call it with its containers and the RTS0 of each one. PSO preparation stays in `PrepareD3D12Pipelines`.
- Refusals of D3D9 pipelines are stored, but the test only covers reading verdicts (there is no D3D9 pipeline that Metal refuses on purpose).
- Migrate `sims2-mac` and `aomretold-mac` to this module (their repos were not touched).
- Shader sweep from the console (`tools/macky`) and a LIFO queue for asynchronous compilation (VIvid compiles the last request first).
