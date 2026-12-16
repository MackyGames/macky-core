---
summary: BareMetalVI's December 2026 Metal CPU-cost work - why child texture views and refcount churn in an MTLResidencySet cost ~60 ms a frame and how sticky residency fixes it, frame-boundary pacing of in-flight command buffers under Apple's ~48 command-buffer cliff, parallel command-buffer and render-pass encoding with a persistent worker pool, selective Metal Shader Converter bounds checks, and a companion sampler-words table for shaders that read samplers as data
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: BareMetalVI (docs/cpu-perf-roadmap.md, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md
  - publisher: BareMetalVI (crates/baremetal-metal/src/dense.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/dense.rs
  - publisher: BareMetalVI (crates/baremetal-metal/src/gfx.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx.rs
  - publisher: BareMetalVI (crates/baremetal-metal/src/gfx/frame_pace.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx/frame_pace.rs
  - publisher: BareMetalVI (crates/baremetal-metal/src/encode_parallel.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/encode_parallel.rs
  - publisher: BareMetalVI (crates/baremetal-gpu/src/native/list.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/list.rs
  - publisher: BareMetalVI (crates/baremetal-gpu/src/native/mirror_cache.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/mirror_cache.rs
  - publisher: BareMetalVI (docs/switches.md, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/switches.md
---

# Metal residency, pacing and encoding in BareMetalVI

> Facts only, from BareMetalVI/BareMetalVI `origin/beta` at 8e1e47ff (2026-12-11, GPL-3.0; `main` is
> 7ba21984). Most PRs cited are ports from the team's private "stable" repository. Nothing was built
> or run here; timings are the project's own (Apple M4 Pro 24 GB unless said). Earlier VIvid rules on
> residency per heap and the host lock are in `vivid/metal-backend-and-resources.md` and are not repeated.

## Why residency-set churn cost ~60 ms a frame
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=MTLResidencySet, commit, addAllocation, removeAllocation, parentTexture, newTextureViewWithPixelFormat, child view, refcount churn, set_commit, residencia, vistas hijas -->
- In a warm world frame, `MTLResidencySet` commits took 60.9 ms (9 commits, 805 adds, 859 removes): child `MTLTexture` views were added to the set on their own, and ring-heap descriptor refcounts going 1 → 0 → 1 removed and re-added still-live textures about 9 times a frame. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md#L16]
- The planned fix tracks a child view's `parentTexture` as the resident allocation (the view itself stays in the slot), and asks for Metal's validation layer to confirm parent residency covers `newTextureViewWithPixelFormat` views; this is the roadmap's plan, not a measured result. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md#L79]
- Sticky residency: a committed allocation whose descriptor count drops to 0 is not removed from the set while it is still alive; it is removed only when destroyed or evicted, or by a sweep. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md#L80] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx.rs#L600-L606]
- The code sweeps sticky entries every 120 × 64 command buffers (about 120 frames) only when the set's `allocatedSize` exceeds 70% of `recommendedMaxWorkingSetSize`, and drops dead ones whenever the eviction generation changes. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx.rs#L77-L80] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx.rs#L696-L725]
- Descriptor-heap ownership is a per-heap slab of allocations with reference counts addressed by small ids (#1041 interns texture views there too): an entry naming an allocation already held costs an index and an increment, with no hash, retain or allocation. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/dense.rs#L1-L5] [BareMetalVI #1041: https://github.com/BareMetalVI/BareMetalVI/commit/fa2b8e14035ab419d2d2bc0ecf8964900a0dab47]
- Reconciliation keeps the panic-safe rule: at most one add or one remove per allocation per commit, and an allocation no entry names stays owned until the set has been published, so a pending removal never names a freed object. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/dense.rs#L7-L13]

## Pacing in-flight command buffers at the frame boundary
<!-- tags: topic=graphics; platform=macos; concern=performance,quality; keywords=in-flight command buffers, AGX, scheduling cliff, frame pacing, present, MTLCommandBuffer, BAREMETAL_FRAME_PACE_TARGET, ritmo de cuadros, búferes en vuelo -->
- Queuing several frames of command buffers pushes Apple's AGX GPU past a scheduling cliff of about 48-64 in-flight command buffers; BareMetalVI paces only at the frame boundary (at present, after the frame's lists were submitted, outside the title lock) so no mid-frame cross-queue wait can deadlock. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx/frame_pace.rs#L1-L10]
- The present waits until in-flight command buffers fall to 8 (`BAREMETAL_FRAME_PACE_TARGET`, 0-42, experimental), with a 2 s cap; separate high-water marks (38-42) pace before commit within a frame. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/gfx/frame_pace.rs#L20-L47] [BareMetalVI #1035: https://github.com/BareMetalVI/BareMetalVI/commit/82469504431ca72498f09f766ebb0890a345c319]

## Parallel command encoding
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=parallel encoding, MTLParallelRenderCommandEncoder, worker pool, MTLSharedEvent, commit order, residency set thread safety, codificación paralela -->
- Large multi-pass submissions are split across 2-4 worker threads into command buffers enqueued in FIFO order and ordered with monotonic `MTLSharedEvent` tickets; a single render pass with 256+ draws is split across sub-encoders of an `MTLParallelRenderCommandEncoder`. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/encode_parallel.rs#L1-L6]
- Thread contract: residency-set reconciliation, `useResidencySet` and hazard planning run serially on the coordinator before workers start, because `MTLResidencySet` is not thread safe; each worker owns its own encode context (staging, dedup set, fence pool) and never touches the shared Metal state object. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/encode_parallel.rs#L8-L16]
- Workers are capped at 4, sized for P-cores. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-metal/src/encode_parallel.rs#L40-L41]
- Under automatic frame overlap the parallel path is capped at 2 chunks so it emits exactly the 2 command buffers serial overlap would. [BareMetalVI #1038: https://github.com/BareMetalVI/BareMetalVI/commit/5d416b7cb511b89d1b8808774afdcf8fde62b8bb]
- #1044 replaced per-submission `std::thread::scope` spawning with a persistent worker pool, and pre-fills result slots with an error so a panicking worker surfaces instead of passing silently. [BareMetalVI #1044: https://github.com/BareMetalVI/BareMetalVI/commit/d3eba771e5c43e0bac2ddcaafb974c3f37c7c5f0]
- Parallel render and guest-descriptor encoding stay opt-in (`BAREMETAL_PARALLEL_ENCODE_GUEST`, `BAREMETAL_PARALLEL_RENDER_MIN_DRAWS`, both experimental, expiring 2026-12-25). [BareMetalVI #1087: https://github.com/BareMetalVI/BareMetalVI/commit/ccc59c3e419d7361949520b1ad4342ad27bd2c16] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/switches.md#L342-L343]

## Selective Metal Shader Converter bounds checks
<!-- tags: topic=graphics; platform=macos; concern=performance,quality; keywords=metal shader converter, BOUNDS_CHECK, IRCompilerSetCompatibilityFlags, null descriptor, buffer UAV, out of bounds, comprobación de límites -->
- MSC's buffer bounds checking is kept only where it changes results: shaders that bind the title page table (unmapped pages are size-0 views), shaders with atomic locks or any buffer UAV (stores through a null UAV must be dropped), and two named irradiance-cache shaders that read past their list end expecting D3D12's zeros. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/list.rs#L1278-L1299]
- It is turned off for every other shader, including texture-only UAV shaders, because Metal's texture unit bounds-checks textures in hardware. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/list.rs#L1289-L1292] [BareMetalVI #1050: https://github.com/BareMetalVI/BareMetalVI/commit/20070a3e8196a695802d1c2ebba7ef842d5c7249]

## Samplers read as data
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=sampler descriptor, SQ_IMG_SAMP_WORD, GFX10, sampler heap, root SRV, t3 space 2, sampler-as-data, muestreadores como datos -->
- Console shaders that read sampler descriptor dwords as data get a companion table: four GFX10 sampler words (`SQ_IMG_SAMP_WORD0..3`) per sampler-heap slot, 32 KiB in all, bound as root SRV `t3` in register space 2, with a shared zeroed table when no sampler heap is bound. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/mirror_cache.rs#L834-L861]
- The words are re-encoded from either the console sampler description or a D3D12 sampler, and the option sits in the translator options that form the shader cache key. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/mirror_cache.rs#L834-L846] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/shaders.rs#L91-L97] [BareMetalVI #1065: https://github.com/BareMetalVI/BareMetalVI/commit/f0e6f58a23cb55e4e917463f047100c44c31f6af]
