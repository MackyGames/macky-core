---
summary: VIvid's Metal backend as the code runs it (not only as designed) - Metal 3 command buffers plus MTLResidencySet rather than the MTL4 API, queues and shared events, residency chosen by the Mac's memory, object lifetime under residency sets, failed and lost command buffers, descriptor heap entry encoding, the host lock against the title's threads, presentation on a drawable worker, debugging switches and how unimplemented work is dropped and counted
tier: advisory
last_verified: 2026-12-06
review_by: 2027-06-06
sources:
  - publisher: VIvid (crates/victory-metal/src/metal.rs)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs
  - publisher: VIvid (crates/victory-metal/src/gfx.rs)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs
  - publisher: VIvid (crates/victory-metal/src/present.rs)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/present.rs
  - publisher: VIvid (crates/victory-gpu/src/native/glue.rs)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/glue.rs
  - publisher: VIvid (docs/metal-backend.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md
  - publisher: VIvid (docs/native-host.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/native-host.md
  - publisher: VIvid (docs/hang-notes.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md
  - publisher: VIvid (docs/host-lock-second-pass.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/host-lock-second-pass.md
  - publisher: VIvid (docs/host-lock-third-pass.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/host-lock-third-pass.md
---

# Metal backend and resources in VIvid, read from the code

> Facts only, from Deya012/VIvid at commit 5957122b (2026-12-02, GPL-3.0), read in
> `crates/victory-metal`, `crates/victory-gpu/src/native` and the backend docs. Nothing was built
> or run; numbers are the project's own. Rules already in `gpu-pipelines-and-memory.md` are not
> repeated; where the code says something different from that file, the last section says so.
> What macky-core should do with this is in `docs/vivid-estudio.md`.

## What the code runs today: Metal 3 command buffers plus residency sets
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=metal 4, mtl4, MTLCommandQueue, MTLCommandBuffer, useResource, MTLResidencySet, macos 15, objc2-metal, metal 3 -->
- The backend uses no `MTL4*` type: queues are `MTLCommandQueue`, work goes in `MTLCommandBuffer` with compute, render and blit encoders, residency is `useResource` or `MTLResidencySet` (macOS 15 and later). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs#L20-L24]
- Root arguments go in with `setBytes` at buffer slot 2 of every stage, and the descriptor heaps as buffers at slots 0 and 1; there is no `MTL4ArgumentTable`. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L514-L526]
- Because Metal 3 encoders still track hazards of what they name, the backend relies on Metal's tracking wherever residency is per encoder and orders work itself only where residency sets hide resources from it. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L448-L450]

## Queues, fences and submission
<!-- tags: topic=graphics; platform=macos; concern=performance,quality; keywords=MTLSharedEvent, encodeWaitForEvent, encodeSignalEvent, ExecuteCommandLists, queue per title queue, Wait32BitValue, hold, timer thread, colas, cercas -->
- Each title queue becomes its own Metal queue; `Signal` and `Wait` on a title fence become `encodeSignalEvent` and `encodeWaitForEvent` on an `MTLSharedEvent`, and a submission never waits on the CPU. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L657-L661]
- The title's fence keeps its own atomic value (titles read it from memory), which a 1 ms timer thread and every poll raise to the shared event's value. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/glue.rs#L271-L297]
- A wait on a memory value (`Wait32BitValueX`) cuts the list into segments; a segment whose wait is not yet met stays on the CPU until the value is there, the rest go to the GPU at once. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L653-L656]
- The timer skips the host lock entirely when no held work, pending GPU signal or copy-back is outstanding (`timer_skipped`). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/host-lock-second-pass.md#L103-L106]
- On the native path `ResourceBarrier` does nothing: the translation is compiled for Windows only, and ordering comes from encoder boundaries, Metal's tracking or the serialised queue below. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/list.rs#L624-L660]
- Where residency sets hide resources from hazard tracking, every command buffer of a queue waits on a queue `MTLEvent` for the previous one and every encoder on an `MTLFence` for the one before: work on such a queue is serial. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L2004-L2025]
- D3D12 treats zero-sized dispatches, draws, viewports and zero-length copies or fills as no-ops while Metal's validation layer asserts on them, so the host skips recording and encoding them. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/native-host.md#L2152-L2160]

## Residency chosen by the Mac's memory
<!-- tags: topic=graphics; platform=macos; concern=performance,compatibility; keywords=MTLResidencySet, useResource, hw.memsize, 16 gb, 18 gb, 32 gb, heap residency, pool residency, residencia, memoria unificada -->
- Resources reached only through a heap entry are not resident unless named: with neither a residency set nor `useResource`, every heap test returned wrong data on Apple Silicon. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L401-L405]
- Naming a world heap's 37,000 allocations to each encoder with `useResource` cost the kernel about 155 ms per drawing render pass; a residency set per heap, given to each command buffer, took that to 0 and world frames from 0.07 to 0.47 fps on a 48 GB Mac. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L425-L434]
- The per-heap sets are on by default only from 32 GiB of `hw.memsize`; below that the backend names allocations per encoder, because a world heap's set holds 17-18 GB and no 16 or 18 GB Mac has run it (the threshold is the project's guess). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs#L443-L466]
- Per-encoder residency is scoped from each pipeline's DXIL heap accesses: passes that never touch the heap name nothing, bounded table accesses name only those entries, and truly bindless passes use batched `useResources:count:usage:` with write usage only for written UAVs. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L434-L440]
- Putting all title memory (about 6.7 GB) in one set on every queue made command buffers time out after the world load on an 18 GB Mac, so by default pool buffers stay named by the encoders that use them. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L441-L447]
- A residency set keeps allocations resident only for the command buffers it is given to: when a submission is split, every piece must attach the heaps' sets again, or later pieces page-fault (`kIOGPUCommandBufferCallbackErrorPageFault`). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L993-L1028]
- After entry-level adds and removes preceded an IOGPUGroupMemory kernel panic, set edits are reconciled at commit so each allocation gets at most one add or one remove per commit, never both. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L407-L416]
- `requestResidency` on the sets was tried against wired memory falling from 22 to 6 GB: measured later, the fall follows seconds with no commit, the request does not stop it, and making the set resident again costs 0.1-0.3 s, so it stays off. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L1029-L1044]

## Object lifetime under residency sets
<!-- tags: topic=graphics; platform=macos; concern=quality; keywords=use after free, gpu address fault, mmu interrupt, deferred release, work mark, newBufferWithBytesNoCopy deallocator, pool release, liberación diferida -->
- A residency set and an argument-buffer entry retain nothing: a texture reached only through a resource ID and a queue set, released after the command buffer that reads it was committed but before it ran, faulted the GPU every time in an offline test. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md#L43-L62]
- What a heap's set lets go is kept with a work mark (the next command buffer serial) and released only once every command buffer below it has been reported on; the cost is about one GPU latency of extra lifetime. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md#L63-L84]
- A title pool freed by the title stays mapped until the work submitted before its release has finished, because its no-copy buffer may still be used by queued command buffers. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md#L119-L136]
- Short-lived no-copy buffers get a deallocator block that only sets an atomic flag, because Metal may run it on a GCD thread where taking host locks or calling title allocators is unsafe. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs#L850-L885]
- Title pools are wrapped lazily, one no-copy buffer per pool the first time the GPU needs it, and dropped when the pool is released. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/host.rs#L2421-L2430]
- The page table that maps title pages to pool views is rebuilt into a new buffer when the pool table changes, never rewritten in place, and the old one lives until the submissions made with it have run. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L690-L696]

## Failed, lost and over-long command buffers
<!-- tags: topic=graphics; platform=macos; concern=quality; keywords=kIOGPUCommandBufferCallbackErrorTimeout, OutOfMemory, PageFault, Hang, addCompletedHandler, lost command buffer, owed signals, passes per buffer, búfer de comandos fallido -->
- A pass that cannot be encoded is dropped alone: the command buffer still commits with the submission's fence signals and value writes, because a lost signal leaves the title's other queues waiting for good. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L2026-L2050]
- When the GPU fails a command buffer, its completion handler pays what it owed (value writes, fence signals, the queue's order event) from the CPU once, so the title goes on with that frame's draws missing. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L2224-L2275]
- Under memory exhaustion Metal failed some command buffers with a timeout and never reported on others committed before them; the host treats one unreported 5 s after a later failure on its queue, or 30 s in any case, as lost and pays its signals on the CPU (a guess, logged once). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/gfx.rs#L3070-L3125]
- macOS stops a command buffer that runs too long on the GPU; a 72-80 pass submission ran 6-21 s although no pass alone took over 1.4 s, so `VICTORY_PASSES_PER_BUFFER` splits submissions (default 0, no split; 1 was the only value with no time-out). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/native-host.md#L2121-L2127]

## Descriptor heap entries the converter reads
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=IRDescriptorTableEntry, textureViewID, gpuResourceID, descriptor table, typed buffer, MTLTextureTypeTextureBuffer, metal shader converter runtime, tabla de descriptores -->
- Each 24-byte entry is written per kind: raw buffer = GPU address, 0, size; typed or 4-16 byte structured buffer = GPU address, texture-buffer `gpuResourceID`, size; texture = 0, `gpuResourceID`, min-LOD clamp bits; sampler = sampler `gpuResourceID`, 0, LOD bias bits. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L377-L389]
- The layout of Apple's `IRDescriptorTableSet*` helpers is re-implemented in a few lines, so building does not need the converter runtime header. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L379-L381]
- A root descriptor table is the GPU address of its first entry pushed into the root arguments like a root view; the heaps are also bound at slots 0 and 1 for shaders that index `ResourceDescriptorHeap[i]`. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L391-L396]
- Typed views over a pool buffer get their texture-buffer object only when a bound shader uses DXIL typed-buffer operations, and only the pool buffer is counted for residency. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L395-L395]
- The host clears the entries of a texture the title released, so what a heap keeps alive and wired does not grow with play time. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L416-L419]

## The host lock against the title's threads
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=host lock, mutex, thread safety, descriptor mirror, ring heap, lock scope, timer, bloqueo del host, hilos del juego -->
- Backend objects and reference-counted lists are not thread safe, so every call that touches them takes one global lock; plain scalar list setters use only the list's own lock, and the GPU never waits on either. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/glue.rs#L1-L30]
- Texture probes snapshot metadata under the lock, read and hash title memory outside it, and apply only results still current; each submission visits at most 1,024 snapshots per set within 2 ms budgets. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/host-lock-second-pass.md#L90-L101]
- A world frame writes about 94,000 fresh ring-heap descriptor entries at about 1.1 us each under the lock; dense per-entry pages, a slab of heap allocations and a quick path for plain buffer views brought one to about 120-147 ns in CPU benchmarks (frame effect not measured). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/host-lock-third-pass.md#L1-L30]

## Presentation
<!-- tags: topic=graphics; platform=macos; concern=performance,usability; keywords=CAMetalLayer, nextDrawable, drawable worker, hidden window, occluded, vsync, frame pacing, hdr, pq, presentación -->
- `PresentX` draws the title's texture over the next drawable with a full-screen triangle compiled from MSL at run time (the one shader not converted from DXIL), after the queue's earlier work. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/present.rs#L1-L40]
- `nextDrawable` runs on a dedicated worker thread fed by a one-slot channel, and the title's present only polls it (`try_present`), so the game thread never blocks on drawable acquisition. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/present.rs#L304-L345]
- A minimised or covered window gets few drawables or none; a present that waited held the title back until it stopped (#333), so presents of a hidden window count as shown with nothing drawn. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/present.rs#L44-L56]
- Vsync is the layer's default (no `displaySyncEnabled` or drawable count is set) and the docs list no frame pacing, overlay composite or colour management as still missing. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L751-L752]
- Behind `VICTORY_REPORT_HDR=1`, an RGB10A2 source is presented on a BGR10A2 layer with the PQ BT.2100 colour space and extended range, switched on the drawable worker so no drawable is taken mid-change. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/present.rs#L74-L94]

## Debugging and counters
<!-- tags: topic=graphics; platform=macos; concern=quality; keywords=command buffer label, encoder execution status, MTLCounterSampleBuffer, timestamps, frame line, footprint, currentAllocatedSize, MTL_DEBUG_LAYER, depuración, contadores -->
- `VICTORY_TRACE_GPU_FAILS=1` labels command buffers and encoders and turns on encoder execution status; `=names` keeps only the labels, because the status option changes how the GPU runs and hid a hang. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs#L36-L41]
- `VICTORY_GPU_PASS_TIME` times each pass with Metal timestamp counters at stage boundaries (the only sampling point on Apple GPUs); `dispatch` puts each dispatch in its own encoder chained by a fence. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/pass_time.rs#L1-L5]
- A frame line every 64 frames reports draws recorded and encoded, dropped work by reason, heap set bytes and allocations, Metal's `currentAllocatedSize` and the process footprint. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L460-L466]
- `VICTORY_TRACE_MEMORY=<s>` periodically breaks memory down by kind: texture copies by format and size, render targets, span and wrapped buffers, held pools, the host's own growing tables and the malloc zones. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md#L141-L153]
- The project uses no programmatic GPU capture; Apple's validation (`MTL_DEBUG_LAYER=1`, `MTL_SHADER_VALIDATION=1`) appears in its test commands, and `VICTORY_CAPTURE=<folder>` saves presented frames as PNG. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/native-host.md#L1359-L1364]

## What happens to unimplemented work
<!-- tags: topic=graphics; platform=macos; concern=quality,compatibility; keywords=not implemented, dropped work, refused shader, warn once, counters, E_NOTIMPL, lo no implementado, trabajo descartado -->
- A draw or dispatch the host cannot run is dropped alone, counted by reason and warned once per reason; the submission and its fences go on, and the counts appear in the periodic frame line. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/glue.rs#L2036-L2054]
- A shader the host cannot run is refused with a named reason and counted, and its work is dropped; graphics shaders reading title memory at computed addresses, compute heap indexing and multisampling were among the refusals listed. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L670-L675]
- The memory ceiling is logged rather than enforced: the line that creates the Metal device prints `recommendedMaxWorkingSetSize`, the title's declared memory and the configured and suggested texture budgets. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-gpu/src/native/glue.rs#L231-L262]

## Design versus code
<!-- tags: topic=graphics; platform=macos; concern=governance; keywords=design versus code, metal 3, no mtl4, residency set, pool priming, design versus code -->
- D3D12.X does not go to the Metal 4 API: the code uses Metal 3 command buffers and encoders plus `MTLResidencySet`, with no `MTL4*` API. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/crates/victory-metal/src/metal.rs#L20-L24]
- Wrapping pools once at start-up, priming them with a dummy dispatch and keeping them resident with an `MTLResidencySet` is the design document's plan; the code wraps pools lazily at first GPU use, does not prime them, and by default names pool buffers per encoder. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/metal-backend.md#L608-L615]
