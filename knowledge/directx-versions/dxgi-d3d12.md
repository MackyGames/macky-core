---
summary: DXGI and Direct3D 12 in macky-core: porting checklist for a D3D12 game, the x64 COM bridge for d3d12.dll and dxgi.dll over the C++ Metal 4 slice, DXIL to Metal through Metal Shader Converter with the game's root signature, known gaps from KANBAN, traps (pendiente log, macOS 15 target, bindless), AoM Retold
tier: advisory
last_verified: 2026-12-06
review_by: 2027-06-06
sources:
  - publisher: macky-core (include/macky/x64_recomp/x64_d3d12_bridge.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp
  - publisher: macky-core (include/macky/d3d12/d3d12_device.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/d3d12_device.hpp
  - publisher: macky-core (include/macky/d3d12/dxil_translator.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/dxil_translator.hpp
  - publisher: macky-core (include/macky/dxgi/dxgi_device.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/dxgi/dxgi_device.hpp
  - publisher: macky-core (src/render_core/frontends/d3d12/dxil_translator_msc.cpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp
  - publisher: macky-core (KANBAN.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md
  - publisher: macky-core (docs/directx-arquitectura.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md
  - publisher: macky-core (docs/directx-cobertura.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md
  - publisher: macky-core (docs/vivid-estudio.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/vivid-estudio.md
  - publisher: aomretold-mac (AGENTS.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md
---

# DXGI and Direct3D 12 in macky-core

> Describes macky-core main on 2026-12-06 from header comments and KANBAN.md. The D3D12 and cache code is being changed on other branches right now, so method-level status is deliberately not listed: read `PendingCalls()` and the `[x64 d3d12] pendiente:` log lines of the build you test. Wine and vkd3d behaviour is in `knowledge/directx/wine-dxgi-vkd3d.md` and `knowledge/directx/vkd3d-proton-d3d12.md`.

## Porting checklist
<!-- tags: topic=graphics,reverse-engineering; platform=macos,windows; concern=compatibility; keywords=checklist, d3d12, dxgi, primer paso, nuevo juego, DXIL, root signature, bindless, ordinal 101, D3D12Core.dll, agility sdk -->
- Confirm the executable is PE32+ and the CPU path first: D3D12 games go through `X64HybridExecutor`, and the COM bridge is registered after `LoadPe` or `Reset`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Check how the game imports the exports: AoM Retold imports `d3d12.dll` by ordinal 101 and 102, which the bridge maps to `D3D12CreateDevice` and `D3D12GetDebugInterface` from the Wine/vkd3d export table, not from the (encrypted) game code. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Count the shaders and check whether they embed a root signature (`RTS0` part): a bindless engine ships none, and the translator then needs the root signature the game builds in code. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]
- Find how the game loads the Agility SDK (`d3d12_agility/D3D12Core.dll`) and which shader model it needs (AoM: SM 6.2 for 2 925 shaders and 6.5 for 39, 17 with ray query); the Agility loading mechanism was an open question for AoM. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- Pass `shader_cache_dir` as `~/Library/Application Support/MackyGames/<Game>`, never inside the `.app`; empty means memory cache only. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Run with `trace = true` and collect the "pendiente" log lines; the first unimplemented call in the game's start-up path is the next task (for AoM: `CheckFeatureSupport` for OPTIONS and OPTIONS5). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Check the redistribution licence text of Apple's Metal Shader Converter before packaging `libmetalirconverter.dylib` in a `.app`; the architecture notes list it as an open decision for the first DX12 game. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md]

## What macky-core implements
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=x64_d3d12_bridge, d3d12_device, dxgi_device, metal 4, MTL4CommandAllocator, fence, swap chain, CAMetalLayer, queues, barrier, implementado -->
- A guest COM bridge registers `D3D12CreateDevice` (also by ordinal 101), `D3D12GetDebugInterface` (102), `D3D12SerializeRootSignature`, `D3D12SerializeVersionedRootSignature` and `CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Guest objects are real COM objects: a guest-heap block whose first qword is a vtable of import trampolines (`macky.d3d12!<Interface>::<Method>`) in the order of `d3d12.h` and `dxgi*.h`; `QueryInterface` answers the real IIDs and reference counts are real. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Behind the vtables is a pure C++17 slice (`macky::d3d12`, `macky::dxgi`) over `render_core/gpu/` on Metal 4; objects are C++ owners, `ExecuteCommandLists` is `GpuDevice::Submit`, and the slice is single-threaded like `GpuDevice`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/d3d12_device.hpp]
- The first slice (2026-11-30) covers: command queues DIRECT, COMPUTE and COPY, a fence with events backed by a timeline, a basic command list with `DrawInstanced`, `DrawIndexedInstanced` and `CopyBufferRegion`, barrier merging (4 into 1), `ClearRenderTargetView` as a load action, and a swap chain with `ResizeBuffers`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Factory interfaces up to 6 and swap chains up to 3 are offered; the root signature is parsed from `RTS0` and normalised to version 1.1 so the translator receives the layout the game built. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The device reports feature level 11_0 by default (`max_feature_level`); a higher level is raised per game only when the features it needs exist. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- `layer_for_hwnd` supplies the `CAMetalLayer` of a guest HWND; without it the swap chain is headless and `Present` only rotates the back buffer index. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- UPLOAD and READBACK buffers are CPU-visible with counted nested `Map`/`Unmap`; the read range is ignored because shared memory is coherent on Apple Silicon. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/d3d12_device.hpp]
- D3D12 goes straight to `gpu/`, skipping the `implicit/` layer (state tracker, renaming) used for older APIs. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md]

## Known gaps
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=gaps, brechas, missing, CheckFeatureSupport, descriptor tables, SRV, UAV, CBV, sampler, CopyTextureRegion, Dispatch, ExecuteIndirect, placed resources, IDXGIOutput, BC7, BC6H, faltantes -->
- Backlog "next for AoM" (KANBAN): `CheckFeatureSupport` OPTIONS and OPTIONS5; SRV, UAV and CBV views and samplers; descriptor tables, `CopyTextureRegion`, `Dispatch`, `ExecuteIndirect`; placed and reserved resources and heaps; `IDXGIOutput` and adapters 2 to 4; a swap chain on a `CAMetalLayer` per HWND; a real PSO from the metallib with the root signature's argument buffer layout. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The device header lists as open: root signatures and descriptor tables, SRV/UAV/samplers, compute, bundles, per-instance input data and `StartInstanceLocation != 0`, rect clears, re-executing a closed list without `Reset`, and split barriers (the bridge work in the item above may have moved some of these). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/d3d12_device.hpp]
- Packaging `libmetalirconverter.dylib` into `Frameworks/` of the `.app` is pending. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Backlog from the VIvid reading: BC4 to BC7 (and sRGB), RG11B10, RGB9E5 and integer formats are missing in `gpu_types.hpp`, to be added with a test of BC6H signed and unsigned (DXGI 95 is `BC6H_RGBUfloat`). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Backlog: GPU errors are not visible (no `MTL4CommitOptions` feedback handler in `GpuDevice::Submit`), `Map` copies whole UPLOAD and READBACK buffers on every submit and wait, and unimplemented calls print one line per draw instead of a summary. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Backlog: the "Preparando el juego" step for D3D12 (pipeline list keyed by DXIL of each stage, root signature and state) does not exist; pipelines compile on the first draw that needs them. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Backlog: DXGI reports all of `recommendedMaxWorkingSetSize` as both dedicated and shared video memory, which is too much on 16 GB Macs; it still has to be measured in AoM. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- As of the 2026-11-30 entry, AoM Retold did not yet reach the creation of the device. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]

## Traps and symptoms
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=pendiente, PendingCalls, E_NOTIMPL, macOS 15, minimum-os-build-version, globallycoherent, Unbounded arrays require specifying a root signature, Compilation failed, RTS0 -->
- Unimplemented methods answer the documented HRESULT for that case or `E_NOTIMPL`, are logged once as `[x64 d3d12] pendiente: <Interface::Method>` and counted in `PendingCalls()`; nothing is faked, so a game that fails after that line is blocked by that method. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]
- Convert with a minimum deployment target of macOS 15.0.0: with the default target the converter rejects `dx.op.atomicBinOp` on `globallycoherent` textures. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]
- Without the game's root signature, 2 542 of AoM's 2 964 shaders fail with "Unbounded arrays require specifying a root signature"; with it set as the global root signature they convert. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]
- A failed conversion always ends with "Compilation failed"; the cause is the line before it. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- The converter manual documents no import of a D3D12 root signature blob, so the blob is decoded and rebuilt as an `IRVersionedRootSignatureDescriptor`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]
- Check that the build found `libmetalirconverter`: without it macky-core uses a stub translator that fails every request explicitly and logs why. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/dxil_translator.hpp]
- Do not read Metal 4 features the slice does not back: the feature level stays at 11_0 until the features of a higher level exist. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_d3d12_bridge.hpp]

## Shaders
<!-- tags: topic=graphics; platform=macos; concern=compatibility,performance; keywords=DXIL, metal shader converter, msc, libmetalirconverter, metallib, shader cache, hash, FNV-1a, kCacheFormat, SM 6.2, SM 6.5, translate at pipeline creation -->
- D3D12 shaders are DXIL, translated by Apple's Metal Shader Converter (native arm64) into a Metal library (AIR in `.metallib` bytes) plus an entry name; there is no DXBC or common-IR step on this path. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/dxil_translator.hpp]
- A shader is translated when the game creates the pipeline state that uses it, together with that pipeline's root signature; a cache entry is keyed by an FNV-1a hash of the DXIL bytes plus the root signature blob and is written atomically on disk. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/dxil_translator.hpp] [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The implementation is built only when CMake finds the library (`MACKY_HAS_METAL_IRCONVERTER`); otherwise a translator whose `Available()` is false is used. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]
- The device answers `D3D12_FEATURE_SHADER_MODEL` with the translator's `HighestShaderModel()` (0x62 = SM 6.2). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/d3d12/dxil_translator.hpp]
- Backlog: one `IRCompiler` per thread plus mutexes on the caches before compiling in the background; add `SamplerLODBias` and `TextureMinLODClamp` to the cache key; put `IRErrorGetPayload` text in the rejection reason. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The whole AoM shader set is meant to be pre-translated at install; there is no DXIL compilation at run time in the game. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- Manual and measurements of the converter (layouts, root signature JSON, bindless, deployment targets, speed): `knowledge/metal-shader-converter/manual-4.0.md` and `knowledge/metal-shader-converter/measured-dxil-conversion.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp]

## Performance notes
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=pipeline compile, first draw, prewarm, MTLBinaryArchive, present, nextDrawable, Map copy, residency set, rendimiento -->
- The pipeline compiles in the first draw today (`d3d12_device.cpp:256` and `gpu_metal4.mm:644` walks every archive); the Backlog plan is a pipeline list and prepare step as in NX2Apple, with pipelines compiled off the render thread under a per-frame budget. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The Backlog also lists a memory line at GPU start-up, presentation that does not block the game thread (ask for the drawable off it, or skip presenting when the window is hidden) and a shader sweep tool in `tools/macky`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- Metal 4 mapping used by `gpu/`: `MTL4CommandAllocator`, `MTL4CommandBuffer`, `MTLHeap`, `MTLSharedEvent`, `MTLResidencySet` and a bindless heap of `IRDescriptorTableEntry`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md]

## Further reading
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility,performance; keywords=wine dxgi, vkd3d, vkd3d-proton, vivid, nx2apple, metal shader converter, lecturas, referentes -->
- DXGI objects, swap chain, queues, fences, root signatures, descriptor heaps, resources and heaps in Wine/vkd3d: `knowledge/directx/wine-dxgi-vkd3d.md`; vkd3d-proton (RTS0 serialize and parse, which root signature a PSO uses when DXIL has none, PSO cache key): `knowledge/directx/vkd3d-proton-d3d12.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- A D3D12 title on Metal with the same converter: `knowledge/vivid/gpu-pipelines-and-memory.md`, `knowledge/vivid/shader-translation.md`, `knowledge/vivid/metal-backend-and-resources.md`, `knowledge/vivid/textures-and-formats.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/vivid-estudio.md]
- Pipeline lists, prepare step, archives and invalidation: `knowledge/nx2apple/pipelines-and-prewarm.md`; Metal layers: `knowledge/metal/metal-translation-layers.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- The method-by-method D3D12 and DXGI matrices (sections 6 and 7 of `docs/directx-cobertura.md`) count 0 % toward a guest `.exe` because they were written when the COM bridge was not merged, while KANBAN lists the bridge as done (`a03886d`); use them for the list of methods, not for status. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]

## Games using it in MackyGames
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=aomretold-mac, Age of Mythology Retold, AoMRT_s.exe, gta6-mac, VIvid -->
- `aomretold-mac` (Age of Mythology Retold, PE32+): D3D12 plus DXGI, 2 964 DXIL shaders in `ShaderCacheDX12.bar`, all bindless; its notes list as open, besides the D3D12 items above, exception delivery to the guest and the middleware choice (FMOD, Bink 2, PlayFab). [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
