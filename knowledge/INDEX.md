# INDEX — macky-core knowledge

> Router for this repo's knowledge. `kb search` includes it when run from this repo.
> Facts from reference projects (DirectX, Metal, binary translation). Each rule cites its source.
> What macky-core decides from them lives in `docs/`, not here.

| Base | File | What for |
|---|---|---|
| nx2apple | `nx2apple/pipelines-and-prewarm.md` | Metal pipelines in NX2Apple / nxnative / MacNativeGames: prewarm lists, prepare step, Metal 4 bases, archive files with `.keys`, compaction, invalidation, memory cost, Metal crashes, system Metal cache |
| nx2apple | `nx2apple/recompilation-and-packaging.md` | nxnative rewriter and fingerprinted patches, x86recomp static lifting (x87, memory ordering, distribution), build seeds, Mac app packaging and signing, diagnostics and benchmarks |
| nativeps5 | `nativeps5/cpu-translation-and-runtime.md` | nativeps5 (PS5 x86-64 to arm64, AOT): tier-1 lazy translator instead of an interpreter, jump-table discovery, flag and vector liveness, AVX, TSO lowering and relax lists, guest/host bias, fault emulation on 16K pages, HLE shims, threads and yield churn |
| nativeps5 | `nativeps5/game-data-gpu-and-components.md` | nativeps5 per-game profiles without game data, data-only patches tied to build ID, hash-only shader lists with no-game-code proof, prepare flow and times, AGC/Kyty to Vulkan to KosmicKrisp on Metal 4, measured fps, components and GPL-2.0 licences |
| steam | `steam/lsteamclient.md` | Proton/NotProton lsteamclient: steamclient boundary and exports, versioned interface wrapping, libclang thunk generation, Win vs native ABI and pack(4)/pack(8), callback and call-result conversion, calls back into game code, Steam Input, macOS overlay, licenses |
| steam | `steam/launch-integration.md` | Proton steam_helper and NotProton steam-shim/launcher: SteamAppId/SteamGameId, registry keys and files steam_api expects, steam.exe forwarding and restart, SteamStub handshake, anti-cheat runtimes |
| metal-shader-converter | `metal-shader-converter/manual-4.0.md` | Apple Metal Shader Converter 4 manual: automatic vs explicit resource layout, root signatures and their JSON, unbounded (bindless) arrays, descriptor tables and heaps, libmetalirconverter API, deployment targets and feature OS requirements, AOT vs run time |
| metal-shader-converter | `metal-shader-converter/measured-dxil-conversion.md` | MSC 4.0.3 measured on AoM Retold (2 964 DXIL): macOS 15 target required, bindless shaders need the engine root signature, BANG .hlslc carry no RTS0, conversion speed |
| directx | `directx/wine-ddraw.md` | Wine ddraw: DirectDraw 1-7 vtables per version, Flip as texture swap, Blt/clipper walk, color fill as clear, GetDC and front-buffer update, cooperative level rules, vblank stubs, Direct3D 1-7 device creation rules and FPU control word |
| directx | `directx/wine-d3d8.md` | Wine d3d8 over wined3d: DWORD handles for shaders and state blocks, FVF vs shader handle, D3DVSD declaration conversion, ZBIAS and RESZ quirks, texture-stage vs sampler state, base vertex index, managed uploads, CopyRects checks, caps |
| directx | `directx/wine-dxgi-vkd3d.md` | Wine dxgi and vkd3d (D3D12): swap chain worker and frame latency, queued ExecuteCommandLists, fences and workers, barriers, lazy render passes and pipelines, root signature layout, descriptor heaps, heap memory types, Map rules, stubs |
| directx | `directx/dxvk-d3d9.md` | DXVK D3D9 on Vulkan: ordered command stream, StretchRect/GetRenderTargetData on GPU, render target sampled as texture (feedback hazards), FFP ubershader, base vs optimized pipelines, IR shader cache, depth bias scale, float emulation, per-game config (The Sims 2, PoP), license |
| directx | `directx/vkd3d-proton-d3d12.md` | vkd3d-proton D3D12 on Vulkan: RTS0 serialize/parse, which root signature a PSO uses when DXIL has none, DXIL translated at PSO creation, root parameter layout and bindless tables, descriptor heaps, PSO cache key, fences and submission thread, app workarounds, license |
| metal | `metal/metal-translation-layers.md` | MoltenVK and DXMT on Metal: argument buffers, residency sets, hazard tracking, fences and Metal 4 encoder barriers, render pass merging and clears as load actions, shader caches and async compile, Metal limits, DXMT encode thread, licenses |
| macbox | `macbox/setup-pinning-and-state.md` | MacBox (Wine/Rosetta/D3DMetal launcher): pinned engine checkout and verification, user-supplied runtime import and dylib relocation, platform checks, state folder layout, state import, locking, provenance and license rules |
| macbox | `macbox/launch-and-ux.md` | MacBox launching: fixed launch profile, environment isolation, per-run logs with JSON manifest, dry-run, engine pin updates, CLI/double-click UX, validation report style |
| ghidra | `ghidra/apple-silicon-setup.md` | Ghidra 12.1.4 on Apple Silicon: missing decompiler, x86_64 Makefile trap, arm64 build, heap variable, project path limits |
