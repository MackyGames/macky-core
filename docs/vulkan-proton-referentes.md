# Proton's graphics stack and its Mac peers: what is useful to us

Study of DXVK (D3D8/9/10/11 → Vulkan), vkd3d-proton (D3D12 → Vulkan), MoltenVK (Vulkan → Metal) and DXMT (D3D10/11/12 → Metal), read in read-only clones in `macky-core/referentes/` (nothing compiled). It complements, without repeating, [directx-arquitectura.md](directx-arquitectura.md), [dxmt-metal4-estudio.md](dxmt-metal4-estudio.md), [d3d9-brechas.md](d3d9-brechas.md) and [nx2apple-estudio.md](nx2apple-estudio.md).

**Commits read (2026-11-30):** DXVK `a541938`, vkd3d-proton `020fc94`, MoltenVK `5189f8d`, DXMT `f0f9000`, Proton `e78e123` (branch `proton_11.0`).

**The facts with a source (file and line on GitHub) are in the KB**, not here: `kb search "<tema>"` from `macky-core`:

| KB file | What it has |
|---|---|
| [knowledge/directx/dxvk-d3d9.md](../knowledge/directx/dxvk-d3d9.md) | Ordered command stream, `StretchRect`, render target sampled as a texture, FFP, pipelines and caches, depth bias, per-game profiles |
| [knowledge/directx/vkd3d-proton-d3d12.md](../knowledge/directx/vkd3d-proton-d3d12.md) | Root signatures (RTS0), when DXIL is translated, root parameter layout, heaps, PSO cache, fences |
| [knowledge/metal/metal-translation-layers.md](../knowledge/metal/metal-translation-layers.md) | MoltenVK and DXMT on Metal: argument buffers, residency, barriers, pass merging, caches, Metal limits |

This document says what `macky-core` does today, the gap and what I recommend. No recommendation by itself justifies a game behavior: the authority is still the original executable ([main rule](../../AGENTS.md#main-rule-fidelity-to-the-original)).

---

## 0. Summary for deciding

1. **The plumbob hole has a concrete candidate (unconfirmed): draws dropped as a "feedback loop".** `MetalBackend::Draw` rejects every draw whose render target is also bound as a texture in any active FFP stage, whether it reads it or not (`metal_backend.mm:2915-2922`). The draw falls to the fallback and outside capture it is dropped: missing geometry. DXVK only counts the samplers that the shader or the FFP actually read, and if the draw does not write the RT, it draws it without that RT. See [§1.3](#13-render-target-bound-as-a-texture).
2. **No reference project directly explains the white hover.** What does come out of the study: there are three real differences between our Metal 4 path and the Metal 3 one that are worth ruling out with a capture ([§1.4](#14-white-hover-only-on-metal-4-what-to-check)).
3. **Surface copies in the same stream as the draws (Batch B).** DXVK never copies surfaces on the CPU: `StretchRect`, `GetRenderTargetData` and `ColorFill` are recorded in the same ordered stream as the draws. We go through the CPU mirror with a GPU wait (DEV-01). It confirms Batch B as it is and adds the exact ordering and errors to it ([§1.2](#12-stretchrect-and-copies)).
4. **AoM Retold: the root signature does not need to be "found" before playing.** vkd3d-proton translates DXIL when creating the PSO with the root signature the game passes it at that moment; the embedded RTS0 almost never exists nor is needed. For us: capture the RTS0 the game serializes in `D3D12SerializeRootSignature`, translate with Metal Shader Converter using that root signature when creating the PSO, and carry the pair (DXIL hash, RTS0 hash) into the "Preparing the game…" (*Preparando el juego*) manifest ([§2](#2-vkd3d-proton-and-age-of-mythology-retold)).
5. **Metal 4 in `metal_backend.mm` vs `gpu_metal4.mm`:** the `gpu/` core already has barriers inside the encoder (`BlitBarrier`); the D3D9 backend opens one encoder per copy and relies only on queue barriers. DXMT confirms that the fast path is per-resource tracking + pass merging when flushing the queue, not conservative barriers ([§3](#3-moltenvk-and-dxmt-what-is-useful-for-gpu_metal4mm)).

---

## 1. DXVK d3d9 (The Sims 2 first)

### 1.1 Ordering: a single command stream

| | |
|---|---|
| **DXVK** | Every call that touches the GPU (draw, clear, copy, bind) is recorded as a lambda with `EmitCs` and a single thread replays it in order. A copy is never moved ahead of or behind a draw. |
| **Today** | Draws go to the GPU in order through `MetalBackend`, but surface copies leave the ordering: `SubHost` → `SyncToCpu` → `ReadRenderTarget` does `Commit(true)` and waits (`metal_backend.mm:3557-3610`), copies on the CPU and uploads with `replaceRegion` (`metal_backend.mm:2465-2492`). |
| **Gap** | Two different ordering mechanisms (GPU queue for draws, CPU for copies). Any error in renaming (`Busy`/`last_use`) shows up as stale or mixed content. |
| **Recommendation** | GPU copies inside the open command buffer (Batch B, §1.2). The separate encoding thread (A5 of dxmt-metal4-estudio) is still conditional on measuring. |

### 1.2 `StretchRect` and copies

DXVK: GPU copy if sizes are equal, formats are similar, same samples and the rect is block-aligned; *resolve* if the source is MSAA; otherwise, a filtered blit on the GPU. The requested filter is only used when scaling (at the same size always *nearest*). It validates `D3DPOOL_DEFAULT` and the filter with `D3DERR_INVALIDCALL`. It marks mips dirty if the destination is `AUTOGENMIPMAP`. `GetRenderTargetData` is `copyImageToBuffer` in the same stream.

**Today:** DEV-01/02/03 of [d3d9-brechas.md](d3d9-brechas.md): CPU, *nearest* only, 32 bits only, silent `S_OK` with a different format.

**Recommendation (Batch B, already on the board):**
1. `StretchRect`/`ColorFill`/`UpdateSurface` as a copy or blit in the open command buffer: `copyFromTexture` in a copy encoder when DXVK's fast path applies; otherwise, a draw pass with linear/nearest sampling. Close the open pass first (as DXMT does with `SwitchToBlitEncoder`).
2. After the copy, if the destination is autogen, `GenerateMipmaps` (DXVK marks it dirty).
3. `GetRenderTargetData` on the GPU into the readback buffer, and wait only when the game locks the destination surface, not on the copy.
4. `INVALIDCALL` errors where DXVK gives them (pool, filter, compressed destination in a blit).
Files: `x86_d3d9_bridge.cpp` (`StretchRect`, `CopyRect`, `SubHost`), `metal_backend.mm` (new `CopyTarget`/`BlitTarget`), test in `tests/test_d3d9_gpu_vs_ref.cpp`.

### 1.3 Render target bound as a texture

| | |
|---|---|
| **DXVK** | It flags a hazard only if the bound texture is **mip 0** of the current RT **and** the shader (or the FFP) actually reads that sampler. If the draw does not write the RT (color mask 0 or the PS has no such output), it does not bind the RT: the pass changes and the draw comes out fine. Only if it reads and writes does it use the feedback *layout* with a barrier before each draw. Same for the depth-stencil as a texture. Rendering from mip 0 into another mip of the same texture does not count (blur chains). |
| **Today** | `metal_backend.mm:2915-2922`: with FFP, **any** stage `< stage_count` whose texture is one of the RTs does `return false`; with PS, the samplers in `sampler_mask`. The draw falls to the fallback and is dropped (`x86_d3d9_bridge.cpp:2813-2819` classifies it as `Other`). |
| **Gap** | A game that leaves the RT it draws to bound as a texture, in a stage the FFP does not read (for example a `COLOROP` that does not use `D3DTA_TEXTURE`, or a stage after the first `DISABLE`), loses the whole draw. That is exactly the symptom of a hole. |
| **Recommendation** | (1) Measure first: run Sims 2 with `MACKY_TRACE_DRAWS=1` and count how many plumbob draws return `false` on this line (add the "feedback loop" reason to `ClassifyFallback` so it shows up in the summary). (2) If it is those: count only the FFP stages whose arguments read `D3DTA_TEXTURE` (the bridge already knows `D3DTSS_COLORARG*`/`ALPHAARG*`). (3) If the draw does not write the RT: close the pass (store) and draw in a pass without that attachment or with mask 0 (on TBDR, reading an attachment of the open pass gives the content from before the pass). (4) If it reads and writes: split the pass before the draw; inside a pass Metal has no fragment→fragment barrier except a *tile dispatch* (what DXMT does). Files: `metal_backend.mm` (`Draw`), `x86_d3d9_bridge.cpp` (`ClassifyFallback`, building `stages`). |

### 1.4 White hover only on Metal 4: what to check

No reference project explains it directly. The row in [sintomas.md](sintomas.md) already rules out a lot. What the study adds, as a checklist in this order:

1. **If the hover also falls under the rule of §1.3** and the software fallback draws it only on capture frames, the image would differ between paths. With the counter from recommendation §1.3 you know in one run.
2. **Copies inside the same encoder.** In Metal 4 a queue barrier (`barrierAfterQueueStages`) only orders against earlier encoders; two copies in the same encoder are not ordered with each other (SDK header `MTL4CommandEncoder.h`). `metal_backend.mm` opens one encoder per operation (`M4CopyEncoder`, line 826), so today it does not happen; but `ReadRenderTarget` and `GenerateMipmaps` must stay that way, or use `barrierAfterEncoderStages` as `gpu_metal4.mm:767` (`BlitBarrier`) already does.
3. **CPU read of the old storage when renaming.** `CopyOtherSubresources` (`metal_backend.mm:2258-2276`) reads the other levels of the old texture with `getBytes`. If a level of that texture was written by the GPU in the **open** command buffer (a `GenerateMipmaps` or a copy not yet submitted), the CPU reads the previous content. It happens the same on Metal 3, but the submission timing differs between paths. Check with `MACKY_TRACE_UNLOCK` whether the hover texture is renamed with autogenerated mips pending.

### 1.5 Fixed function, pipelines and caches

| Topic | DXVK | Today | Recommendation |
|---|---|---|---|
| FFP | One precompiled vertex *ubershader* and one fragment ubershader; the FFP state goes in 20 32-bit words (in a buffer for the base pipeline, as specialization constants in the optimized one) | Function constants per combination (`ff_vertex_fns`, `metal_backend.mm:459`): each combination is a new pipeline | **Do not change now.** We precompile everything at install time; DXVK's ubershader solves in-game hitches that our AOT already avoids. It is useful as a **fallback**, just like NX2Apple's *pulling pipeline*: if an FFP combination is not in the manifest, draw with an FFP ubershader while the specialized one compiles separately. Only if measurement shows manifest misses. |
| Base vs optimized pipeline | Base linked from already-compiled libraries; the optimized one is compiled on background threads with priority | Synchronous compilation in `Draw` with `MTLDevice` (`metal_backend.mm:3130-3137`); the D3D9 path does not yet use Metal 4 unspecialized pipelines | Step 7 of dxmt-metal4-estudio (unspecialized bases with `MTL4Compiler`) already covers this; DXVK confirms the base + specialized pattern. |
| Disk cache | There is no longer a *state cache*; only a shader IR cache (`.dxvk.bin` + `.dxvk.lut`) per executable | `MTL4Archive` by segments + manifest | Nothing to copy. Our design (NX2Apple) goes further. |

### 1.6 Formats, caps and numeric fidelity

- **Depth bias (ST-07 of d3d9-brechas, confirmed):** DXVK scales by format (2^16 D16, 2^24 D24, 2^23 D32F). We always use 2^24 and everything is `Depth32Float_Stencil8`. Since in Metal the real buffer is D32F, the factor that gives the same result as the original D24 hardware depends on which format the game **requested**. Recommendation: store the requested format in the bridge and scale by it (`x86_d3d9_bridge.cpp:2534`). P3 until *z-fighting* shows up.
- **0 × ∞ = 0:** DXVK emulates it (`d3d9.floatEmulation`). We already do it in the emitter (`shader_ir_msl.cpp:23-39`). Nothing to do.
- **D24 → D32F_S8 and 3 border colors:** same limit in MoltenVK and DXMT as in ours. Nothing to do.

### 1.7 Per-game profiles

DXVK applies to The Sims 2 (and Body Shop, Stories, tools): reported GPU GeForce 7800 GTX (`10de:0091`), no `A8` RT, no `X4R4G4B4`, 2048 MB of memory, `memoryTrackTest` and write-only buffers in cached memory. Prince of Persia (2008, not the trilogy) capped at 240 FPS. **There are no entries** for NFSU2, Zoo Tycoon 2 or the Sands of Time trilogy.

| DXVK option | Today | What to do |
|---|---|---|
| `disableA8RT` ("Sims 2 bug that also happens natively") | `A8` is not in `kD3d9RenderTargetFormats` (`x86_shims_dx.cpp:985`): it already matches | Nothing. Note in `sims2-mac/AGENTS.md` that `A8` must not be added as an RT. |
| `customDeviceId` 7800 GTX | 8800 GT (`d3d9_device.cpp:329-345`, CAP-03) | **Do not copy blindly.** Decide with the game's `Video Cards.sgr` and the executable; DXVK chose a card the game recognizes, we also have to justify ours. |
| `maxAvailableMemory 2048` + `memoryTrackTest` | There is a VRAM budget (see d3d9-brechas, "already solved") | Check that `GetAvailableTextureMem` does not exceed what the game expects and that creation fails when the budget is exceeded. Question for Esteban if the value does not come from the executable. |
| `cachedWriteOnlyBuffers` | Unified memory: everything is *shared* | Nothing. |

---

## 2. vkd3d-proton and Age of Mythology Retold

**The problem (from `aomretold-mac/AGENTS.md`):** 2,542 of 2,964 DXIL shaders fail in Metal Shader Converter because they use unbounded arrays and no `.hlslc` carries RTS0; the engine builds the root signature with `D3D12SerializeRootSignature`.

**How vkd3d-proton solves it:**
1. `D3D12SerializeRootSignature` produces a DXBC container with an RTS0 chunk; `CreateRootSignature` parses it, normalizes it to 1.2, stores the layout and a hash of the RTS0 bytes.
2. When creating the PSO, it **uses the root signature from the PSO desc** and ignores any embedded RTS0; only if the desc carries none does it look for an embedded one. DXIL without RTS0 is the normal case.
3. The DXIL → SPIR-V translation happens **in `CreatePipelineState`**, with the root signature as "interface info".
4. Layout: 64-bit addresses of the root descriptors, then the root constants, then a 32-bit offset per table; each table resource is read from the global heap at table offset + range offset. `SetGraphicsRootDescriptorTable` only stores the offset.
5. The PSO cache key includes the RTS0 hash.

**What we do today:** the D3D12 frontend (`src/render_core/frontends/d3d12/d3d12_device.cpp`) is the vertical slice without root signatures; `aomretold-mac/tools/prepare_shaders.py` converts offline without a root signature.

**Recommendation (in order):**
1. **In the x64 D3D12 bridge:** implement `D3D12SerializeRootSignature`/`SerializeVersionedRootSignature` (valid RTS0 output) and a `CreateRootSignature` that parses the blob. Store the normalized desc and the hash of the bytes in the object.
2. **Translate when creating the PSO, not before.** With the desc in hand, build an `IRVersionedRootSignatureDescriptor`, create it with `IRRootSignatureCreateFromDescriptor` and set it with `IRCompilerSetGlobalRootSignature` before converting each DXIL (KB `metal-shader-converter/manual-4.0`, libmetalirconverter section). The MSC manual only documents version 1.1; as vkd3d-proton does, normalize first (1.0 → 1.1 means adding default flags to ranges and descriptors). That way no JSON or reverse engineering of `createRootSignature` is needed, and the first run verifies whether MSC accepts the engine's unbounded ranges.
3. **Manifest for "Preparing the game…":** when creating each PSO, record (DXIL hash, RTS0 hash, status) in the per-user list (NX2Apple pattern). The RTS0s are numeric layouts the game generates at run time: store the blobs in `~/Library/Application Support/MackyGames/<Juego>/`, not in the repo, until Esteban decides whether they count as copyright-free metadata. With that, the AOT can reconvert the 2,542 at install time in later runs.
4. **Top-level argument buffer layout:** follow MSC's (which already defines where constants, root descriptors and tables go); the flat heap of `IRDescriptorTableEntry` is already planned in [directx-arquitectura.md](directx-arquitectura.md).
5. **Fences:** vkd3d-proton's pattern (a submission thread per queue that blocks a *wait* on a value not yet signaled until someone signals it) is the one to copy as a mechanism when the D3D12 frontend has more than one queue; today a single-queue timeline `Fence` is enough.

---

## 3. MoltenVK and DXMT: what is useful for `gpu_metal4.mm`

| Topic | What they do | Today in `macky-core` | Recommendation |
|---|---|---|---|
| Argument buffers | MoltenVK writes `gpuResourceID`/`gpuAddress` directly (Metal 3, no encoders). DXMT re-encodes only the dirty slots the shader uses (reflection mask) | `MTL4ArgumentTable` per stage, dirty entries are rewritten (`metal_backend.mm:1066-1070`) | We are already there. Take from DXMT the mask of slots used by the shader so we do not rewrite what it does not read. |
| LOD bias | DXMT passes it in the argument buffer (there is no sampler by value) | `lodBias` in `MTLSamplerDescriptor` (macOS 26) | Keep ours; only if the sampler cache grows too much, move the bias to the buffer. |
| Residency | MoltenVK: one device `MTLResidencySet` with add/remove + commit. DXMT D3D12 the same; D3D11 still `useResource` | One set on the queue, commit per submission if it changed | Same as MoltenVK. Nothing to change. |
| Hazards | MoltenVK: *tracked* resources + per-stage fences in barriers. DXMT: everything *untracked*, per-resource tracking with fences; inside the pass, *tile dispatch* for fragment→fragment | `metal_backend.mm`: conservative queue barrier on every encoder (lines 404-405, 820-843). `gpu_metal4.mm`: also `BlitBarrier` inside the encoder and an explicit `Barrier()` | Step 9 of dxmt-metal4-estudio: refine with per-resource tracking like DXMT (pre-raster and fragment reads/writes per resource) only if Metal System Trace shows that the conservative barriers cost something. |
| Pass merging | DXMT when flushing: clear + render → `LoadActionClear`; render + clear → store DontCare; resolve → store action; consecutive compatible passes are joined unless there is a vertex←fragment dependency | `Clear` deferred to `loadAction` (done). No merging of passes separated by a copy | When Batch B (GPU copies) lands, apply DXMT's rule: close the pass on copy and do not reopen it with `Load` if what follows is a full clear. |
| Pipeline cache | MoltenVK does not use `MTLBinaryArchive`; DXMT stores in SQLite and compiles variants in a thread pool, the draw waits | `MTL4Archive` by segments + AOT | Ours is better for "Preparing the game…". DXMT confirms that without AOT the draw blocks anyway. |
| Limits | Three border colors, D24 → D32F_S8, 31 buffers per stage (vertices top-down in MoltenVK), *triangle fans* by index, *primitive restart* cannot be turned off | Same solutions; fans expanded on the CPU (SH-06) | Fans: index generated once per size (MoltenVK pattern) instead of expanding on the CPU on every draw. P3. |
| Metal 4 | DXMT uses no `MTL4*` API (capped at Metal 3.2). Neither does MoltenVK | We are already on Metal 4 | We are the first: what we learn about Metal 4 barriers goes to [sintomas.md](sintomas.md). |

This **verifies** what [dxmt-metal4-estudio.md](dxmt-metal4-estudio.md) marked as "to verify": DXMT does record in *chunks* (32) and encodes on a separate thread, does merge passes and convert clears into `loadAction`, does use argument buffers with `gpuResourceID`, and its current license is LGPL 2.1+ (MIT up to v0.80).

---

## 4. What NOT to copy (licenses and design)

| Project | License | What we do |
|---|---|---|
| DXVK | zlib/libpng | Permissive, but we do not copy code: SPIR-V/Vulkan does not apply and its architecture (CS thread, GPL) solves problems our AOT avoids. We describe mechanisms. |
| vkd3d-proton | LGPL 2.1 | No code (linking or copying imposes obligations on the `.app`). Only the root signature and cache mechanism. |
| MoltenVK | Apache 2.0 | We do not use it (rule: no Vulkan in between). Mechanisms only. |
| DXMT | LGPL 2.1+ (MIT up to v0.80) | Neither the current code nor airconv. Not the old MIT versions either: they are not worth the risk of mixing. |
| Proton | BSD-style (`LICENSE.proton`, Valve) for its own code; each submodule with its own | Only a reference for how it packages DXVK/vkd3d per prefix and for its per-game `compat_config`. Proton 11 ships FEX for ARM64; it does not apply (we do not emulate x86 with a JIT). |

Also do not copy: the FFP *ubershader* as the main path (§1.5), DXVK's IR cache, `VKD3D_CONFIG`/`dxvk.conf` as user knobs (per-game deviations are documented in the game's `AGENTS.md`, with evidence), or DXVK's choice of reported GPU for Sims 2 without our own evidence.

---

## 5. Proposed order

1. **Measure §1.3 in Sims 2** ("feedback loop" reason in the fallback summary). If it explains the hole, fix `Draw` (stages that read the texture + pass without the RT). Effort S–M.
2. **Batch B with DXVK's ordering** (§1.2): GPU copies in the open command buffer. Effort L. It also removes the GPU wait that weighs on the measurement against CrossOver.
3. **The §1.4 list** for the hover, with an Xcode capture on Metal 4.
4. **AoM: root signature in the D3D12 bridge and translation when creating the PSO** (§2). It goes to the `KANBAN.md` of `aomretold-mac` and of `macky-core` when Esteban decides.
5. **Depth bias by requested format** and fans by index: P3, when the symptom shows up.

## Method notes

- Code was read at the cited commits; nothing was compiled or run. The vkd3d-proton, MoltenVK and DXMT reports were done with reading directed by file and line; vkd3d-proton's `dxil-spirv` submodule was not read.
- The `macky-core` lines are from `main` at `fe65693`.
