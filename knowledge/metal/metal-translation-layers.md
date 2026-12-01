---
summary: What MoltenVK (Vulkan to Metal) and DXMT (Direct3D 10/11/12 to Metal) do on Metal - argument buffers, residency sets, hazard tracking and fences, render pass merging and clears as load actions, pipeline and shader caches, async compilation, Metal limits (border colors, D24, buffer slots, triangle fans), encode thread, licenses
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: MoltenVK (MoltenVK/MoltenVK/GPUObjects, Commands)
    url: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDevice.mm
  - publisher: DXMT (src/dxmt/dxmt_context.cpp)
    url: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp
  - publisher: DXMT (src/d3d11, src/d3d12)
    url: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_context_impl.cpp
  - publisher: Apple (Metal SDK header MTL4CommandEncoder.h, macOS 26 SDK)
    url: https://developer.apple.com/documentation/metal/mtl4commandencoder
---

# Metal translation layers: MoltenVK and DXMT

> Facts only. MoltenVK at commit 5189f8d, DXMT at commit f0f9000 (both 2026-11-30). What
> macky-core decides from them is in `docs/vulkan-proton-referentes.md`.

## Argument buffers and binding
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=argument buffer, gpuResourceID, gpuAddress, bindless, dirty tracking, argument buffers, enlace de recursos, bits sucios -->
- MoltenVK writes Metal 3 argument buffers directly: textures and samplers as `gpuResourceID`, buffers as `gpuAddress + offset`, without argument encoders. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDescriptorSet.mm#L881-L923]
- MoltenVK keeps one `MTLBuffer` per descriptor pool and caches its GPU address. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDescriptorSet.mm#L2005-L2015]
- DXMT re-encodes a stage's argument table only for slots whose dirty bit matches the shader's reflected slot mask; a shader change dirties all of that stage. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_context_impl.cpp#L3293-L3333]
- DXMT encodes each sampler as three qwords: its resource ID, a clamped cube-map sampler, and the LOD bias, so the bias does not need a sampler state per value. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp#L303-L380]
- DXMT puts vertex buffers in the argument table as GPU addresses, which avoids clashes between vertex buffer and other buffer slots. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp#L82-L110]
- DXMT's D3D12 descriptor heaps are argument buffers of `gpuResourceID` and `gpuAddress` values. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d12/d3d12_descriptor_heap.cpp#L165-L231]

## Residency
<!-- tags: topic=graphics; platform=macos; concern=performance,quality; keywords=MTLResidencySet, useResource, residency, residencia -->
- MoltenVK uses one device-wide `MTLResidencySet` added to every queue, with add/remove plus `commit` under a lock, and falls back to `useResource` without it. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDevice.h#L980-L1011]
- DXMT's D3D11 path still declares residency per encoder with `useResource`, deduplicated per encoder and stage. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_residency.hpp#L30-L78]
- DXMT's D3D12 path uses one global residency set on the queue and skips buffers suballocated from heaps. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d12/d3d12_device.cpp#L1262-L1292]

## Hazards, barriers and ordering
<!-- tags: topic=graphics; platform=macos; concern=quality,performance; keywords=hazard tracking, untracked, MTLFence, barrier, render pass merge, load action clear, copy between draws, barreras, orden de copias, fusión de pasadas -->
- MoltenVK creates heaps with tracked hazards and relies on Metal's tracking for most ordering. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDeviceMemory.mm#L226]
- With residency sets and argument buffers, MoltenVK's pipeline barrier outside a render pass ends the encoder and waits on per-stage `MTLFence` slots. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/Commands/MVKCmdPipeline.mm#L115-L221]
- On tile-based GPUs, an image barrier to the general layout or an input-attachment read inside a pass restarts the Metal render pass. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/Commands/MVKCmdPipeline.mm#L172-L198]
- DXMT makes every buffer and texture untracked and orders encoders itself with per-resource read/write trackers that emit `waitForFence`/`updateFence`. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_deptrack.hpp#L10-L35]
- Inside a render pass DXMT does a fragment-to-fragment barrier with a tile dispatch; a fragment-to-vertex dependency is only warned about. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp#L815-L845]
- A copy issued between draws makes DXMT end the current render pass and open a blit pass. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_context_impl.cpp#L4299-L4343]
- At flush DXMT walks the encoder list backwards: a clear followed by a render becomes `LoadActionClear`, render then clear makes the store DontCare, a resolve folds into the store action, and compatible consecutive passes merge. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp#L1275-L1459]
- Two passes are not merged when the later vertex stage depends on the earlier fragment stage. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_context.cpp#L1378-L1442]
- In Metal 4, a queue barrier only orders against earlier encoders; ordering inside one encoder needs `barrierAfterEncoderStages:beforeEncoderStages:`. [Apple: https://developer.apple.com/documentation/metal/mtl4commandencoder]

## Pipeline and shader caches
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=MTLBinaryArchive, shader cache, async compile, worker pool, sqlite, caché de shaders, compilación asíncrona -->
- MoltenVK's pipeline cache stores compressed MSL and conversion metadata, not Metal binaries, and does not use `MTLBinaryArchive`. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm#L2621-L2662]
- DXMT stores compiled shaders in a SQLite database per Metal version, keyed by shader SHA-1 and variant digest; `DXMT_SHADER_CACHE=0` disables it. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_pipeline_cache.cpp#L147-L157]
- DXMT compiles shader variants and pipelines on a worker pool (2 threads up to twice the core count); the draw blocks in `GetPipeline` until ready. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_tasks.hpp#L17-L56]
- DXMT's Wine bridge can pass binary archives, but no D3D11/D3D12 code calls it. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/winemetal/unix/winemetal_unix.c#L2675-L2702]

## Metal limits and workarounds
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=border color, D24S8, Depth32Float_Stencil8, buffer slots, triangle fan, primitive restart, mirror clamp, límites de metal, color de borde -->
- Metal has three border colors; MoltenVK falls back to transparent black and DXMT warns when no exact match exists. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/Vulkan/mvk_datatypes.mm#L344-L354]
- Both substitute D24 depth with `Depth32Float_Stencil8` on Apple GPUs (DXMT flags it as emulated D24). [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_format.cpp#L710-L735]
- MoltenVK maps vertex buffers from the top of the 31 buffer slots downward to avoid clashing with other buffers. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKDevice.mm#L4905-L4907]
- MoltenVK turns triangle fans into an indexed-indirect triangle draw and 8-bit indices into 16-bit with a compute pass. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/Commands/MVKCmdDraw.mm#L182-L186]
- Metal's primitive restart cannot be disabled, so MoltenVK only warns. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm#L885-L902]
- DXMT maps D3D11 mirror-once to `MirrorClampToEdge` and depth clip to `setDepthClipMode`. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_state_object.cpp#L55-L75]

## DXMT threading and Map
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=encode thread, command chunk, map discard, staging, hilo de codificación -->
- DXMT records D3D11 commands as lambdas into one of 32 command chunks; a separate encode thread replays each chunk into a Metal command buffer and commits it. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/dxmt/dxmt_command_queue.cpp#L120-L185]
- `Map(WRITE_DISCARD)` takes the next suballocation or renames in a new allocation on the encode thread and dirties the bindings that used it. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d11/d3d11_context_imm.cpp#L124-L181]
- DXMT uses no Metal 4 (`MTL4*`) API at this commit; its highest Metal version is 3.2. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/winemetal/winemetal.h#L1971-L1974]
- D3D12 `ResourceBarrier` is a no-op in DXMT because everything is force-synchronized. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/src/d3d12/d3d12_command_list.cpp#L1307-L1310]

## Licenses
<!-- tags: topic=graphics; platform=macos; concern=licensing; keywords=apache, lgpl, mit, licencia -->
- MoltenVK is under Apache 2.0. [MoltenVK: https://github.com/KhronosGroup/MoltenVK/blob/5189f8de86ec365860f63bf1da736815cfaea5cd/LICENSE]
- DXMT is LGPL 2.1 or later (CodeWeavers); releases up to v0.80 were MIT. [DXMT: https://github.com/3Shain/dxmt/blob/f0f9000034f5c67d20798784df0cf53d9db6976d/LICENSE]
