---
summary: BareMetalVI's December 2026 work to take descriptor writes and fence reads off the global host lock - the lock-free direct guest descriptor path (BAREMETAL_GD_DIRECT) with its check-word publish order, notification ring and bugs found, GPU-side translation of null views, and reading completed fence state from a snapshot without the host lock
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: BareMetalVI (crates/baremetal-gpu/src/descriptor.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs
  - publisher: BareMetalVI (crates/baremetal-gpu/src/native/direct_vsharp.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/direct_vsharp.rs
  - publisher: BareMetalVI (crates/baremetal-gpu/src/native/fence_access.rs, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/fence_access.rs
  - publisher: BareMetalVI (docs/switches.md, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/switches.md
  - publisher: BareMetalVI (docs/cpu-perf-roadmap.md, beta)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md
---

# Descriptors and fences off the host lock in BareMetalVI

> Facts only, from BareMetalVI/BareMetalVI `origin/beta` at 8e1e47ff (2026-12-11, GPL-3.0). Nothing
> was built or run here. The global host lock (`TITLE`) and the earlier descriptor-mirror costs are
> described for VIvid in `vivid/metal-backend-and-resources.md`.

## Where the lock time went
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=host lock, TITLE mutex, lock_held, descriptor mirror, timer thread, lock steal, bloqueo global -->
- On the December baseline a world frame took 113 ms wall with 99 ms under the host lock; the roadmap names the global lock, CPU mirroring of about 48,000 buffer views a frame, and a timer thread taking the lock 516 times a frame as three of its five structural walls. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/cpu-perf-roadmap.md#L12-L30]

## Lock-free direct guest descriptors
<!-- tags: topic=graphics; platform=macos; concern=performance,quality; keywords=BAREMETAL_GD_DIRECT, lock-free, V#, buffer descriptor, check word, Acquire Release, MPSC ring, CreateShaderResourceView, descriptores sin bloqueo -->
- `BAREMETAL_GD_DIRECT` (on, kill switch) writes eligible buffer views straight into the 32-byte descriptor slot without the view-table mutex or a deferred op; off, views go through the locked path as before. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L857-L860] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/switches.md#L172]
- Only read-only buffer views (CBV, raw or structured SRV) whose range maps linearly inside one pool and one 2 GiB view chunk qualify; UAVs, textures, samplers, typed buffers, host-owned buffers, multi-pool and unmapped ranges stay on the locked path. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L619-L627]
- The range check is the GPU translation kernel's own invariants, so a view accepted on the fast path never falls back a frame late. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L491-L495]
- Publish order: clear the check word, write the record and the V#, then publish the check word, so a reader that pairs with Acquire never takes a torn slot; a slot with a bad check word reads as no view. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L664-L669]
- A direct slot is marked by a sentinel index (`u32::MAX`, `u32::MAX - 1` for placed UAVs) that the view table can never reach. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L285-L295]
- Writes into shader-visible heaps are announced on a bounded lock-free MPSC ring (Acquire/Release only, no `SeqCst`) that the submission drains, so bindless slots are discovered without the lock. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/descriptor.rs#L397-L399]
- With residency sets keeping pool buffers resident, a single-pool V# is translated on the CPU and written directly into the coherent heap buffer, skipping staging and the guest encode. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/direct_vsharp.rs#L1-L7] [BareMetalVI #1052: https://github.com/BareMetalVI/BareMetalVI/commit/5a412a5adafba2997d5d4b996e5bad828f3b4d2f]
- #1040 extended the path to structured 4/8/16-byte and placed UAV descriptors with typed promotion on demand, and #1054 translates explicit null views on the GPU path. [BareMetalVI #1040: https://github.com/BareMetalVI/BareMetalVI/commit/4a1026cd590430a3f0dcdd794b273255d0d6ea7d] [BareMetalVI #1054: https://github.com/BareMetalVI/BareMetalVI/commit/708988b77ebb19076b88cbc3246198e6b3a52668]
- Bugs the path caused (#1066, fixed in #1073): a 32-bit generation word aliased coherent mirrors, so the full 16-byte payload is now compared; concurrent publication showing a bad check word dropped live slots; and CPU mirrors and scans lost pool address and stride until direct views got their own view kind. [BareMetalVI #1073: https://github.com/BareMetalVI/BareMetalVI/commit/e3054f20a6a74299d1ac13a678ddb2390b878ea3]

## Fences and pacing outside the lock
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=fence, ID3D12Fence GetCompletedValue, SetEventOnCompletion, snapshot, BAREMETAL_FENCE_OFFLOCK, MTLSharedEvent, cercas sin bloqueo -->
- `BAREMETAL_FENCE_OFFLOCK` (off, experimental, expires 2026-12-31) answers fence reads and completion waits from a shared snapshot of fence state, backed on Metal by the shared events, without the host lock, and counts its hits. [BareMetalVI #1075: https://github.com/BareMetalVI/BareMetalVI/commit/c98f05703cf2ce58ce28875edb443459b6d5af5a] [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/docs/switches.md#L168]
- A flag is set under the fence registry lock before anything under the host lock may change the summary, so a reader never trusts a snapshot that is mid-change. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/8e1e47ffbcf9a1c5e756d467a8f946cd0a3c0dcd/crates/baremetal-gpu/src/native/fence_access.rs#L36-L37]
- Waiting for in-flight command buffers to drain also happens outside the host lock, at present time (#1035); see `metal-residency-and-encoding.md`. [BareMetalVI #1035: https://github.com/BareMetalVI/BareMetalVI/commit/82469504431ca72498f09f766ebb0890a345c319]
