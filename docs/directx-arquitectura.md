# DirectX architecture (DX6–DX12) in `macky-core`

Consolidated document after auditing `macky-core` against Wine (`wined3d` / `vkd3d`), Vulkan (`DXVK` / `D7VK` / `vkd3d-proton`) and Apple `D3DMetal`, under the ecosystem rules: **no Wine, no Rosetta 2, no MoltenVK, a single direct layer to Metal, unified memory and AOT shaders at install time**.

---

## 1. Map by DirectX version: what we adopt and what we avoid

| Version | Wine / Vulkan reference | Strategy in `macky-core` (native ARM64 Metal) | Games that need it |
|---|---|---|---|
| **DDraw / DX6–7** | Wine `ddraw` (per-version thunks + `cpu_blitter` + P8 palette in a shader); D7VK delegates 2D to another DLL | **`ddraw_metal`**: surfaces in guest memory read by Metal without a copy (`bytesNoCopy`), exact 2D blitter on CPU/NEON, the GPU only composes the final frame with the P8 palette and an exact *color key* over `R16Uint`. D3D6/7 fills `GpuDrawDesc` directly (subject to Phase 0). | `sims1-mac`, `tarzan-mac` |
| **DX8** | DXVK `d3d8` over an internal `d3d9` bridge; `crosire/d3d8to9` uses D3DX for shaders | **D3D8 personality over `x86_d3d9_bridge`:** a second set of vtables over the same `Bridge` (no D3DX and no extra layer; crosire only as a reference). **Implemented only when a game in Phase 0 asks for it.** | To be confirmed (`pop-trilogy-mac` SoT) |
| **DX9** | Wine `wined3d` (dirty bits + GLSL/SPIR-V); DXVK `d3d9` (dirty flags, `dxso`→SPIR-V, CS thread) | **Already exists in `x86_d3d9_bridge.cpp` + `metal_backend.mm` + `d3d9_shader_translator.cpp`.** Close the P0/P1 gaps (silent fallbacks, inflated caps, empty state blocks, shared stencil/depth, mipmaps/cube/volume, FFP) and optimize P2. | `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac`, `pop-trilogy-mac` |
| **DX10** | Wine and DXVK implement `d3d10core` as a thin facade over `d3d11`, sharing `dxgi` and the DXBC translator | **Facade over `d3d11` + shared `dxgi`.** Immutable state maps almost 1:1 to Metal. Our own `DXBC → IR → MSL` translator (with DXVK+SPIRV-Cross only as an oracle in `tests/`). | None yet (wait for Phase 0) |
| **DX11** | DXVK `d3d11` (CS thread, `Map(DISCARD)` through a ring, DXBC SM5→SPIR-V); Apple `D3DMetal` (x86_64/Wine/not redistributable) | **`frontends/d3d11` + `implicit/` core** over `gpu/`. Deferred contexts via `cmd_stream`, resources initially *tracked* in Metal, DXBC SM5 in the same IR→MSL translator. | `aomretold-mac` (only if Phase 0 rules out DX12) |
| **DX12** | `vkd3d-proton` (flat descriptor heap, merged barriers, `dxil-spirv`); Apple `D3DMetal` (blocked by license + Rosetta) | **`frontends/d3d12` straight to `gpu/` (skips `implicit/`):** almost 1:1 mapping to Metal 4 (`MTL4CommandAllocator`, `MTL4CommandBuffer`, `MTLHeap`, `MTLSharedEvent`, `MTLResidencySet`, bindless heap of `IRDescriptorTableEntry`). DXIL → AIR shaders with **Metal Shader Converter** (native ARM64) in "Preparing shaders" ("Preparando shaders"). | `aomretold-mac` (priority over DX11; first requires x64 `x86_recomp`) |

---

## 2. Unified architecture in `render_core`

```text
render_core/
  frontends/        ddraw/ | d3d8/ | d3d9/ | d3d11/ (+ d3d10/ facade) | d3d12/ | dxgi/
  implicit/         state_tracker, pass_tracker, rename (DISCARD ring), fixedfunc/  [NOT used by D3D12]
  shader/           ir/ ← sm1_3/ | dxbc/ → msl/   |   dxil/ (Metal Shader Converter)   |   aot/
  gpu/              pure Metal without D3D enums: device, heaps, ring, descriptors, state/PSO, cmd_stream, presenter
```

### Key design rules
1. **`gpu/` does not know Direct3D:** the D3D9 enums move out of `MetalBackend::Draw` into `frontends/d3d9`; `gpu/` works with state handles, attachment formats, stencil, MRT and MSAA.
2. **A single real path for D3D9:** `src/render_core/d3d9_device.cpp` is only a demo (`hello_d3d9_triangle`); every real game uses `x86_d3d9_bridge.cpp`. Do not invest in `d3d9_device.cpp`.
3. **A single `cmd_stream` (record/replay):** it serves D3D9, D3D11 deferred contexts and D3D12 *bundles*.
4. **Zero copies in presentation and dynamic buffers:** remove the CPU→GPU readback from `PresentFrame` (keep `NotifyPresentFrame` only for dumps/tests) and use a ring in `MTLStorageModeShared` for constants and `LOCK_DISCARD`.
5. **Real AOT in "Preparing shaders":** compile every shader and pipeline in the manifest at install time into a `MTLBinaryArchive`, not on the first `Draw`.

---

<a id="3-hallazgos-críticos-en-el-código-actual"></a>

## 3. Critical findings in the current code

1. **Draws silently lost (`x86_d3d9_bridge.cpp`):** outside capture frames, every draw that falls to a fallback (stencil, wireframe, point lists, >4 stages, cube/volume, untranslated shaders) is discarded without a log.
2. **Inflated caps (`x86_shims_dx.cpp`):** `D3DCAPS9` and `CheckDeviceFormat` advertise stencil, 4 MRT, lights, clip planes, cube/volume and float RTs that are not implemented yet.
3. **Empty state blocks (`x86_d3d9_bridge.cpp`):** `Capture`, `Apply` and `Begin/EndStateBlock` are no-ops; in `sims2-mac` (static D3DX9) this can leak state between materials.
4. **`LoadLibraryA/W` lies about DLLs that do not exist (`x86_shims_kernel.cpp`):** it returns a fake handle for any name, which blocks `tarzan-mac` when it loads `glide2x.dll` (it must return `NULL` + `ERROR_MOD_NOT_FOUND = 126`).
5. **No tests for the D3D9 bridge:** `ctest` today covers neither `x86_d3d9_bridge.cpp` nor `MetalBackend::Draw`.

---

## 4. Closed and open decisions

- **Minimum macOS (closed):** set to **macOS 26** for all of MackyGames; `gpu/` is written once over **Metal 4**. Depending on user feedback, we will evaluate whether to add a Metal 3 fallback.
- **`d3d9_device.cpp` demo (closed):** it stays frozen only as an example/quick test (`hello_d3d9_triangle`), with no work invested in it.
- **Metal Shader Converter redistribution license (open):** check the exact text of the `LICENSE` in Apple's package before bundling `libmetalirconverter.dylib` into a `.app` (applies when a DX12 game enters implementation).

- **Pipelines, prewarm and packaging according to NX2Apple:** see [nx2apple-estudio.md](nx2apple-estudio.md).
