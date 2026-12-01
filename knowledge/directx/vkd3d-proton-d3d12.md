---
summary: How vkd3d-proton implements Direct3D 12 on Vulkan - root signature serialization and parsing (RTS0), which root signature a PSO uses when DXIL has none, DXIL translation at PSO creation, root parameter layout (push constants, root descriptors, bindless tables), descriptor heaps, pipeline cache keys and disk cache, fences and queue submission thread, app workarounds, license
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: vkd3d-proton (libs/vkd3d/state.c)
    url: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c
  - publisher: vkd3d-proton (libs/vkd3d-shader/dxbc.c, dxil.c)
    url: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxbc.c
  - publisher: vkd3d-proton (libs/vkd3d/command.c)
    url: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c
  - publisher: vkd3d-proton (libs/vkd3d/cache.c)
    url: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/cache.c
  - publisher: vkd3d-proton (libs/vkd3d/device.c, device_workarounds.c)
    url: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/device_workarounds.c
---

# vkd3d-proton: Direct3D 12 on Vulkan

> Facts only, read from vkd3d-proton at commit 020fc94 (master, 2026-11-30). What macky-core
> decides from them is in `docs/vulkan-proton-referentes.md`.

## Root signature blobs
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=root signature, rts0, D3D12SerializeRootSignature, CreateRootSignature, firma raíz, root signature serializada -->
- `D3D12SerializeRootSignature` and the versioned variant in `d3d12.dll` only forward to the core library. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/d3d12/main.c#L165-L195]
- The unversioned serializer accepts only version 1.0 and returns `E_INVALIDARG` for others; the result is a DXBC container with one RTS0 chunk and a DXBC checksum. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxbc.c#L1384-L1425]
- The parser looks for an RTS0 chunk in a DXBC/DXIL container, falling back to the global root-signature subobject of a DXIL library. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxbc.c#L864-L895]
- Root signatures of versions 1.0, 1.1 and 1.2 are all normalized to 1.2 after parsing. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/vkd3d_shader_main.c#L604-L670]
- `CreateRootSignature` keeps the derived binding layout, not the parsed desc, plus a compatibility hash of the raw RTS0 bytes. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L2122-L2203]

## Which root signature a PSO uses
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=pso, pipeline state, dxil without root signature, embedded root signature, firma raíz embebida, dxil sin root signature -->
- When the PSO desc names a root signature, it is used and any RTS0 embedded in the shaders is ignored, with no compatibility check. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L6326-L6370]
- Only when the PSO desc has none does it build one from the shaders' embedded RTS0; several stages must agree on the hash, and no embedded one at all fails with `E_INVALIDARG`. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L6249-L6324]
- So DXIL without RTS0 is the normal case: the layout comes from the API root signature at PSO creation. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L3072-L3121]

## When DXIL is translated
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=dxil, dxil-spirv, shader translation, create pipeline state, traducción de shaders, creación de pso -->
- DXIL is translated to SPIR-V inside `CreateGraphicsPipelineState`/`CreateComputePipelineState`, not at shader load. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L4936-L4962]
- The chosen root signature becomes the shader interface info passed to the translator, which installs CBV/SRV/UAV/sampler remap callbacks. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxil.c#L1501-L1640]
- Translation is skipped when the SPIR-V comes from the cache; a late-compile path exists for pipeline variants at draw time. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L3372-L3420]

## Root parameter layout
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=root constants, root descriptors, descriptor table, push constants, bindless, buffer device address, constantes raíz, tablas de descriptores -->
- The push-constant block holds, in order, one 64-bit GPU address per root descriptor, the root constants, and one 32-bit heap offset per descriptor table. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L663-L735]
- A descriptor-table resource is read from the global bindless heap at table offset (push constant) plus the range offset and register delta. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxil.c#L212-L264]
- SM 6.6 `ResourceDescriptorHeap` indexes the global heap directly with no table offset. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d-shader/dxil.c#L218-L222]
- Static samplers become immutable samplers in a dedicated set (or embedded samplers with descriptor heaps). [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L1509-L1614]

## Descriptor heaps
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=descriptor heap, setdescriptorheaps, mutable descriptor, descriptor buffer, heap de descriptores -->
- Default heap sizes are the D3D12 tier-2 minimum for CBV/SRV/UAV and 2048 samplers, up to 16M and 1M with descriptor heaps plus ReBAR. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/device.c#L9220-L9279]
- `SetDescriptorHeaps` binds the whole heap once (descriptor heap, descriptor buffer or set, by backend). [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c#L14589-L14617]
- `Set*RootDescriptorTable` only stores the heap offset from the GPU handle and marks the push constants dirty. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c#L14730-L14771]

## Pipeline cache
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=pipeline cache, pipeline library, shader cache, cache key, VKD3D_SHADER_CACHE_PATH, caché de pipelines, clave de caché -->
- The PSO cache key combines a hash of the full state desc, a hash of each stage's DXIL salted with the stage index, and the root signature's RTS0 hash. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/cache.c#L2616-L2774]
- The disk cache goes under `VKD3D_SHADER_CACHE_PATH`, split by executable name and written by a background thread. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/cache.c#L3220-L3260]
- `ID3D12PipelineLibrary` blobs hold a driver pipeline cache, compressed SPIR-V, shader metadata and PSO compatibility data. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/cache.c#L189-L203]
- No general background DXIL compilation was found: translation is synchronous inside PSO creation. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/state.c#L6408-L6423]

## Fences and queues
<!-- tags: topic=graphics; platform=windows; concern=quality; keywords=fence, timeline semaphore, queue, submission thread, wait before signal, cola, valla -->
- `ID3D12Fence` is a CPU-side virtual value with pending updates, backed by timeline semaphores and a fence worker thread. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c#L1539-L1595]
- Each queue has a submission thread that pops WAIT, SIGNAL and EXECUTE items in order. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c#L26531-L26620]
- A queue wait on a value not yet signalled blocks that submission thread until the signal is submitted ("wait before signal"). [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/command.c#L25027-L25085]

## App workarounds and license
<!-- tags: topic=graphics; platform=windows; concern=compatibility,licensing; keywords=VKD3D_CONFIG, app workarounds, steam app id, lgpl, perfil por juego, licencia -->
- Per-game workarounds live in `vkd3d_proton_app_workarounds.json`, matched by executable name or Steam App ID; Age of Mythology Retold has no entry. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/libs/vkd3d/device_workarounds.c#L329-L351]
- vkd3d-proton is under LGPL 2.1. [vkd3d-proton: https://github.com/HansKristian-Work/vkd3d-proton/blob/020fc9441762f67a4176b702f47bfbf7a1972bb4/LICENSE]
