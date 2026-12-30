# DirectX coverage by method: macky-core versus Wine and vkd3d

Method-by-method matrix of the DirectX COM interfaces that `macky-core` implements (or should implement) against the reference implementation in Wine (`ddraw`, `d3d8`, `dxgi`, `wined3d`) and in vkd3d (`libs/vkd3d`, D3D12). It is used to know what is real, what is a stub and what is missing, and to feed the [KANBAN.md](../KANBAN.md). **It does not change code.** D3D9 already has its inventory in [d3d9-brechas.md](d3d9-brechas.md) and is not repeated here.

Date: 2026-11-30. References read in read-only mode: Wine `23d161d8c6b7`, vkd3d `5947216eb136` (shallow clones in `referentes/`). The Wine/vkd3d facts (not our gaps) are curated in the KB: [`knowledge/directx/`](../knowledge/directx/).

## 1. How to read it

- **Our status:** `real` = does what DirectDraw does for our virtual model; `partial` = does the main thing but with a noted limitation; `stub (OK, no effect)` = answers success without doing what Wine does; `stub (error HRESULT)` = answers a fixed `DDERR_*`/`E_*`; `does not exist` = the slot is not even registered or the interface is not offered; `C++ equivalent (no COM)` = DXGI/D3D12 in `render_core`, which are C++ classes and not COM objects (not yet exposed to the guest).
- **References:** `file.cpp:line` is the file name in `src/x86_recomp/` (`x86_ddraw.cpp`) or `src/render_core/frontends/` (`d3d12_device.cpp`, `dxgi_device.cpp`), on this branch. The Wine column gives the function of the most derived vtable and the path inside the Wine/vkd3d repo, plus up to two internal calls it delegates to (extracted from the code, not invented); `stub in Wine` marks bodies with `FIXME` and `E_NOTIMPL`/`DDERR_UNSUPPORTED`.
- **Versions:** in DirectDraw/Direct3D each table merges the versions (`1,2,3,4,7`) and shows the method of the highest version. The percentage counts unique methods per family, not slots per version.
- **"To be confirmed":** a fact I could not verify without the game's executable or without running anything.

## 2. Summary

| API | Unique methods | real | partial | stub OK | stub error | C++ equivalent | does not exist | Real + partial | C++ equivalent |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| DirectDraw 1–7 (DirectDraw, Surface, Palette, Clipper, GammaControl) | 100 | 55 | 16 | 9 | 15 | 0 | 5 | 71 % | - |
| Direct3D 5–7 (IDirect3D…7, Device…7, Viewport, Material, Light, Texture, ExecuteBuffer, VertexBuffer) | 148 | 0 | 0 | 0 | 0 | 0 | 148 | 0 % | - |
| Direct3D 8 | 197 | 0 | 0 | 0 | 0 | 0 | 197 | 0 % | - |
| DXGI (1.0 base + extensions 1.1–1.6) | 141 | 0 | 0 | 0 | 0 | 7 | 134 | 0 % | 5 % |
| Direct3D 12 (base interfaces + extensions) | 199 | 0 | 0 | 0 | 0 | 45 | 154 | 0 % | 23 % |

An honest reading of the numbers:

- **DirectDraw** has full COM towards the guest. **DXGI and D3D12 also have an x64 COM bridge on main** (`src/x64_recomp/x64_d3d12_bridge.cpp`, commits `a03886d` and `4387054`): `CreateDXGIFactory(1,2)`, `D3D12CreateDevice` (ordinal 101) and real vtables on top of the Metal 4 slice, with DXIL translated by Metal Shader Converter. The DXGI and D3D12 percentages in this document were measured on the **C++ equivalent**, before that bridge; they have not been measured again method by method.
- **Unusable PSO instead of failure:** if the converter rejects a shader, the pipeline cannot be built, or the compile guard remembers a crash or a timeout from a previous launch (`<cache>/d3d12_guard/`), `Create*PipelineState` returns `S_OK` with a PSO marked unusable and its reason (e.g. `crashed compiler (remembered)`); its draws and dispatches are discarded and counted by reason (`D3D12DropCounter`). `MACKY_D3D12_STRICT_PSO=1` goes back to `E_NOTIMPL` for debugging.
- **GPU failures and slow work:** a command buffer that fails on the GPU is always logged (`[gpu] command buffer N failed on the GPU after X ms`). `MACKY_GPU_TRACE_SLOW=<ms>` also lists the passes, draws and dispatches of every list that fails or takes longer.
- **D3D12 frame trace (diagnostics, off by default):** `MACKY_D3D12_TRACE=<dir>`; creating `<dir>/go` traces the next two presents into `<dir>/frame<N>/trace.txt` (render passes, draws, dispatches with their pipeline labels and bound descriptors, barriers, deferred clears, and the order the lists are submitted in). A line `out` in the go file also saves the textures each pass or dispatch writes, and `in <label part>` the textures and constant buffers the matching pipelines read, as raw texels. `MACKY_D3D12_WATCH=<name part>` logs every copy and UAV clear into the textures whose debug name contains it, with a histogram of the uploaded bytes. Pipeline labels are `vs:<key> fs:<key>` / `cs:<key>` (the shader cache keys; `MACKY_D3D12_DXIL_DIR=<dir>` saves each DXIL under its key). This is what found AoM's black main menu scene (a dropped depth-to-R32F copy, 2026-12-21).
- **Direct3D 5–7 and Direct3D 8 are 0 %**: no interface exists. 2D DirectDraw is no use to a DX6/7 3D game even if its surfaces are real.
- The D3D12 percentage is inflated by the small complete interfaces (`CommandAllocator`, `Fence`, `DescriptorHeap`) and depressed by the Device/CommandList extensions 1..10, which no known game needs in full. A better reading: what is missing from the **base** interface (sections 7.1 to 7.3).

### What is missing per game

| Game | API | What is missing (beyond what is already real) |
|---|---|---|
| `sims1-mac` (Sims 1) | 2D DirectDraw, possibly D3D6/7 (its `docs/analisis.md` does not yet fill in the API row: **to be confirmed**) | 2D: `GetDC`/`ReleaseDC` (GDI on surfaces), `GetSurfaceFromDC`, `IDirectDrawGammaControl`, FOURCC/DXTn in `CreateSurface` and `GetFourCCCodes`, `Lock` with `DDLOCK_*` and `DDERR_SURFACELOST`, `Blt` with ROP and `DDBLTFX` effects, HWND-only clipper. If it uses Direct3D: all of section 4 (0 %). |
| `tarzan-mac` (Tarzan, DX6) | DirectDraw + Direct3D 6 (`glide2x.dll` fails on purpose to force the DDraw/D3D6 path) | The above plus the complete D3D6 path: `QueryInterface` to `IDirect3D3`, `CreateDevice` (requires a `DDSCAPS_3DDEVICE` surface without z-buffer, and a palette if it is P8), `IDirect3DDevice3` (scene, `DrawPrimitive`/`DrawIndexedPrimitive` and VB versions, render and texture-stage states, `EnumTextureFormats`, `GetCaps`), `IDirect3DViewport3`, `IDirect3DMaterial3`, textures via surface `QueryInterface` to `IDirect3DTexture2`, attached z-buffer. Minimum list inferred from what D3D6 requires; **to be confirmed** against `TARZAN.EXE`. |
| `aomretold-mac` (AoM Retold) | D3D12 + DXGI (x64), also imports `d3d11.dll!D3D11CreateDevice` and `d3dcompiler_47.dll!D3DCompile` | x64 COM bridge for `dxgi.dll`/`d3d12.dll` (on main since `a03886d`; what follows is still missing); `CreateRootSignature` and all of `SetGraphicsRoot*`/`SetDescriptorHeaps`/tables; CBV/SRV/UAV views and `CreateSampler`; `CopyDescriptors*`; `CreateGraphicsPipelineState` from DXIL (today MSL only) and `CreateComputePipelineState` + `Dispatch`; `CopyTextureRegion`/`CopyResource`/`ResolveSubresource`; `CreateHeap`/`CreatePlacedResource`; `CheckFeatureSupport`; `ExecuteIndirect`/`CreateCommandSignature`; queries; `IDXGIFactory1..7`, `IDXGIAdapter1..4`, `IDXGIOutput`, `IDXGISwapChain1..4` (frame latency, `SetFullscreenState`, `ResizeTarget`); `d3d12.dll` ordinals 101/102 to be confirmed. |
| `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac` | D3D9 | See [d3d9-brechas.md](d3d9-brechas.md). |
| `pop-trilogy-mac` | D3D9 (and maybe D3D8 in *Sands of Time*: **to be confirmed**) | D3D9: [d3d9-brechas.md](d3d9-brechas.md). D3D8: all of section 5 (0 %) if any title asks for it. |


## 3. DirectDraw 1–7

Our side: a single table builder per interface (`DirectDrawSlots`, `SurfaceSlots`, `PaletteSlots`, `ClipperSlots` in `src/x86_recomp/x86_ddraw.cpp`); versions only add slots at the end, so a method's status holds for every version where it exists. Wine implements each version as a thin wrapper over the highest version (for example `ddraw_surface1_Flip` serves all of them). `IDirectDraw3` is implemented neither in Wine nor on our side.

### 3.1 IDirectDraw / 2 / 4 / 7

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | 1,2,4,7 | partial `x86_ddraw.cpp:791` | `ddraw7_QueryInterface` (`dlls/ddraw/ddraw.c:133`) | IIDs of IDirectDraw 1/2/4/7 and IUnknown only; IDirect3D/2/3/7 returns E_NOINTERFACE (`:799`) |
| `AddRef` | 1,2,4,7 | real `x86_ddraw.cpp:801` | `ddraw7_AddRef` (`dlls/ddraw/ddraw.c:289`) |  |
| `Release` | 1,2,4,7 | real `x86_ddraw.cpp:802` | `ddraw7_Release` (`dlls/ddraw/ddraw.c:455`) → `ddraw_destroy` |  |
| `Compact` | 1,2,4,7 | stub (OK, no effect) `x86_ddraw.cpp:803` | `ddraw7_Compact` (`dlls/ddraw/ddraw.c:1650`) (trivial) | DD_OK |
| `CreateClipper` | 1,2,4,7 | real `x86_ddraw.cpp:804` | `ddraw7_CreateClipper` (`dlls/ddraw/ddraw.c:3527`) |  |
| `CreatePalette` | 1,2,4,7 | real `x86_ddraw.cpp:805` | `ddraw7_CreatePalette` (`dlls/ddraw/ddraw.c:3586`) → `ddraw_palette_init` |  |
| `CreateSurface` | 1,2,4,7 | partial `x86_ddraw.cpp:806` | `ddraw7_CreateSurface` (`dlls/ddraw/ddraw.c:2873`) → `ddraw_surface_create` | no FOURCC/DXTn (`:534`), no 3D surfaces (real texture, z-buffer); does not require a cooperative level (Wine: DDERR_NOCOOPERATIVELEVELSET) nor reject explicit front/back (DDERR_INVALIDCAPS) |
| `DuplicateSurface` | 1,2,4,7 | stub (error HRESULT) `x86_ddraw.cpp:807` | `ddraw7_DuplicateSurface` (`dlls/ddraw/ddraw.c:3709`) **stub in Wine** | DDERR_UNSUPPORTED |
| `EnumDisplayModes` | 1,2,4,7 | real `x86_ddraw.cpp:808` | `ddraw7_EnumDisplayModes` (`dlls/ddraw/ddraw.c:2466`) → `wined3d_output_get_mode` | modos virtuales fijos |
| `EnumSurfaces` | 1,2,4,7 | stub (error HRESULT) `x86_ddraw.cpp:834` | `ddraw7_EnumSurfaces` (`dlls/ddraw/ddraw.c:3321`) → `ddraw7_CreateSurface`, `wined3d_output_get_display_mode` | DDERR_UNSUPPORTED |
| `FlipToGDISurface` | 1,2,4,7 | stub (OK, no effect) `x86_ddraw.cpp:835` | `ddraw7_FlipToGDISurface` (`dlls/ddraw/ddraw.c:2135`) | DD_OK |
| `GetCaps` | 1,2,4,7 | partial `x86_ddraw.cpp:836` | `ddraw7_GetCaps` (`dlls/ddraw/ddraw.c:1524`) → `wined3d_device_get_device_caps` | DDCAPS fijas (`:751`) |
| `GetDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:842` | `ddraw7_GetDisplayMode` (`dlls/ddraw/ddraw.c:1698`) → `wined3d_output_get_display_mode` |  |
| `GetFourCCCodes` | 1,2,4,7 | partial `x86_ddraw.cpp:849` | `ddraw7_GetFourCCCodes` (`dlls/ddraw/ddraw.c:1790`) → `wined3d_output_get_display_mode`, `wined3d_check_device_format` | returns 0 codes |
| `GetGDISurface` | 1,2,4,7 | real `x86_ddraw.cpp:854` | `ddraw7_GetGDISurface` (`dlls/ddraw/ddraw.c:2340`) → `wined3d_texture_get_sub_resource_parent` |  |
| `GetMonitorFrequency` | 1,2,4,7 | real `x86_ddraw.cpp:862` | `ddraw7_GetMonitorFrequency` (`dlls/ddraw/ddraw.c:1858`) → `wined3d_output_get_display_mode` |  |
| `GetScanLine` | 1,2,4,7 | real `x86_ddraw.cpp:867` | `ddraw7_GetScanLine` (`dlls/ddraw/ddraw.c:2256`) → `wined3d_output_get_raster_status` | virtual VGA 60 Hz clock |
| `GetVerticalBlankStatus` | 1,2,4,7 | real `x86_ddraw.cpp:874` | `ddraw7_GetVerticalBlankStatus` (`dlls/ddraw/ddraw.c:1907`) → `wined3d_output_get_raster_status` |  |
| `Initialize` | 1,2,4,7 | real `x86_ddraw.cpp:880` | `ddraw7_Initialize` (`dlls/ddraw/ddraw.c:2070`) | DDERR_ALREADYINITIALIZED, like an object from DirectDrawCreate |
| `RestoreDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:881` | `ddraw7_RestoreDisplayMode` (`dlls/ddraw/ddraw.c:681`) → `wined3d_restore_display_modes`, `wined3d_output_get_display_mode` |  |
| `SetCooperativeLevel` | 1,2,4,7 | partial `x86_ddraw.cpp:882` | `ddraw7_SetCooperativeLevel` (`dlls/ddraw/ddraw.c:1025`) → `ddraw_set_cooperative_level` | stores hwnd and flags; validates EXCLUSIVE+FULLSCREEN; does not require one of SETFOCUSWINDOW/NORMAL/EXCLUSIVE, nor validates CREATEDEVICEWINDOW/SETFOCUSWINDOW; no effect on the window |
| `SetDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:891` | `ddraw7_SetDisplayMode` (`dlls/ddraw/ddraw.c:1087`) → `wined3d_output_set_display_mode`, `wined3d_swapchain_resize_buffers` | virtual mode (any size at 8/16/24/32 bpp) |
| `WaitForVerticalBlank` | 1,2,4,7 | partial `x86_ddraw.cpp:903` | `ddraw7_WaitForVerticalBlank` (`dlls/ddraw/ddraw.c:2209`) **stub in Wine** | blocks until the vblank of the virtual clock (Wine is a stub that does not wait); BLOCKBEGINEVENT returns DDERR_UNSUPPORTED |
| `GetAvailableVidMem` | 2,4,7 | partial `x86_ddraw.cpp:909` | `ddraw7_GetAvailableVidMem` (`dlls/ddraw/ddraw.c:1974`) → `wined3d_output_get_display_mode`, `wined3d_calculate_format_pitch` | fixed reported total (`kMax32BitReportedVramBytes`) |
| `GetSurfaceFromDC` | 4,7 | stub (error HRESULT) `x86_ddraw.cpp:920` | `ddraw7_GetSurfaceFromDC` (`dlls/ddraw/ddraw.c:2746`) | DDERR_NOTFOUND (there is no GetDC) |
| `RestoreAllSurfaces` | 4,7 | real `x86_ddraw.cpp:925` | `ddraw7_RestoreAllSurfaces` (`dlls/ddraw/ddraw.c:2815`) | nothing is ever lost |
| `TestCooperativeLevel` | 4,7 | real `x86_ddraw.cpp:926` | `ddraw7_TestCooperativeLevel` (`dlls/ddraw/ddraw.c:2308`) | always DD_OK (Metal does not lose resources) |
| `GetDeviceIdentifier` | 4,7 | real `x86_ddraw.cpp:927` | `ddraw7_GetDeviceIdentifier` (`dlls/ddraw/ddraw.c:2672`) → `wined3d_adapter_get_identifier` |  |
| `StartModeTest` | 7 | stub (error HRESULT) `x86_ddraw.cpp:929` | `ddraw7_StartModeTest` (`dlls/ddraw/ddraw.c:2854`) **stub in Wine** | DDERR_UNSUPPORTED |
| `EvaluateMode` | 7 | stub (error HRESULT) `x86_ddraw.cpp:930` | `ddraw7_EvaluateMode` (`dlls/ddraw/ddraw.c:2648`) **stub in Wine** | DDERR_UNSUPPORTED |

### 3.2 IDirectDrawSurface / 2 / 3 / 4 / 7

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,4,7 | partial `x86_ddraw.cpp:939` | `ddraw_surface7_QueryInterface` (`dlls/ddraw/surface.c:228`) → `d3d_device_create` | surface IIDs only; IDirect3DTexture/2, IDirectDrawGammaControl, IDirectDrawColorControl and IDirect3DDevice return E_NOINTERFACE (`:947`) |
| `AddRef` | 1,2,3,4,7 | real `x86_ddraw.cpp:949` | `ddraw_surface7_AddRef` (`dlls/ddraw/surface.c:436`) → `ddraw_surface_add_iface` |  |
| `Release` | 1,2,3,4,7 | real `x86_ddraw.cpp:950` | `ddraw_surface7_Release` (`dlls/ddraw/surface.c:720`) → `ddraw_surface_release_iface` |  |
| `AddAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:951` | `ddraw_surface7_AddAttachedSurface` (`dlls/ddraw/surface.c:2129`) → `ddraw_surface_attach_surface` |  |
| `AddOverlayDirtyRect` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:958` | `ddraw_surface7_AddOverlayDirtyRect` (`dlls/ddraw/surface.c:2453`) (trivial) | there are no overlays (`not_overlay`) |
| `Blt` | 1,2,3,4,7 | partial `x86_ddraw.cpp:959` | `ddraw_surface7_Blt` (`dlls/ddraw/surface.c:1927`) → `ddraw_surface1_Blt` | ROPs other than SRCCOPY/BLACKNESS/WHITENESS fail (`:632`); no DDBLTFX effects (rotation, partial mirroring: to be confirmed) |
| `BltBatch` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:960` | `ddraw_surface7_BltBatch` (`dlls/ddraw/surface.c:3075`) (trivial) | DDERR_UNSUPPORTED (DirectDraw never implemented it) |
| `BltFast` | 1,2,3,4,7 | real `x86_ddraw.cpp:961` | `ddraw_surface7_BltFast` (`dlls/ddraw/surface.c:4563`) → `ddraw_surface_update_frontbuffer`, `wined3d_device_context_blt` |  |
| `DeleteAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:962` | `ddraw_surface7_DeleteAttachedSurface` (`dlls/ddraw/surface.c:2386`) → `ddraw_surface_delete_attached_surface` |  |
| `EnumAttachedSurfaces` | 1,2,3,4,7 | real `x86_ddraw.cpp:977` | `ddraw_surface7_EnumAttachedSurfaces` (`dlls/ddraw/surface.c:3133`) → `ddraw_surface7_AddRef` |  |
| `EnumOverlayZOrders` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1001` | `ddraw_surface7_EnumOverlayZOrders` (`dlls/ddraw/surface.c:3293`) **stub in Wine** | there are no overlays |
| `Flip` | 1,2,3,4,7 | partial `x86_ddraw.cpp:1002` | `ddraw_surface7_Flip` (`dlls/ddraw/surface.c:1523`) → `ddraw_surface1_Flip` | rotates the chain's memory and presents on the virtual vblank; does not return DDERR_NOEXCLUSIVEMODE or DDERR_SURFACELOST |
| `GetAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:1032` | `ddraw_surface7_GetAttachedSurface` (`dlls/ddraw/surface.c:855`) → `ddraw_surface_is_lost`, `ddraw_surface7_AddRef` |  |
| `GetBltStatus` | 1,2,3,4,7 | real `x86_ddraw.cpp:1046` | `ddraw_surface7_GetBltStatus` (`dlls/ddraw/surface.c:3370`) | synchronous blits |
| `GetCaps` | 1,2,3,4,7 | real `x86_ddraw.cpp:1047` | `ddraw_surface7_GetCaps` (`dlls/ddraw/surface.c:2683`) |  |
| `GetClipper` | 1,2,3,4,7 | real `x86_ddraw.cpp:1054` | `ddraw_surface7_GetClipper` (`dlls/ddraw/surface.c:4682`) → `ddraw_clipper_is_valid` |  |
| `GetColorKey` | 1,2,3,4,7 | partial `x86_ddraw.cpp:1062` | `ddraw_surface7_GetColorKey` (`dlls/ddraw/surface.c:3435`) | SRCBLT/DESTBLT only; overlay: DDERR_NOCOLORKEY |
| `GetDC` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1077` | `ddraw_surface7_GetDC` (`dlls/ddraw/surface.c:2509`) → `ddraw_surface_update_frontbuffer`, `wined3d_texture_get_dc` | DDERR_UNSUPPORTED: GDI on surfaces pending (see docs/ddraw-referentes.md) |
| `GetFlipStatus` | 1,2,3,4,7 | real `x86_ddraw.cpp:1081` | `ddraw_surface7_GetFlipStatus` (`dlls/ddraw/surface.c:3539`) | flips finish instantly |
| `GetOverlayPosition` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1082` | `ddraw_surface7_GetOverlayPosition` (`dlls/ddraw/surface.c:3604`) → `wined3d_texture_get_overlay_position` | there are no overlays |
| `GetPalette` | 1,2,3,4,7 | real `x86_ddraw.cpp:1083` | `ddraw_surface7_GetPalette` (`dlls/ddraw/surface.c:5170`) → `ddraw_surface_is_lost` |  |
| `GetPixelFormat` | 1,2,3,4,7 | real `x86_ddraw.cpp:1091` | `ddraw_surface7_GetPixelFormat` (`dlls/ddraw/surface.c:3669`) |  |
| `GetSurfaceDesc` | 1,2,3,4,7 | real `x86_ddraw.cpp:1097` | `ddraw_surface7_GetSurfaceDesc` (`dlls/ddraw/surface.c:3736`) |  |
| `Initialize` | 1,2,3,4,7 | real `x86_ddraw.cpp:1102` | `ddraw_surface7_Initialize` (`dlls/ddraw/surface.c:3826`) (trivial) | DDERR_ALREADYINITIALIZED |
| `IsLost` | 1,2,3,4,7 | real `x86_ddraw.cpp:1103` | `ddraw_surface7_IsLost` (`dlls/ddraw/surface.c:3914`) → `ddraw_surface_is_lost` | never lost |
| `Lock` | 1,2,3,4,7 | partial `x86_ddraw.cpp:1104` | `ddraw_surface7_Lock` (`dlls/ddraw/surface.c:1196`) → `ddraw_surface_is_lost` | ignores DDLOCK_*; no DDERR_SURFACELOST and no waiting; stable pointer in guest memory |
| `ReleaseDC` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1118` | `ddraw_surface7_ReleaseDC` (`dlls/ddraw/surface.c:2609`) → `wined3d_texture_release_dc`, `ddraw_surface_get_default_texture` | DDERR_UNSUPPORTED (along with GetDC) |
| `Restore` | 1,2,3,4,7 | real `x86_ddraw.cpp:1119` | `ddraw_surface7_Restore` (`dlls/ddraw/surface.c:3969`) → `wined3d_swapchain_get_display_mode`, `wined3d_texture_get_sub_resource_desc` |  |
| `SetClipper` | 1,2,3,4,7 | real `x86_ddraw.cpp:1120` | `ddraw_surface7_SetClipper` (`dlls/ddraw/surface.c:4755`) → `ddraw_clipper_is_valid`, `wined3d_swapchain_set_window` |  |
| `SetColorKey` | 1,2,3,4,7 | partial `x86_ddraw.cpp:1131` | `ddraw_surface7_SetColorKey` (`dlls/ddraw/surface.c:5320`) → `ddraw_surface_set_color_key` | SRCBLT/DESTBLT only; overlay: error |
| `SetOverlayPosition` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1143` | `ddraw_surface7_SetOverlayPosition` (`dlls/ddraw/surface.c:4082`) → `wined3d_texture_set_overlay_position` | there are no overlays |
| `SetPalette` | 1,2,3,4,7 | real `x86_ddraw.cpp:1144` | `ddraw_surface7_SetPalette` (`dlls/ddraw/surface.c:5368`) → `ddraw_surface_is_lost`, `ddraw_surface_set_palette` |  |
| `Unlock` | 1,2,3,4,7 | real `x86_ddraw.cpp:1156` | `ddraw_surface7_Unlock` (`dlls/ddraw/surface.c:1314`) → `ddraw_surface1_Unlock` | presents if it is the primary |
| `UpdateOverlay` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1165` | `ddraw_surface7_UpdateOverlay` (`dlls/ddraw/surface.c:4148`) → `wined3d_texture_update_overlay` | there are no overlays |
| `UpdateOverlayDisplay` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1166` | `ddraw_surface7_UpdateOverlayDisplay` (`dlls/ddraw/surface.c:4239`) (trivial) | there are no overlays |
| `UpdateOverlayZOrder` | 1,2,3,4,7 | stub (error HRESULT) `x86_ddraw.cpp:1167` | `ddraw_surface7_UpdateOverlayZOrder` (`dlls/ddraw/surface.c:4295`) | there are no overlays |
| `GetDDInterface` | 2,3,4,7 | real `x86_ddraw.cpp:1169` | `ddraw_surface7_GetDDInterface` (`dlls/ddraw/surface.c:4376`) |  |
| `PageLock` | 2,3,4,7 | stub (OK, no effect) `x86_ddraw.cpp:1177` | `ddraw_surface7_PageLock` (`dlls/ddraw/surface.c:2982`) (trivial) | DD_OK |
| `PageUnlock` | 2,3,4,7 | stub (OK, no effect) `x86_ddraw.cpp:1178` | `ddraw_surface7_PageUnlock` (`dlls/ddraw/surface.c:3029`) (trivial) | DD_OK |
| `SetSurfaceDesc` | 3,4,7 | partial `x86_ddraw.cpp:1181` | `ddraw_surface7_SetSurfaceDesc` (`dlls/ddraw/surface.c:4878`) → `wined3d_texture_update_desc`, `wined3d_texture_get_parent` | accepts lpSurface (game memory); other fields: to be confirmed |
| `SetPrivateData` | 4,7 | real `x86_ddraw.cpp:1203` | `ddraw_surface7_SetPrivateData` (`dlls/ddraw/surface.c:2829`) |  |
| `GetPrivateData` | 4,7 | real `x86_ddraw.cpp:1212` | `ddraw_surface7_GetPrivateData` (`dlls/ddraw/surface.c:2876`) → `wined3d_private_store_get_private_data` |  |
| `FreePrivateData` | 4,7 | real `x86_ddraw.cpp:1225` | `ddraw_surface7_FreePrivateData` (`dlls/ddraw/surface.c:2940`) → `wined3d_private_store_get_private_data`, `wined3d_private_store_free_private_data` |  |
| `GetUniquenessValue` | 4,7 | real `x86_ddraw.cpp:1231` | `ddraw_surface7_GetUniquenessValue` (`dlls/ddraw/surface.c:4452`) (trivial) |  |
| `ChangeUniquenessValue` | 4,7 | real `x86_ddraw.cpp:1237` | `ddraw_surface7_ChangeUniquenessValue` (`dlls/ddraw/surface.c:4436`) (trivial) |  |
| `SetPriority` | 7 | stub (OK, no effect) `x86_ddraw.cpp:1261` | `ddraw_surface7_SetPriority` (`dlls/ddraw/surface.c:2751`) → `wined3d_texture_get_resource`, `wined3d_resource_set_priority` | stores the value; no resource manager |
| `GetPriority` | 7 | stub (OK, no effect) `x86_ddraw.cpp:1262` | `ddraw_surface7_GetPriority` (`dlls/ddraw/surface.c:2782`) → `wined3d_texture_get_resource`, `wined3d_resource_get_priority` | returns the stored value |
| `SetLOD` | 7 | stub (OK, no effect) `x86_ddraw.cpp:1263` | `ddraw_surface7_SetLOD` (`dlls/ddraw/surface.c:4483`) → `wined3d_texture_set_lod`, `wined3d_stateblock_texture_changed` | stores the value; no texture uses it |
| `GetLOD` | 7 | stub (OK, no effect) `x86_ddraw.cpp:1264` | `ddraw_surface7_GetLOD` (`dlls/ddraw/surface.c:4525`) → `wined3d_texture_get_lod` | returns the stored value |

### 3.3 IDirectDrawPalette

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Palette | real `x86_ddraw.cpp:1272` | `ddraw_palette_QueryInterface` (`dlls/ddraw/palette.c:37`) |  |
| `AddRef` | Palette | real `x86_ddraw.cpp:1281` | `ddraw_palette_AddRef` (`dlls/ddraw/palette.c:64`) |  |
| `Release` | Palette | real `x86_ddraw.cpp:1282` | `ddraw_palette_Release` (`dlls/ddraw/palette.c:83`) → `wined3d_palette_decref` |  |
| `GetCaps` | Palette | real `x86_ddraw.cpp:1283` | `ddraw_palette_GetCaps` (`dlls/ddraw/palette.c:130`) |  |
| `GetEntries` | Palette | real `x86_ddraw.cpp:1289` | `ddraw_palette_GetEntries` (`dlls/ddraw/palette.c:199`) → `wined3d_palette_get_entries` |  |
| `Initialize` | Palette | real `x86_ddraw.cpp:1299` | `ddraw_palette_Initialize` (`dlls/ddraw/palette.c:121`) (trivial) | DDERR_ALREADYINITIALIZED |
| `SetEntries` | Palette | real `x86_ddraw.cpp:1300` | `ddraw_palette_SetEntries` (`dlls/ddraw/palette.c:160`) → `wined3d_palette_set_entries`, `ddraw_surface_update_frontbuffer` | updates the presenter's live palette without re-uploading pixels |

### 3.4 IDirectDrawClipper

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Clipper | real `x86_ddraw.cpp:1313` | `ddraw_clipper_QueryInterface` (`dlls/ddraw/clipper.c:54`) → `ddraw_clipper_is_valid` |  |
| `AddRef` | Clipper | real `x86_ddraw.cpp:1322` | `ddraw_clipper_AddRef` (`dlls/ddraw/clipper.c:77`) → `ddraw_clipper_is_valid` |  |
| `Release` | Clipper | real `x86_ddraw.cpp:1323` | `ddraw_clipper_Release` (`dlls/ddraw/clipper.c:93`) → `ddraw_clipper_is_valid` |  |
| `GetClipList` | Clipper | partial `x86_ddraw.cpp:1324` | `ddraw_clipper_GetClipList` (`dlls/ddraw/clipper.c:198`) → `ddraw_clipper_is_valid` | an HWND-only clipper does not return the window's visible region (PENDING `:1327`) |
| `GetHWnd` | Clipper | real `x86_ddraw.cpp:1358` | `ddraw_clipper_GetHWnd` (`dlls/ddraw/clipper.c:314`) → `ddraw_clipper_is_valid` |  |
| `Initialize` | Clipper | real `x86_ddraw.cpp:1364` | `ddraw_clipper_Initialize` (`dlls/ddraw/clipper.c:330`) → `ddraw_clipper_is_valid` | DDERR_ALREADYINITIALIZED |
| `IsClipListChanged` | Clipper | stub (OK, no effect) `x86_ddraw.cpp:1365` | `ddraw_clipper_IsClipListChanged` (`dlls/ddraw/clipper.c:353`) → `ddraw_clipper_is_valid` **stub in Wine** | to be confirmed: always "no changes" |
| `SetClipList` | Clipper | real `x86_ddraw.cpp:1370` | `ddraw_clipper_SetClipList` (`dlls/ddraw/clipper.c:281`) → `ddraw_clipper_is_valid` |  |
| `SetHWnd` | Clipper | partial `x86_ddraw.cpp:1384` | `ddraw_clipper_SetHWnd` (`dlls/ddraw/clipper.c:121`) → `ddraw_clipper_is_valid` | stores the HWND; does not derive the clip list from the window |

### 3.5 IDirectDrawGammaControl

Does not exist on our side (the surface QI does not recognize it). Games use it for gamma fades; to be confirmed whether Sims 1 or Tarzan ask for it. `IDirectDrawColorControl` does not exist either (Wine does not implement it either).

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | GammaControl | does not exist | `ddraw_gamma_control_QueryInterface` (`dlls/ddraw/surface.c:382`) → `ddraw_surface7_QueryInterface` |  |
| `AddRef` | GammaControl | does not exist | `ddraw_gamma_control_AddRef` (`dlls/ddraw/surface.c:511`) → `ddraw_surface_add_iface` |  |
| `Release` | GammaControl | does not exist | `ddraw_gamma_control_Release` (`dlls/ddraw/surface.c:795`) → `ddraw_surface_release_iface` |  |
| `GetGammaRamp` | GammaControl | does not exist | `ddraw_gamma_control_GetGammaRamp` (`dlls/ddraw/surface.c:5459`) → `wined3d_device_get_gamma_ramp` |  |
| `SetGammaRamp` | GammaControl | does not exist | `ddraw_gamma_control_SetGammaRamp` (`dlls/ddraw/surface.c:5501`) → `wined3d_device_set_gamma_ramp` |  |

## 4. Direct3D 5–7 (immediate mode on top of DirectDraw)

Nothing of immediate-mode Direct3D exists: `IDirectDraw::QueryInterface` returns `E_NOINTERFACE` for `IDirect3D/2/3/7` (`src/x86_recomp/x86_ddraw.cpp:799`) and the surface one does the same for `IDirect3DTexture/2` and `IDirect3DDevice` (`:947`). Each table lists the methods that would have to be covered. Game version: D3D5 = IDirect3D2/Device2, D3D6 = IDirect3D3/Device3, D3D7 = IDirect3D7/Device7; `IDirect3D`/`Device` (1) are DX3.

### 4.1 IDirect3D / 2 / 3 / 7

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,7 | does not exist | `d3d7_QueryInterface` (`dlls/ddraw/ddraw.c:235`) → `ddraw7_QueryInterface` |  |
| `AddRef` | 1,2,3,7 | does not exist | `d3d7_AddRef` (`dlls/ddraw/ddraw.c:337`) → `ddraw7_AddRef` |  |
| `Release` | 1,2,3,7 | does not exist | `d3d7_Release` (`dlls/ddraw/ddraw.c:507`) → `ddraw7_Release` |  |
| `Initialize` | 1 | does not exist | `d3d1_Initialize` (`dlls/ddraw/ddraw.c:2115`) (trivial) |  |
| `EnumDevices` | 1,2,3,7 | does not exist | `d3d7_EnumDevices` (`dlls/ddraw/ddraw.c:3806`) → `ddraw_get_d3dcaps` |  |
| `CreateLight` | 1,2,3 | does not exist | `d3d3_CreateLight` (`dlls/ddraw/ddraw.c:4025`) → `d3d_light_init` |  |
| `CreateMaterial` | 1,2,3 | does not exist | `d3d3_CreateMaterial` (`dlls/ddraw/ddraw.c:4088`) → `d3d_material_create` |  |
| `CreateViewport` | 1,2,3 | does not exist | `d3d3_CreateViewport` (`dlls/ddraw/ddraw.c:4173`) → `d3d_viewport_init` |  |
| `FindDevice` | 1,2,3 | does not exist | `d3d3_FindDevice` (`dlls/ddraw/ddraw.c:4328`) → `ddraw_find_device` |  |
| `CreateDevice` | 2,3,7 | does not exist | `d3d7_CreateDevice` (`dlls/ddraw/ddraw.c:4397`) → `d3d_device_create` |  |
| `CreateVertexBuffer` | 3,7 | does not exist | `d3d7_CreateVertexBuffer` (`dlls/ddraw/ddraw.c:4496`) → `d3d_vertex_buffer_create` |  |
| `EnumZBufferFormats` | 3,7 | does not exist | `d3d7_EnumZBufferFormats` (`dlls/ddraw/ddraw.c:4564`) → `wined3d_output_get_display_mode`, `wined3d_check_device_format` |  |
| `EvictManagedTextures` | 3,7 | does not exist | `d3d7_EvictManagedTextures` (`dlls/ddraw/ddraw.c:4701`) → `wined3d_device_evict_managed_resources` |  |

### 4.2 IDirect3DDevice / 2 / 3 / 7

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,7 | does not exist | `d3d_device7_QueryInterface` (`dlls/ddraw/device.c:178`) |  |
| `AddRef` | 1,2,3,7 | does not exist | `d3d_device7_AddRef` (`dlls/ddraw/device.c:224`) |  |
| `Release` | 1,2,3,7 | does not exist | `d3d_device7_Release` (`dlls/ddraw/device.c:356`) |  |
| `Initialize` | 1 | does not exist | `d3d_device1_Initialize` (`dlls/ddraw/device.c:410`) (trivial) |  |
| `GetCaps` | 1,2,3,7 | does not exist | `d3d_device7_GetCaps_FPUSetup` (`dlls/ddraw/device.c:437`) → `d3d_device7_GetCaps` |  |
| `SwapTextureHandles` | 1,2 | does not exist | `d3d_device2_SwapTextureHandles` (`dlls/ddraw/device.c:564`) |  |
| `CreateExecuteBuffer` | 1 | does not exist | `d3d_device1_CreateExecuteBuffer` (`dlls/ddraw/device.c:684`) → `d3d_execute_buffer_init` |  |
| `GetStats` | 1,2,3 | does not exist | `d3d_device3_GetStats` (`dlls/ddraw/device.c:629`) **stub in Wine** |  |
| `Execute` | 1 | does not exist | `d3d_device1_Execute` (`dlls/ddraw/device.c:734`) → `d3d_execute_buffer_execute` |  |
| `AddViewport` | 1,2,3 | does not exist | `d3d_device3_AddViewport` (`dlls/ddraw/device.c:776`) |  |
| `DeleteViewport` | 1,2,3 | does not exist | `d3d_device3_DeleteViewport` (`dlls/ddraw/device.c:834`) |  |
| `NextViewport` | 1,2,3 | does not exist | `d3d_device3_NextViewport` (`dlls/ddraw/device.c:915`) |  |
| `Pick` | 1 | does not exist | `d3d_device1_Pick` (`dlls/ddraw/device.c:1023`) **stub in Wine** |  |
| `GetPickRecords` | 1 | does not exist | `d3d_device1_GetPickRecords` (`dlls/ddraw/device.c:1048`) **stub in Wine** |  |
| `EnumTextureFormats` | 1,2,3,7 | does not exist | `d3d_device7_EnumTextureFormats_FPUSetup` (`dlls/ddraw/device.c:1178`) → `d3d_device7_EnumTextureFormats` |  |
| `CreateMatrix` | 1 | does not exist | `d3d_device1_CreateMatrix` (`dlls/ddraw/device.c:1313`) → `ddraw_allocate_handle` |  |
| `SetMatrix` | 1 | does not exist | `d3d_device1_SetMatrix` (`dlls/ddraw/device.c:1367`) → `ddraw_get_object`, `wined3d_stateblock_set_transform` |  |
| `GetMatrix` | 1 | does not exist | `d3d_device1_GetMatrix` (`dlls/ddraw/device.c:1426`) → `ddraw_get_object` |  |
| `DeleteMatrix` | 1 | does not exist | `d3d_device1_DeleteMatrix` (`dlls/ddraw/device.c:1467`) → `ddraw_free_handle` |  |
| `BeginScene` | 1,2,3,7 | does not exist | `d3d_device7_BeginScene_FPUSetup` (`dlls/ddraw/device.c:1519`) → `d3d_device7_BeginScene` |  |
| `EndScene` | 1,2,3,7 | does not exist | `d3d_device7_EndScene_FPUSetup` (`dlls/ddraw/device.c:1592`) → `d3d_device7_EndScene` |  |
| `GetDirect3D` | 1,2,3,7 | does not exist | `d3d_device7_GetDirect3D` (`dlls/ddraw/device.c:1650`) |  |
| `SetCurrentViewport` | 2,3 | does not exist | `d3d_device3_SetCurrentViewport` (`dlls/ddraw/device.c:1730`) |  |
| `GetCurrentViewport` | 2,3 | does not exist | `d3d_device3_GetCurrentViewport` (`dlls/ddraw/device.c:1798`) |  |
| `SetRenderTarget` | 2,3,7 | does not exist | `d3d_device7_SetRenderTarget_FPUSetup` (`dlls/ddraw/device.c:1915`) → `d3d_device7_SetRenderTarget` |  |
| `GetRenderTarget` | 2,3,7 | does not exist | `d3d_device7_GetRenderTarget` (`dlls/ddraw/device.c:2058`) |  |
| `Begin` | 2,3 | does not exist | `d3d_device3_Begin` (`dlls/ddraw/device.c:2135`) |  |
| `BeginIndexed` | 2,3 | does not exist | `d3d_device3_BeginIndexed` (`dlls/ddraw/device.c:2195`) **stub in Wine** |  |
| `Vertex` | 2,3 | does not exist | `d3d_device3_Vertex` (`dlls/ddraw/device.c:2247`) |  |
| `Index` | 2,3 | does not exist | `d3d_device3_Index` (`dlls/ddraw/device.c:2299`) **stub in Wine** |  |
| `End` | 2,3 | does not exist | `d3d_device3_End` (`dlls/ddraw/device.c:3745`) → `d3d_device3_DrawPrimitive` |  |
| `GetRenderState` | 2,3,7 | does not exist | `d3d_device7_GetRenderState_FPUSetup` (`dlls/ddraw/device.c:2454`) → `d3d_device7_GetRenderState` |  |
| `SetRenderState` | 2,3,7 | does not exist | `d3d_device7_SetRenderState_FPUSetup` (`dlls/ddraw/device.c:2678`) → `d3d_device7_SetRenderState` |  |
| `GetLightState` | 2,3 | does not exist | `d3d_device3_GetLightState` (`dlls/ddraw/device.c:3034`) |  |
| `SetLightState` | 2,3 | does not exist | `d3d_device3_SetLightState` (`dlls/ddraw/device.c:2918`) → `ddraw_get_object` |  |
| `SetTransform` | 2,3,7 | does not exist | `d3d_device7_SetTransform_FPUSetup` (`dlls/ddraw/device.c:3147`) → `d3d_device7_SetTransform` |  |
| `GetTransform` | 2,3,7 | does not exist | `d3d_device7_GetTransform_FPUSetup` (`dlls/ddraw/device.c:3236`) → `d3d_device7_GetTransform` |  |
| `MultiplyTransform` | 2,3,7 | does not exist | `d3d_device7_MultiplyTransform_FPUSetup` (`dlls/ddraw/device.c:3319`) → `d3d_device7_MultiplyTransform` |  |
| `DrawPrimitive` | 2,3,7 | does not exist | `d3d_device7_DrawPrimitive_FPUSetup` (`dlls/ddraw/device.c:3510`) → `d3d_device7_DrawPrimitive` |  |
| `DrawIndexedPrimitive` | 2,3,7 | does not exist | `d3d_device7_DrawIndexedPrimitive_FPUSetup` (`dlls/ddraw/device.c:3663`) → `d3d_device7_DrawIndexedPrimitive` |  |
| `SetClipStatus` | 2,3,7 | does not exist | `d3d_device7_SetClipStatus` (`dlls/ddraw/device.c:3780`) **stub in Wine** |  |
| `GetClipStatus` | 2,3,7 | does not exist | `d3d_device7_GetClipStatus` (`dlls/ddraw/device.c:3817`) |  |
| `DrawPrimitiveStrided` | 3,7 | does not exist | `d3d_device7_DrawPrimitiveStrided_FPUSetup` (`dlls/ddraw/device.c:3973`) → `d3d_device7_DrawPrimitiveStrided` |  |
| `DrawIndexedPrimitiveStrided` | 3,7 | does not exist | `d3d_device7_DrawIndexedPrimitiveStrided_FPUSetup` (`dlls/ddraw/device.c:4079`) → `d3d_device7_DrawIndexedPrimitiveStrided` |  |
| `DrawPrimitiveVB` | 3,7 | does not exist | `d3d_device7_DrawPrimitiveVB_FPUSetup` (`dlls/ddraw/device.c:4204`) → `d3d_device7_DrawPrimitiveVB` |  |
| `DrawIndexedPrimitiveVB` | 3,7 | does not exist | `d3d_device7_DrawIndexedPrimitiveVB_FPUSetup` (`dlls/ddraw/device.c:4341`) → `d3d_device7_DrawIndexedPrimitiveVB` |  |
| `ComputeSphereVisibility` | 3,7 | does not exist | `d3d_device7_ComputeSphereVisibility` (`dlls/ddraw/device.c:4503`) |  |
| `GetTexture` | 3,7 | does not exist | `d3d_device7_GetTexture_FPUSetup` (`dlls/ddraw/device.c:4621`) → `d3d_device7_GetTexture` |  |
| `SetTexture` | 3,7 | does not exist | `d3d_device7_SetTexture_FPUSetup` (`dlls/ddraw/device.c:4703`) → `d3d_device7_SetTexture` |  |
| `GetTextureStageState` | 3,7 | does not exist | `d3d_device7_GetTextureStageState_FPUSetup` (`dlls/ddraw/device.c:4911`) → `d3d_device7_GetTextureStageState` |  |
| `SetTextureStageState` | 3,7 | does not exist | `d3d_device7_SetTextureStageState_FPUSetup` (`dlls/ddraw/device.c:5050`) → `d3d_device7_SetTextureStageState` |  |
| `ValidateDevice` | 3,7 | does not exist | `d3d_device7_ValidateDevice_FPUSetup` (`dlls/ddraw/device.c:5127`) → `d3d_device7_ValidateDevice` |  |
| `Clear` | 7 | does not exist | `d3d_device7_Clear_FPUSetup` (`dlls/ddraw/device.c:5203`) → `d3d_device7_Clear` |  |
| `SetViewport` | 7 | does not exist | `d3d_device7_SetViewport_FPUSetup` (`dlls/ddraw/device.c:5266`) → `d3d_device7_SetViewport` |  |
| `GetViewport` | 7 | does not exist | `d3d_device7_GetViewport_FPUSetup` (`dlls/ddraw/device.c:5307`) → `d3d_device7_GetViewport` |  |
| `SetMaterial` | 7 | does not exist | `d3d_device7_SetMaterial_FPUSetup` (`dlls/ddraw/device.c:5356`) → `d3d_device7_SetMaterial` |  |
| `GetMaterial` | 7 | does not exist | `d3d_device7_GetMaterial_FPUSetup` (`dlls/ddraw/device.c:5402`) → `d3d_device7_GetMaterial` |  |
| `SetLight` | 7 | does not exist | `d3d_device7_SetLight_FPUSetup` (`dlls/ddraw/device.c:5449`) → `d3d_device7_SetLight` |  |
| `GetLight` | 7 | does not exist | `d3d_device7_GetLight_FPUSetup` (`dlls/ddraw/device.c:5495`) → `d3d_device7_GetLight` |  |
| `BeginStateBlock` | 7 | does not exist | `d3d_device7_BeginStateBlock_FPUSetup` (`dlls/ddraw/device.c:5545`) → `d3d_device7_BeginStateBlock` |  |
| `EndStateBlock` | 7 | does not exist | `d3d_device7_EndStateBlock_FPUSetup` (`dlls/ddraw/device.c:5617`) → `d3d_device7_EndStateBlock` |  |
| `PreLoad` | 7 | does not exist | `d3d_device7_PreLoad_FPUSetup` (`dlls/ddraw/device.c:5667`) → `d3d_device7_PreLoad` |  |
| `ApplyStateBlock` | 7 | does not exist | `d3d_device7_ApplyStateBlock_FPUSetup` (`dlls/ddraw/device.c:5725`) → `d3d_device7_ApplyStateBlock` |  |
| `CaptureStateBlock` | 7 | does not exist | `d3d_device7_CaptureStateBlock_FPUSetup` (`dlls/ddraw/device.c:5785`) → `d3d_device7_CaptureStateBlock` |  |
| `DeleteStateBlock` | 7 | does not exist | `d3d_device7_DeleteStateBlock_FPUSetup` (`dlls/ddraw/device.c:5845`) → `d3d_device7_DeleteStateBlock` |  |
| `CreateStateBlock` | 7 | does not exist | `d3d_device7_CreateStateBlock_FPUSetup` (`dlls/ddraw/device.c:5931`) → `d3d_device7_CreateStateBlock` |  |
| `Load` | 7 | does not exist | `d3d_device7_Load_FPUSetup` (`dlls/ddraw/device.c:6279`) → `d3d_device7_Load` |  |
| `LightEnable` | 7 | does not exist | `d3d_device7_LightEnable_FPUSetup` (`dlls/ddraw/device.c:6327`) → `d3d_device7_LightEnable` |  |
| `GetLightEnable` | 7 | does not exist | `d3d_device7_GetLightEnable_FPUSetup` (`dlls/ddraw/device.c:6378`) → `d3d_device7_GetLightEnable` |  |
| `SetClipPlane` | 7 | does not exist | `d3d_device7_SetClipPlane_FPUSetup` (`dlls/ddraw/device.c:6440`) → `d3d_device7_SetClipPlane` |  |
| `GetClipPlane` | 7 | does not exist | `d3d_device7_GetClipPlane_FPUSetup` (`dlls/ddraw/device.c:6494`) → `d3d_device7_GetClipPlane` |  |
| `GetInfo` | 7 | does not exist | `d3d_device7_GetInfo` (`dlls/ddraw/device.c:6527`) |  |

### 4.3 IDirect3DVertexBuffer7 (and the D3D6 vertex buffer)

D3D6 has `IDirect3DVertexBuffer` (1) with almost the same methods; Wine uses a single object. The mapping of version 1 in Wine is to be confirmed.

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_QueryInterface` (`dlls/ddraw/vertexbuffer.c:33`) |  |
| `AddRef` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_AddRef` (`dlls/ddraw/vertexbuffer.c:64`) |  |
| `Release` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_Release` (`dlls/ddraw/vertexbuffer.c:74`) → `wined3d_stateblock_set_stream_source`, `wined3d_vertex_declaration_decref` |  |
| `Lock` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_Lock` (`dlls/ddraw/vertexbuffer.c:153`) → `d3d_vertex_buffer_create_wined3d_buffer`, `wined3d_buffer_decref` |  |
| `Unlock` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_Unlock` (`dlls/ddraw/vertexbuffer.c:221`) → `wined3d_resource_unmap`, `wined3d_buffer_get_resource` |  |
| `ProcessVertices` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_ProcessVertices` (`dlls/ddraw/vertexbuffer.c:252`) → `wined3d_stateblock_set_render_state`, `wined3d_stateblock_set_stream_source` |  |
| `GetVertexBufferDesc` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_GetVertexBufferDesc` (`dlls/ddraw/vertexbuffer.c:334`) → `wined3d_buffer_get_resource`, `wined3d_resource_get_desc` |  |
| `Optimize` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_Optimize` (`dlls/ddraw/vertexbuffer.c:370`) |  |
| `ProcessVerticesStrided` | VertexBuffer7 | does not exist | `d3d_vertex_buffer7_ProcessVerticesStrided` (`dlls/ddraw/vertexbuffer.c:416`) **stub in Wine** |  |

### 4.4 IDirect3DTexture / 2

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Texture,Texture2 | does not exist | `d3d_texture2_QueryInterface` (`dlls/ddraw/surface.c:392`) → `ddraw_surface7_QueryInterface` |  |
| `AddRef` | Texture,Texture2 | does not exist | `d3d_texture2_AddRef` (`dlls/ddraw/surface.c:526`) |  |
| `Release` | Texture,Texture2 | does not exist | `d3d_texture2_Release` (`dlls/ddraw/surface.c:810`) |  |
| `Initialize` | Texture | does not exist | `d3d_texture1_Initialize` (`dlls/ddraw/surface.c:3896`) (trivial) |  |
| `GetHandle` | Texture,Texture2 | does not exist | `d3d_texture2_GetHandle` (`dlls/ddraw/surface.c:5589`) → `ddraw_allocate_handle` |  |
| `PaletteChanged` | Texture,Texture2 | does not exist | `d3d_texture2_PaletteChanged` (`dlls/ddraw/surface.c:5543`) **stub in Wine** |  |
| `Load` | Texture,Texture2 | does not exist | `d3d_texture2_Load` (`dlls/ddraw/surface.c:5671`) → `wined3d_texture_get_resource`, `ddraw_surface_get_default_texture` |  |
| `Unload` | Texture | does not exist | `d3d_texture1_Unload` (`dlls/ddraw/surface.c:5569`) (trivial) |  |

### 4.5 IDirect3DViewport (1/2/3)

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Viewport3 | does not exist | `d3d_viewport_QueryInterface` (`dlls/ddraw/viewport.c:235`) |  |
| `AddRef` | Viewport3 | does not exist | `d3d_viewport_AddRef` (`dlls/ddraw/viewport.c:264`) |  |
| `Release` | Viewport3 | does not exist | `d3d_viewport_Release` (`dlls/ddraw/viewport.c:283`) |  |
| `Initialize` | Viewport3 | does not exist | `d3d_viewport_Initialize` (`dlls/ddraw/viewport.c:312`) (trivial) |  |
| `GetViewport` | Viewport3 | does not exist | `d3d_viewport_GetViewport` (`dlls/ddraw/viewport.c:319`) |  |
| `SetViewport` | Viewport3 | does not exist | `d3d_viewport_SetViewport` (`dlls/ddraw/viewport.c:372`) → `ddraw_surface_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `TransformVertices` | Viewport3 | does not exist | `d3d_viewport_TransformVertices` (`dlls/ddraw/viewport.c:482`) |  |
| `LightElements` | Viewport3 | does not exist | `d3d_viewport_LightElements` (`dlls/ddraw/viewport.c:614`) (trivial) |  |
| `SetBackground` | Viewport3 | does not exist | `d3d_viewport_SetBackground` (`dlls/ddraw/viewport.c:622`) → `ddraw_get_object` |  |
| `GetBackground` | Viewport3 | does not exist | `d3d_viewport_GetBackground` (`dlls/ddraw/viewport.c:661`) |  |
| `SetBackgroundDepth` | Viewport3 | does not exist | `d3d_viewport_SetBackgroundDepth` (`dlls/ddraw/viewport.c:690`) **stub in Wine** |  |
| `GetBackgroundDepth` | Viewport3 | does not exist | `d3d_viewport_GetBackgroundDepth` (`dlls/ddraw/viewport.c:711`) **stub in Wine** |  |
| `Clear` | Viewport3 | does not exist | `d3d_viewport_Clear` (`dlls/ddraw/viewport.c:736`) |  |
| `AddLight` | Viewport3 | does not exist | `d3d_viewport_AddLight` (`dlls/ddraw/viewport.c:805`) |  |
| `DeleteLight` | Viewport3 | does not exist | `d3d_viewport_DeleteLight` (`dlls/ddraw/viewport.c:847`) |  |
| `NextLight` | Viewport3 | does not exist | `d3d_viewport_NextLight` (`dlls/ddraw/viewport.c:886`) |  |
| `GetViewport2` | Viewport3 | does not exist | `d3d_viewport_GetViewport2` (`dlls/ddraw/viewport.c:950`) |  |
| `SetViewport2` | Viewport3 | does not exist | `d3d_viewport_SetViewport2` (`dlls/ddraw/viewport.c:1002`) → `ddraw_surface_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `SetBackgroundDepth2` | Viewport3 | does not exist | `d3d_viewport_SetBackgroundDepth2` (`dlls/ddraw/viewport.c:1087`) **stub in Wine** |  |
| `GetBackgroundDepth2` | Viewport3 | does not exist | `d3d_viewport_GetBackgroundDepth2` (`dlls/ddraw/viewport.c:1108`) **stub in Wine** |  |
| `Clear2` | Viewport3 | does not exist | `d3d_viewport_Clear2` (`dlls/ddraw/viewport.c:1132`) |  |

### 4.6 IDirect3DMaterial / 2 / 3

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Material,Material2,Material3 | does not exist | `d3d_material3_QueryInterface` (`dlls/ddraw/material.c:63`) |  |
| `AddRef` | Material,Material2,Material3 | does not exist | `d3d_material3_AddRef` (`dlls/ddraw/material.c:114`) |  |
| `Release` | Material,Material2,Material3 | does not exist | `d3d_material3_Release` (`dlls/ddraw/material.c:134`) → `ddraw_free_handle` |  |
| `Initialize` | Material | does not exist | `d3d_material1_Initialize` (`dlls/ddraw/material.c:172`) (trivial) |  |
| `SetMaterial` | Material,Material2,Material3 | does not exist | `d3d_material3_SetMaterial` (`dlls/ddraw/material.c:225`) |  |
| `GetMaterial` | Material,Material2,Material3 | does not exist | `d3d_material3_GetMaterial` (`dlls/ddraw/material.c:255`) |  |
| `GetHandle` | Material,Material2,Material3 | does not exist | `d3d_material3_GetHandle` (`dlls/ddraw/material.c:291`) → `ddraw_allocate_handle` |  |
| `Reserve` | Material | does not exist | `d3d_material1_Reserve` (`dlls/ddraw/material.c:189`) (trivial) |  |
| `Unreserve` | Material | does not exist | `d3d_material1_Unreserve` (`dlls/ddraw/material.c:205`) (trivial) |  |

### 4.7 IDirect3DLight

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | Light | does not exist | `d3d_light_QueryInterface` (`dlls/ddraw/light.c:113`) **stub in Wine** |  |
| `AddRef` | Light | does not exist | `d3d_light_AddRef` (`dlls/ddraw/light.c:121`) |  |
| `Release` | Light | does not exist | `d3d_light_Release` (`dlls/ddraw/light.c:131`) |  |
| `Initialize` | Light | does not exist | `d3d_light_Initialize` (`dlls/ddraw/light.c:163`) (trivial) |  |
| `SetLight` | Light | does not exist | `d3d_light_SetLight` (`dlls/ddraw/light.c:170`) |  |
| `GetLight` | Light | does not exist | `d3d_light_GetLight` (`dlls/ddraw/light.c:225`) |  |

### 4.8 IDirect3DExecuteBuffer (D3D 1–3)

| Method | Versions | Our status | How Wine does it | Notes |
|---|---|---|---|---|
| `QueryInterface` | ExecuteBuffer | does not exist | `d3d_execute_buffer_QueryInterface` (`dlls/ddraw/executebuffer.c:544`) |  |
| `AddRef` | ExecuteBuffer | does not exist | `d3d_execute_buffer_AddRef` (`dlls/ddraw/executebuffer.c:571`) |  |
| `Release` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Release` (`dlls/ddraw/executebuffer.c:590`) → `wined3d_buffer_decref` |  |
| `Initialize` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Initialize` (`dlls/ddraw/executebuffer.c:624`) (trivial) |  |
| `Lock` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Lock` (`dlls/ddraw/executebuffer.c:645`) |  |
| `Unlock` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Unlock` (`dlls/ddraw/executebuffer.c:672`) (trivial) |  |
| `SetExecuteData` | ExecuteBuffer | does not exist | `d3d_execute_buffer_SetExecuteData` (`dlls/ddraw/executebuffer.c:693`) |  |
| `GetExecuteData` | ExecuteBuffer | does not exist | `d3d_execute_buffer_GetExecuteData` (`dlls/ddraw/executebuffer.c:725`) |  |
| `Validate` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Validate` (`dlls/ddraw/executebuffer.c:756`) |  |
| `Optimize` | ExecuteBuffer | does not exist | `d3d_execute_buffer_Optimize` (`dlls/ddraw/executebuffer.c:780`) (trivial) |  |

## 5. Direct3D 8

It does not exist in `macky-core` today. The approved strategy (`docs/directx-arquitectura.md`) is a second set of vtables on top of the same `Bridge` in `x86_d3d9_bridge.cpp` (without D3DX), as Wine's `d3d8` does on top of `wined3d`. The "What would be needed" column says which D3D9 method covers it and the difference that has to be absorbed; the status on the D3D9 side is in [d3d9-brechas.md](d3d9-brechas.md) and is not repeated. The DWORD handle system for shaders and state blocks (`d3d8_allocate_handle`, `dlls/d3d8/device.c:471`) is the only large new component.

### 5.1 IDirect3D8

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `QueryInterface` | does not exist | `d3d8_QueryInterface` (`dlls/d3d8/directx.c:32`) | IIDs of IDirect3D8/Device8; same `x86_com` scaffolding. |
| `AddRef` | does not exist | `d3d8_AddRef` (`dlls/d3d8/directx.c:50`) |  |
| `Release` | does not exist | `d3d8_Release` (`dlls/d3d8/directx.c:60`) → `wined3d_decref` |  |
| `RegisterSoftwareDevice` | does not exist | `d3d8_RegisterSoftwareDevice` (`dlls/d3d8/directx.c:80`) → `wined3d_register_software_device` | DDERR/NOTAVAILABLE; same as D3D9 (`RegisterSoftwareDevice`). |
| `GetAdapterIdentifier` | does not exist | `d3d8_GetAdapterCount` (`dlls/d3d8/directx.c:94`) | D3D9 `GetAdapterIdentifier`; D3D8 has no `DeviceName` nor a separate `DeviceIdentifier`: shorter structure (sizes to be confirmed). |
| `GetAdapterModeCount` | does not exist | `d3d8_GetAdapterIdentifier` (`dlls/d3d8/directx.c:103`) → `wined3d_output_get_adapter`, `wined3d_adapter_get_identifier` | D3D9 requires it with a format; D3D8 does not: use X8R8G8B8 or the virtual mode list. |
| `EnumAdapterModes` | does not exist | `d3d8_GetAdapterModeCount` (`dlls/d3d8/directx.c:142`) → `wined3d_output_get_mode_count` | D3D9 with a format; in D3D8 without a format. |
| `GetAdapterDisplayMode` | does not exist | `d3d8_EnumAdapterModes` (`dlls/d3d8/directx.c:161`) → `wined3d_output_get_mode` |  |
| `CheckDeviceType` | does not exist | `d3d8_GetAdapterDisplayMode` (`dlls/d3d8/directx.c:191`) → `wined3d_output_get_display_mode` |  |
| `CheckDeviceFormat` | does not exist | `d3d8_CheckDeviceType` (`dlls/d3d8/directx.c:220`) → `wined3d_check_device_type` | same as D3D9 (`shims:1041`); D3D8 without `D3DUSAGE_QUERY_*`. |
| `CheckDeviceMultiSampleType` | does not exist | `d3d8_CheckDeviceFormat` (`dlls/d3d8/directx.c:246`) → `wined3d_output_get_adapter`, `wined3d_check_device_multisample_type` |  |
| `CheckDepthStencilMatch` | does not exist | `d3d8_CheckDeviceMultiSampleType` (`dlls/d3d8/directx.c:318`) → `wined3d_output_get_adapter`, `wined3d_check_device_multisample_type` |  |
| `GetDeviceCaps` | does not exist | `d3d8_CheckDepthStencilMatch` (`dlls/d3d8/directx.c:346`) → `wined3d_output_get_adapter`, `wined3d_check_depth_stencil_match` | D3D8 uses `D3DCAPS8` (shorter than `D3DCAPS9`): convert like Wine's `d3dcaps_from_wined3dcaps` (`dlls/d3d8/device.c:383`; replaces `D3DPRASTERCAPS_DEPTHBIAS` with `ZBIAS`) and remove the caps D3D8 does not know. |
| `GetAdapterMonitor` | does not exist | `d3d8_GetDeviceCaps` (`dlls/d3d8/directx.c:371`) → `wined3d_output_get_adapter`, `wined3d_get_device_caps` |  |
| `CreateDevice` | does not exist | `d3d8_GetAdapterMonitor` (`dlls/d3d8/directx.c:398`) → `wined3d_output_get_desc` | D3DPRESENT_PARAMETERS8 (no `MultiSampleQuality`; `FullScreen_PresentationInterval` instead of `PresentationInterval` in fullscreen): convert and call the bridge's `CreateDevice`; no new `D3DCREATE_*`. |

### 5.2 IDirect3DDevice8

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `TestCooperativeLevel` | does not exist | `d3d8_device_TestCooperativeLevel` (`dlls/d3d8/device.c:649`) |  |
| `GetAvailableTextureMem` | does not exist | `d3d8_device_GetAvailableTextureMem` (`dlls/d3d8/device.c:669`) → `wined3d_device_get_available_texture_mem` | the bridge's VRAM budget. |
| `ResourceManagerDiscardBytes` | does not exist | `d3d8_device_ResourceManagerDiscardBytes` (`dlls/d3d8/device.c:683`) → `wined3d_device_evict_managed_resources` | Wine does nothing; D3D9 does not have it. |
| `GetDirect3D` | does not exist | `d3d8_device_GetDirect3D` (`dlls/d3d8/device.c:699`) | the IDirect3D8 object it came from. |
| `GetDeviceCaps` | does not exist | `d3d8_device_GetDeviceCaps` (`dlls/d3d8/device.c:712`) → `wined3d_device_get_device_caps` | D3D8 uses `D3DCAPS8` (shorter than `D3DCAPS9`): convert like Wine's `d3dcaps_from_wined3dcaps` (`dlls/d3d8/device.c:383`; replaces `D3DPRASTERCAPS_DEPTHBIAS` with `ZBIAS`) and remove the caps D3D8 does not know. |
| `GetDisplayMode` | does not exist | `d3d8_device_GetDisplayMode` (`dlls/d3d8/device.c:732`) → `wined3d_device_get_display_mode` |  |
| `GetCreationParameters` | does not exist | `d3d8_device_GetCreationParameters` (`dlls/d3d8/device.c:755`) → `wined3d_device_get_creation_parameters` |  |
| `SetCursorProperties` | does not exist | `d3d8_device_SetCursorProperties` (`dlls/d3d8/device.c:771`) → `wined3d_device_set_cursor_properties` |  |
| `SetCursorPosition` | does not exist | `d3d8_device_SetCursorPosition` (`dlls/d3d8/device.c:817`) → `wined3d_device_set_cursor_position` |  |
| `ShowCursor` | does not exist | `d3d8_device_ShowCursor` (`dlls/d3d8/device.c:828`) → `wined3d_device_show_cursor` |  |
| `CreateAdditionalSwapChain` | does not exist | `d3d8_device_CreateAdditionalSwapChain` (`dlls/d3d8/device.c:842`) → `wined3d_device_get_swapchain_count`, `wined3d_device_get_swapchain` | D3D9 `CreateAdditionalSwapChain` with converted parameters. |
| `Reset` | does not exist | `d3d8_device_Reset` (`dlls/d3d8/device.c:941`) → `wined3d_streaming_buffer_cleanup`, `wined3d_swapchain_get_desc` | convert presentation parameters; D3D8 does not require releasing DEFAULT resources as strictly. |
| `Present` | does not exist | `d3d8_device_Present` (`dlls/d3d8/device.c:1028`) → `wined3d_swapchain_get_parent` | 1:1. |
| `GetBackBuffer` | does not exist | `d3d8_device_GetBackBuffer` (`dlls/d3d8/device.c:1047`) → `wined3d_swapchain_get_back_buffer`, `wined3d_texture_get_sub_resource_parent` | D3D9 with `iSwapChain = 0`. |
| `GetRasterStatus` | does not exist | `d3d8_device_GetRasterStatus` (`dlls/d3d8/device.c:1077`) → `wined3d_device_get_raster_status` |  |
| `SetGammaRamp` | does not exist | `d3d8_device_SetGammaRamp` (`dlls/d3d8/device.c:1091`) → `wined3d_device_set_gamma_ramp` |  |
| `GetGammaRamp` | does not exist | `d3d8_device_GetGammaRamp` (`dlls/d3d8/device.c:1103`) → `wined3d_device_get_gamma_ramp` |  |
| `CreateTexture` | does not exist | `d3d8_device_CreateTexture` (`dlls/d3d8/device.c:1115`) → `d3d8_texture_2d_init`, `wined3d_texture_get_level_count` | D3D9 `CreateTexture` without `pSharedHandle`. |
| `CreateVolumeTexture` | does not exist | `d3d8_device_CreateVolumeTexture` (`dlls/d3d8/device.c:1158`) → `d3d8_texture_3d_init` | same |
| `CreateCubeTexture` | does not exist | `d3d8_device_CreateCubeTexture` (`dlls/d3d8/device.c:1190`) → `d3d8_texture_cube_init`, `wined3d_texture_get_level_count` | same |
| `CreateVertexBuffer` | does not exist | `d3d8_device_CreateVertexBuffer` (`dlls/d3d8/device.c:1232`) | D3D9 `CreateVertexBuffer`; in D3D8 `D3DPOOL_MANAGED` with FVF; Wine uploads system-memory buffers right before the draw (`d3d8_device_upload_sysmem_vertex_buffers`). |
| `CreateIndexBuffer` | does not exist | `d3d8_device_CreateIndexBuffer` (`dlls/d3d8/device.c:1259`) | same for indices (`d3d8_device_upload_sysmem_index_buffer`). |
| `CreateRenderTarget` | does not exist | `d3d8_device_CreateRenderTarget` (`dlls/d3d8/device.c:1337`) → `d3d8_device_create_surface` | D3D9 `CreateRenderTarget` with `Lockable` and without multisample quality. |
| `CreateDepthStencilSurface` | does not exist | `d3d8_device_CreateDepthStencilSurface` (`dlls/d3d8/device.c:1359`) → `d3d8_device_create_surface` | D3D9 `CreateDepthStencilSurface` without `Discard`. |
| `CreateImageSurface` | does not exist | `d3d8_device_CreateImageSurface` (`dlls/d3d8/device.c:1379`) → `d3d8_device_create_surface` | D3D9 `CreateOffscreenPlainSurface` in `D3DPOOL_SYSTEMMEM`. |
| `CopyRects` | does not exist | `d3d8_device_CopyRects` (`dlls/d3d8/device.c:1395`) → `wined3d_texture_get_sub_resource_desc`, `wined3d_device_context_blt` | Wine does it with a whole-texture blit or rect by rect (`d3d8_device_CopyRects`); on the bridge: unfiltered `StretchRect` / `UpdateSurface` depending on the pools. Rejects depth and mismatched formats with INVALIDCALL. |
| `UpdateTexture` | does not exist | `d3d8_device_UpdateTexture` (`dlls/d3d8/device.c:1483`) → `wined3d_device_update_texture` | D3D9 `UpdateTexture`; in D3D8 MANAGED textures are uploaded before each draw (`d3d8_device_upload_managed_textures`). |
| `GetFrontBuffer` | does not exist | `d3d8_device_GetFrontBuffer` (`dlls/d3d8/device.c:1509`) → `wined3d_swapchain_get_front_buffer_data` | D3D9 `GetFrontBufferData` (A8R8G8B8 format). |
| `SetRenderTarget` | does not exist | `d3d8_device_SetRenderTarget` (`dlls/d3d8/device.c:1531`) → `d3d8_surface_get_device`, `wined3d_device_context_get_rendertarget_view` | D3D8 takes (rt, zbuffer) at once; D3D9 splits `SetRenderTarget(index)` and `SetDepthStencilSurface`. |
| `GetRenderTarget` | does not exist | `d3d8_device_GetRenderTarget` (`dlls/d3d8/device.c:1613`) → `wined3d_device_context_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` | D3D9 `GetRenderTarget(0)`. |
| `GetDepthStencilSurface` | does not exist | `d3d8_device_GetDepthStencilSurface` (`dlls/d3d8/device.c:1646`) → `wined3d_device_context_get_depth_stencil_view`, `wined3d_rendertarget_view_get_sub_resource_parent` | 1:1. |
| `BeginScene` | does not exist | `d3d8_device_BeginScene` (`dlls/d3d8/device.c:1677`) → `wined3d_device_begin_scene` |  |
| `EndScene` | does not exist | `d3d8_device_EndScene` (`dlls/d3d8/device.c:1691`) → `wined3d_device_end_scene` |  |
| `Clear` | does not exist | `d3d8_device_Clear` (`dlls/d3d8/device.c:1705`) → `wined3d_stateblock_apply_clear_state`, `wined3d_device_clear` | 1:1. |
| `SetTransform` | does not exist | `d3d8_device_SetTransform` (`dlls/d3d8/device.c:1735`) → `wined3d_stateblock_set_transform` |  |
| `GetTransform` | does not exist | `d3d8_device_GetTransform` (`dlls/d3d8/device.c:1751`) |  |
| `MultiplyTransform` | does not exist | `d3d8_device_MultiplyTransform` (`dlls/d3d8/device.c:1766`) → `wined3d_stateblock_multiply_transform` |  |
| `SetViewport` | does not exist | `d3d8_device_SetViewport` (`dlls/d3d8/device.c:1782`) → `wined3d_device_context_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `GetViewport` | does not exist | `d3d8_device_GetViewport` (`dlls/d3d8/device.c:1822`) |  |
| `SetMaterial` | does not exist | `d3d8_device_SetMaterial` (`dlls/d3d8/device.c:1843`) → `wined3d_stateblock_set_material` |  |
| `GetMaterial` | does not exist | `d3d8_device_GetMaterial` (`dlls/d3d8/device.c:1857`) |  |
| `SetLight` | does not exist | `d3d8_device_SetLight` (`dlls/d3d8/device.c:1871`) → `wined3d_stateblock_set_light` |  |
| `GetLight` | does not exist | `d3d8_device_GetLight` (`dlls/d3d8/device.c:1886`) → `wined3d_stateblock_get_light` |  |
| `LightEnable` | does not exist | `d3d8_device_LightEnable` (`dlls/d3d8/device.c:1902`) → `wined3d_stateblock_set_light_enable` |  |
| `GetLightEnable` | does not exist | `d3d8_device_GetLightEnable` (`dlls/d3d8/device.c:1916`) → `wined3d_stateblock_get_light` |  |
| `SetClipPlane` | does not exist | `d3d8_device_SetClipPlane` (`dlls/d3d8/device.c:1931`) → `wined3d_stateblock_set_clip_plane` |  |
| `GetClipPlane` | does not exist | `d3d8_device_GetClipPlane` (`dlls/d3d8/device.c:1945`) |  |
| `SetRenderState` | does not exist | `d3d8_device_SetRenderState` (`dlls/d3d8/device.c:1992`) → `wined3d_stateblock_set_render_state` | almost identical states; `D3DRS_ZBIAS` (D3D8) is translated to depth bias (`dlls/d3d8/device.c:456` and `:2020`); `D3DRS_POINTSIZE` with `D3D8_RESZ_CODE` (0x7fa05000) requests a depth resolve (`D3DFMT_RESZ` format, `device.c:2001`). |
| `GetRenderState` | does not exist | `d3d8_device_GetRenderState` (`dlls/d3d8/device.c:2008`) |  |
| `BeginStateBlock` | does not exist | `d3d8_device_BeginStateBlock` (`dlls/d3d8/device.c:2032`) → `wined3d_stateblock_create` | D3D9; the token stays in the handle table. |
| `EndStateBlock` | does not exist | `d3d8_device_EndStateBlock` (`dlls/d3d8/device.c:2055`) → `wined3d_stateblock_init_contained_states`, `d3d8_allocate_handle` | returns a DWORD handle, not a pointer. |
| `ApplyStateBlock` | does not exist | `d3d8_device_ApplyStateBlock` (`dlls/d3d8/device.c:2095`) → `d3d8_get_object`, `wined3d_stateblock_apply` | by handle. |
| `CaptureStateBlock` | does not exist | `d3d8_device_CaptureStateBlock` (`dlls/d3d8/device.c:2142`) → `d3d8_get_object`, `wined3d_stateblock_capture` | by handle. |
| `DeleteStateBlock` | does not exist | `d3d8_device_DeleteStateBlock` (`dlls/d3d8/device.c:2169`) → `d3d8_free_handle`, `wined3d_stateblock_decref` | by handle. |
| `CreateStateBlock` | does not exist | `d3d8_device_CreateStateBlock` (`dlls/d3d8/device.c:2195`) → `wined3d_stateblock_create`, `d3d8_allocate_handle` | D3D9 `CreateStateBlock`; DWORD handle (`D3D8_HANDLE_SB`). |
| `SetClipStatus` | does not exist | `d3d8_device_SetClipStatus` (`dlls/d3d8/device.c:2245`) → `wined3d_device_set_clip_status` |  |
| `GetClipStatus` | does not exist | `d3d8_device_GetClipStatus` (`dlls/d3d8/device.c:2260`) → `wined3d_device_get_clip_status` |  |
| `GetTexture` | does not exist | `d3d8_device_GetTexture` (`dlls/d3d8/device.c:2274`) → `wined3d_texture_get_parent` |  |
| `SetTexture` | does not exist | `d3d8_device_SetTexture` (`dlls/d3d8/device.c:2308`) → `wined3d_stateblock_set_texture`, `d3d8_texture_get_draw_texture` |  |
| `GetTextureStageState` | does not exist | `d3d8_device_GetTextureStageState` (`dlls/d3d8/device.c:2367`) | inverse of `SetTextureStageState` (same table). |
| `SetTextureStageState` | does not exist | `d3d8_device_SetTextureStageState` (`dlls/d3d8/device.c:2395`) → `wined3d_stateblock_set_sampler_state`, `wined3d_stateblock_set_texture_stage_state` | Wine uses the `tss_lookup` table: the address/filter states (`ADDRESSU/V`, `MAGFILTER`, ...) are sampler states in D3D9: route them to `SetSamplerState` (`:2395`). |
| `ValidateDevice` | does not exist | `d3d8_device_ValidateDevice` (`dlls/d3d8/device.c:2421`) → `wined3d_device_validate_device` | D3D9 `ValidateDevice`. |
| `GetInfo` | does not exist | `d3d8_device_GetInfo` (`dlls/d3d8/device.c:2444`) | Wine returns E_FAIL if `info_id < 4` and S_FALSE otherwise (`device.c:2444`). |
| `SetPaletteEntries` | does not exist | `d3d8_device_SetPaletteEntries` (`dlls/d3d8/device.c:2454`) (trivial) | Wine warns and returns D3D_OK without doing anything (`device.c:2454`): no palettized textures; the D3D9 bridge has no palettes either. |
| `GetPaletteEntries` | does not exist | `d3d8_device_GetPaletteEntries` (`dlls/d3d8/device.c:2465`) **stub in Wine** | same. |
| `SetCurrentTexturePalette` | does not exist | `d3d8_device_SetCurrentTexturePalette` (`dlls/d3d8/device.c:2473`) (trivial) | same. |
| `GetCurrentTexturePalette` | does not exist | `d3d8_device_GetCurrentTexturePalette` (`dlls/d3d8/device.c:2480`) **stub in Wine** | same. |
| `DrawPrimitive` | does not exist | `d3d8_device_DrawPrimitive` (`dlls/d3d8/device.c:2584`) → `d3d8_device_upload_managed_textures`, `d3d8_device_upload_sysmem_vertex_buffers` |  |
| `DrawIndexedPrimitive` | does not exist | `d3d8_device_DrawIndexedPrimitive` (`dlls/d3d8/device.c:2617`) → `d3d8_device_upload_managed_textures`, `d3d8_device_upload_sysmem_vertex_buffers` | D3D8 has no `BaseVertexIndex` in the draw: it comes from `SetIndices(ib, base)`; when drawing, pass that value as `BaseVertexIndex` to D3D9 (`d3d8_device_DrawIndexedPrimitive`). |
| `DrawPrimitiveUP` | does not exist | `d3d8_device_DrawPrimitiveUP` (`dlls/d3d8/device.c:2668`) → `wined3d_streaming_buffer_upload`, `wined3d_stateblock_set_stream_source` | 1:1 with D3D9. |
| `DrawIndexedPrimitiveUP` | does not exist | `d3d8_device_DrawIndexedPrimitiveUP` (`dlls/d3d8/device.c:2709`) → `wined3d_streaming_buffer_upload`, `wined3d_stateblock_set_stream_source` | 1:1 with D3D9. |
| `ProcessVertices` | does not exist | `d3d8_device_ProcessVertices` (`dlls/d3d8/device.c:2768`) → `wined3d_bit_scan`, `wined3d_buffer_get_parent` |  |
| `CreateVertexShader` | does not exist | `d3d8_device_CreateVertexShader` (`dlls/d3d8/device.c:2823`) → `d3d8_allocate_handle`, `d3d8_vertex_shader_init` | D3D8 receives a declaration in `D3DVSD_*` tokens + vs_1_x bytecode and returns a DWORD HANDLE: convert the tokens to `D3DVERTEXELEMENT9` (Wine `convert_to_wined3d_declaration`, `vertexdeclaration.c:250`) and register the shader in a handle table (`d3d8_allocate_handle`). |
| `SetVertexShader` | does not exist | `d3d8_device_SetVertexShader` (`dlls/d3d8/device.c:2936`) → `wined3d_stateblock_set_vertex_declaration`, `d3d8_device_get_fvf_declaration` | the DWORD is an FVF or a handle: `<= VS_HIGHESTFIXEDFXF` is an FVF (implicit declaration, no shader); otherwise `VS_HIGHESTFIXEDFXF + 1` is subtracted and it is looked up in the table (`device.c:2936`). |
| `GetVertexShader` | does not exist | `d3d8_device_GetVertexShader` (`dlls/d3d8/device.c:2975`) → `wined3d_vertex_declaration_get_parent` | return the stored handle/FVF. |
| `DeleteVertexShader` | does not exist | `d3d8_device_DeleteVertexShader` (`dlls/d3d8/device.c:3000`) → `d3d8_free_handle`, `d3d8_vertex_shader_destroy` | free the handle from the table. |
| `SetVertexShaderConstant` | does not exist | `d3d8_device_SetVertexShaderConstant` (`dlls/d3d8/device.c:3027`) → `wined3d_stateblock_set_vs_consts_f` | D3D9 `SetVertexShaderConstantF` (float4 per register). |
| `GetVertexShaderConstant` | does not exist | `d3d8_device_GetVertexShaderConstant` (`dlls/d3d8/device.c:3050`) → `wined3d_stateblock_get_vs_consts_f` | D3D9 `GetVertexShaderConstantF`. |
| `GetVertexShaderDeclaration` | does not exist | `d3d8_device_GetVertexShaderDeclaration` (`dlls/d3d8/device.c:3065`) → `d3d8_get_object` | store the original tokens. |
| `GetVertexShaderFunction` | does not exist | `d3d8_device_GetVertexShaderFunction` (`dlls/d3d8/device.c:3102`) → `d3d8_get_object`, `wined3d_shader_get_byte_code` | store the original bytecode. |
| `SetStreamSource` | does not exist | `d3d8_device_SetStreamSource` (`dlls/d3d8/device.c:3405`) → `wined3d_stateblock_set_stream_source` | D3D9 with offset 0. |
| `GetStreamSource` | does not exist | `d3d8_device_GetStreamSource` (`dlls/d3d8/device.c:3450`) → `wined3d_buffer_get_parent` |  |
| `SetIndices` | does not exist | `d3d8_device_SetIndices` (`dlls/d3d8/device.c:3133`) → `wined3d_stateblock_set_base_vertex_index`, `wined3d_stateblock_set_index_buffer` | store `BaseVertexIndex` and pass it to the draw; D3D9 receives it in `DrawIndexedPrimitive`. |
| `GetIndices` | does not exist | `d3d8_device_GetIndices` (`dlls/d3d8/device.c:3163`) → `wined3d_buffer_get_parent` | return the buffer and the stored base. |
| `CreatePixelShader` | does not exist | `d3d8_device_CreatePixelShader` (`dlls/d3d8/device.c:3195`) → `d3d8_allocate_handle`, `d3d8_pixel_shader_init` | ps_1_x bytecode -> handle; D3D9 `CreatePixelShader`; the bridge's SM1 translator already covers ps_1_1..1_4 (1_4 to be confirmed). |
| `SetPixelShader` | does not exist | `d3d8_device_SetPixelShader` (`dlls/d3d8/device.c:3242`) → `wined3d_stateblock_set_pixel_shader`, `d3d8_get_object` | handle; 0 disables the shader (in D3D9 it is NULL). |
| `GetPixelShader` | does not exist | `d3d8_device_GetPixelShader` (`dlls/d3d8/device.c:3272`) → `wined3d_shader_get_parent` | stored handle. |
| `DeletePixelShader` | does not exist | `d3d8_device_DeletePixelShader` (`dlls/d3d8/device.c:3300`) → `d3d8_free_handle`, `d3d8_pixel_shader_destroy` | free the handle. |
| `SetPixelShaderConstant` | does not exist | `d3d8_device_SetPixelShaderConstant` (`dlls/d3d8/device.c:3326`) → `wined3d_stateblock_set_ps_consts_f` | D3D9 `SetPixelShaderConstantF`. |
| `GetPixelShaderConstant` | does not exist | `d3d8_device_GetPixelShaderConstant` (`dlls/d3d8/device.c:3341`) → `wined3d_bound_range`, `wined3d_stateblock_get_ps_consts_f` | D3D9 `GetPixelShaderConstantF`. |
| `GetPixelShaderFunction` | does not exist | `d3d8_device_GetPixelShaderFunction` (`dlls/d3d8/device.c:3359`) → `d3d8_get_object`, `wined3d_shader_get_byte_code` | stored bytecode. |
| `DrawRectPatch` | does not exist | `d3d8_device_DrawRectPatch` (`dlls/d3d8/device.c:3383`) (trivial) | patches: the bridge's D3D9 does not have them (to be confirmed). |
| `DrawTriPatch` | does not exist | `d3d8_device_DrawTriPatch` (`dlls/d3d8/device.c:3391`) (trivial) | same. |
| `DeletePatch` | does not exist | `d3d8_device_DeletePatch` (`dlls/d3d8/device.c:3399`) **stub in Wine** | same. |

### 5.3 D3D8 resources and chains

The D3D8 resource objects are the same as D3D9's minus the new `D3DPOOL`/`Usage`: `GetDesc` returns the D3D8 `D3DSURFACE_DESC` (without `MultiSampleQuality`). All of them "do not exist"; each row is an interface with its own methods.

| Interface | Own methods (excluding IUnknown) | Wine |
|---|---|---|
| `IDirect3DSwapChain8` | Present, GetBackBuffer | `dlls/d3d8/swapchain.c` |
| `IDirect3DSurface8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, GetContainer, GetDesc, LockRect, UnlockRect | `dlls/d3d8/surface.c` |
| `IDirect3DVolume8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, GetContainer, GetDesc, LockBox, UnlockBox | `dlls/d3d8/volume.c` |
| `IDirect3DVertexBuffer8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, SetPriority, GetPriority, PreLoad, GetType, Lock, Unlock, GetDesc | `dlls/d3d8/buffer.c` |
| `IDirect3DIndexBuffer8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, SetPriority, GetPriority, PreLoad, GetType, Lock, Unlock, GetDesc | `dlls/d3d8/buffer.c` |
| `IDirect3DTexture8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, SetPriority, GetPriority, PreLoad, GetType, SetLOD, GetLOD, GetLevelCount, GetLevelDesc, GetSurfaceLevel, LockRect, UnlockRect, AddDirtyRect | `dlls/d3d8/texture.c` |
| `IDirect3DCubeTexture8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, SetPriority, GetPriority, PreLoad, GetType, SetLOD, GetLOD, GetLevelCount, GetLevelDesc, GetCubeMapSurface, LockRect, UnlockRect, AddDirtyRect | `dlls/d3d8/texture.c` |
| `IDirect3DVolumeTexture8` | GetDevice, SetPrivateData, GetPrivateData, FreePrivateData, SetPriority, GetPriority, PreLoad, GetType, SetLOD, GetLOD, GetLevelCount, GetLevelDesc, GetVolumeLevel, LockBox, UnlockBox, AddDirtyBox | `dlls/d3d8/texture.c` |

## 6. DXGI

Our side is not COM objects but pure C++ classes (`include/macky/dxgi/dxgi_device.hpp`): the list says which method has a C++ equivalent ("C++ equivalent") and which does not exist. The x64 COM bridge for `dxgi.dll`/`d3d12.dll` is already on main (`src/x64_recomp/x64_d3d12_bridge.cpp`, commits `a03886d` and `4387054`, with `CreateDXGIFactory(1,2)` and `d3d12.dll` ordinals 101/102) and forwards to these classes; the tables below were written earlier and still name the C++ equivalent, not the COM slot.

### 6.1 IDXGIFactory (base)

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `EnumAdapters` | C++ equivalent (no COM) `dxgi_device.cpp:161` | `dxgi_factory_EnumAdapters` (`dlls/dxgi/factory.c:163`) → `dxgi_factory_EnumAdapters1` |  |
| `MakeWindowAssociation` | does not exist | `dxgi_factory_MakeWindowAssociation` (`dlls/dxgi/factory.c:171`) → `wined3d_unregister_windows`, `wined3d_register_window` |  |
| `GetWindowAssociation` | does not exist | `dxgi_factory_GetWindowAssociation` (`dlls/dxgi/factory.c:193`) |  |
| `CreateSwapChain` | C++ equivalent (no COM) `dxgi_device.cpp:174` | `dxgi_factory_CreateSwapChain` (`dlls/dxgi/factory.c:206`) | `CreateSwapChainForLayer`: takes a CAMetalLayer, not an HWND or a queue |
| `CreateSoftwareAdapter` | does not exist | `dxgi_factory_CreateSoftwareAdapter` (`dlls/dxgi/factory.c:243`) **stub in Wine** |  |

### 6.2 IDXGIAdapter (base)

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `EnumOutputs` | does not exist | `dxgi_adapter_EnumOutputs` (`dlls/dxgi/adapter.c:128`) → `wined3d_adapter_get_output_count`, `dxgi_output_create` |  |
| `GetDesc` | C++ equivalent (no COM) `dxgi_device.cpp:63` | `dxgi_adapter_GetDesc` (`dlls/dxgi/adapter.c:196`) → `dxgi_adapter_get_desc` | `GetDesc1` |
| `CheckInterfaceSupport` | does not exist | `dxgi_adapter_CheckInterfaceSupport` (`dlls/dxgi/adapter.c:213`) → `wined3d_get_device_caps`, `wined3d_adapter_get_identifier` |  |

### 6.3 IDXGISwapChain (base)

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `Present` | C++ equivalent (no COM) `dxgi_device.cpp:113` | `d3d12_swapchain_Present` (`dlls/dxgi/swapchain.c:2420`) → `d3d12_swapchain_present` | sync_interval does not reach `displaySyncEnabled` |
| `GetBuffer` | C++ equivalent (no COM) `dxgi_device.cpp:103` | `d3d12_swapchain_GetBuffer` (`dlls/dxgi/swapchain.c:2429`) | returns `GpuTexture*`; `WrapSwapChainBackBuffer` wraps it as a D3D12 resource |
| `SetFullscreenState` | does not exist | `d3d12_swapchain_SetFullscreenState` (`dlls/dxgi/swapchain.c:2447`) → `dxgi_validate_swapchain_fullscreen_desc`, `wined3d_swapchain_state_set_fullscreen` |  |
| `GetFullscreenState` | does not exist | `d3d12_swapchain_GetFullscreenState` (`dlls/dxgi/swapchain.c:2529`) → `wined3d_swapchain_state_is_windowed` |  |
| `GetDesc` | C++ equivalent (no COM) `dxgi_device.cpp:107` | `d3d12_swapchain_GetDesc` (`dlls/dxgi/swapchain.c:2568`) → `wined3d_swapchain_state_is_windowed` | `GetDesc1` |
| `ResizeBuffers` | C++ equivalent (no COM) `dxgi_device.cpp:138` | `d3d12_swapchain_ResizeBuffers` (`dlls/dxgi/swapchain.c:2706`) → `d3d12_swapchain_resize_buffers` |  |
| `ResizeTarget` | does not exist | `d3d12_swapchain_ResizeTarget` (`dlls/dxgi/swapchain.c:2717`) → `dxgi_swapchain_resize_target` |  |
| `GetContainingOutput` | does not exist | `d3d12_swapchain_GetContainingOutput` (`dlls/dxgi/swapchain.c:2727`) → `vkd3d_get_device_parent` |  |
| `GetFrameStatistics` | does not exist | `d3d12_swapchain_GetFrameStatistics` (`dlls/dxgi/swapchain.c:2765`) **stub in Wine** |  |
| `GetLastPresentCount` | does not exist | `d3d12_swapchain_GetLastPresentCount` (`dlls/dxgi/swapchain.c:2773`) |  |

### 6.4 IDXGIOutput (base)

Does not exist. On Apple Silicon there is one display per `NSScreen`; `GetDisplayModeList`/`FindClosestMatchingMode` can be answered with the list of DDraw virtual modes.

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetDesc` | does not exist | `dxgi_output_GetDesc` (`dlls/dxgi/output.c:289`) → `wined3d_output_get_desc`, `wined3d_output_get_display_mode` |  |
| `GetDisplayModeList` | does not exist | `dxgi_output_GetDisplayModeList` (`dlls/dxgi/output.c:329`) → `dxgi_output_get_display_mode_list` **stub in Wine** |  |
| `FindClosestMatchingMode` | does not exist | `dxgi_output_FindClosestMatchingMode` (`dlls/dxgi/output.c:341`) → `dxgi_output_find_closest_matching_mode` |  |
| `WaitForVBlank` | does not exist | `dxgi_output_WaitForVBlank` (`dlls/dxgi/output.c:364`) **stub in Wine** |  |
| `TakeOwnership` | does not exist | `dxgi_output_TakeOwnership` (`dlls/dxgi/output.c:376`) → `wined3d_output_take_ownership` |  |
| `ReleaseOwnership` | does not exist | `dxgi_output_ReleaseOwnership` (`dlls/dxgi/output.c:393`) → `wined3d_output_release_ownership` |  |
| `GetGammaControlCapabilities` | does not exist | `dxgi_output_GetGammaControlCapabilities` (`dlls/dxgi/output.c:404`) |  |
| `SetGammaControl` | does not exist | `dxgi_output_SetGammaControl` (`dlls/dxgi/output.c:436`) → `wined3d_output_set_gamma_ramp` |  |
| `GetGammaControl` | does not exist | `dxgi_output_GetGammaControl` (`dlls/dxgi/output.c:468`) **stub in Wine** |  |
| `SetDisplaySurface` | does not exist | `dxgi_output_SetDisplaySurface` (`dlls/dxgi/output.c:476`) **stub in Wine** |  |
| `GetDisplaySurfaceData` | does not exist | `dxgi_output_GetDisplaySurfaceData` (`dlls/dxgi/output.c:483`) **stub in Wine** |  |
| `GetFrameStatistics` | does not exist | `dxgi_output_GetFrameStatistics` (`dlls/dxgi/output.c:490`) **stub in Wine** |  |

### 6.5 IDXGIDevice (base)

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetAdapter` | does not exist | `dxgi_device_GetAdapter` (`dlls/dxgi/device.c:163`) |  |
| `CreateSurface` | does not exist | `dxgi_device_CreateSurface` (`dlls/dxgi/device.c:174`) → `wined3d_texture_create`, `wined3d_texture_decref` |  |
| `QueryResourceResidency` | does not exist | `dxgi_device_QueryResourceResidency` (`dlls/dxgi/device.c:246`) **stub in Wine** |  |
| `SetGPUThreadPriority` | does not exist | `dxgi_device_SetGPUThreadPriority` (`dlls/dxgi/device.c:255`) **stub in Wine** |  |
| `GetGPUThreadPriority` | does not exist | `dxgi_device_GetGPUThreadPriority` (`dlls/dxgi/device.c:262`) **stub in Wine** |  |

### 6.6 DXGI extensions (1.1 to 1.6)

None exist. Own methods per interface according to Wine's IDL (`include/dxgi1_*.idl`); all of them inherit from the previous ones.

| Interface | Own methods |
|---|---|
| `IDXGIObject` | SetPrivateData, SetPrivateDataInterface, GetPrivateData, GetParent |
| `IDXGIDeviceSubObject` | GetDevice |
| `IDXGIResource` | GetSharedHandle, GetUsage, SetEvictionPriority, GetEvictionPriority |
| `IDXGIKeyedMutex` | AcquireSync, ReleaseSync |
| `IDXGISurface` | GetDesc, Map, Unmap |
| `IDXGISurface1` | GetDC, ReleaseDC |
| `IDXGISurface2` | GetResource |
| `IDXGIAdapter1` | GetDesc1 |
| `IDXGIAdapter2` | GetDesc2 |
| `IDXGIAdapter3` | RegisterHardwareContentProtectionTeardownStatusEvent, UnregisterHardwareContentProtectionTeardownStatus, QueryVideoMemoryInfo, SetVideoMemoryReservation, RegisterVideoMemoryBudgetChangeNotificationEvent, UnregisterVideoMemoryBudgetChangeNotification |
| `IDXGIAdapter4` | GetDesc3 |
| `IDXGIFactory1` | EnumAdapters1, IsCurrent |
| `IDXGIFactory2` | IsWindowedStereoEnabled, CreateSwapChainForHwnd, CreateSwapChainForCoreWindow, GetSharedResourceAdapterLuid, RegisterStereoStatusWindow, RegisterStereoStatusEvent, UnregisterStereoStatus, RegisterOcclusionStatusWindow, RegisterOcclusionStatusEvent, UnregisterOcclusionStatus, CreateSwapChainForComposition |
| `IDXGIFactory3` | GetCreationFlags |
| `IDXGIFactory4` | EnumAdapterByLuid, EnumWarpAdapter |
| `IDXGIFactory5` | CheckFeatureSupport |
| `IDXGIFactory6` | EnumAdapterByGpuPreference |
| `IDXGIFactory7` | RegisterAdaptersChangedEvent, UnregisterAdaptersChangedEvent |
| `IDXGIDevice1` | SetMaximumFrameLatency, GetMaximumFrameLatency |
| `IDXGIDevice2` | OfferResources, ReclaimResources, EnqueueSetEvent |
| `IDXGIDevice3` | Trim |
| `IDXGIDevice4` | OfferResources1, ReclaimResources1 |
| `IDXGISwapChain1` | GetDesc1, GetFullscreenDesc, GetHwnd, GetCoreWindow, Present1, IsTemporaryMonoSupported, GetRestrictToOutput, SetBackgroundColor, GetBackgroundColor, SetRotation, GetRotation |
| `IDXGISwapChain2` | SetSourceSize, GetSourceSize, SetMaximumFrameLatency, GetMaximumFrameLatency, GetFrameLatencyWaitableObject, SetMatrixTransform, GetMatrixTransform |
| `IDXGISwapChain3` | GetCurrentBackBufferIndex, CheckColorSpaceSupport, SetColorSpace1, ResizeBuffers1 |
| `IDXGISwapChain4` | SetHDRMetaData |
| `IDXGIOutput1` | GetDisplayModeList1, FindClosestMatchingMode1, GetDisplaySurfaceData1, DuplicateOutput |
| `IDXGIOutput2` | SupportsOverlays |
| `IDXGIOutput3` | CheckOverlaySupport |
| `IDXGIOutput4` | CheckOverlayColorSpaceSupport |
| `IDXGIOutput5` | DuplicateOutput1 |
| `IDXGIOutput6` | GetDesc1, CheckHardwareCompositionSupport |
| `IDXGIOutputDuplication` | GetDesc, AcquireNextFrame, GetFrameDirtyRects, GetFrameMoveRects, GetFramePointerShape, MapDesktopSurface, UnMapDesktopSurface, ReleaseFrame |
| `IDXGIDisplayControl` | IsStereoEnabled, SetStereoEnabled |
| `IDXGIDecodeSwapChain` | PresentBuffer, SetSourceRect, SetTargetRect, SetDestSize, GetSourceRect, GetTargetRect, GetDestSize, SetColorSpace, GetColorSpace |

## 7. Direct3D 12

Same rules as DXGI: C++ classes (`include/macky/d3d12/d3d12_device.hpp`), no COM, tested on Metal 4 with `test_d3d12_metal4`. The common rows `QueryInterface/AddRef/Release/GetPrivateData/SetPrivateData/SetPrivateDataInterface/SetName/GetDevice` are not repeated: they do not exist as COM. The reference is vkd3d (`libs/vkd3d`), whose vtable table is that of `ID3D12Device9`, `ID3D12GraphicsCommandList6`, etc.; the methods of the base interface are listed here (those of Device versions 1..10 and CommandList 1..7 are summarized in 7.9).

### 7.1 ID3D12Device

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetNodeCount` | does not exist | `d3d12_device_GetNodeCount` (`libs/vkd3d/device.c:3231`) |  |
| `CreateCommandQueue` | C++ equivalent (no COM) `d3d12_device.cpp:808` | `d3d12_device_CreateCommandQueue` (`libs/vkd3d/device.c:3238`) → `d3d12_command_queue_create` |  |
| `CreateCommandAllocator` | C++ equivalent (no COM) `d3d12_device.cpp:816` | `d3d12_device_CreateCommandAllocator` (`libs/vkd3d/device.c:3255`) → `d3d12_command_allocator_create` |  |
| `CreateGraphicsPipelineState` | C++ equivalent (no COM) `d3d12_device.cpp:945` | `d3d12_device_CreateGraphicsPipelineState` (`libs/vkd3d/device.c:3272`) → `d3d12_pipeline_state_create_graphics` | only from MSL (`CreateGraphicsPipelineStateFromMsl`), not DXIL/bytecode |
| `CreateComputePipelineState` | does not exist | `d3d12_device_CreateComputePipelineState` (`libs/vkd3d/device.c:3289`) → `d3d12_pipeline_state_create_compute` |  |
| `CreateCommandList` | C++ equivalent (no COM) `d3d12_device.cpp:821` | `d3d12_device_CreateCommandList` (`libs/vkd3d/device.c:3306`) → `d3d12_command_list_create`, `d3d12_command_list_reset` |  |
| `CheckFeatureSupport` | does not exist | `d3d12_device_CheckFeatureSupport` (`libs/vkd3d/device.c:3438`) → `d3d12_device_is_uma`, `vkd3d_get_format` |  |
| `CreateDescriptorHeap` | C++ equivalent (no COM) `d3d12_device.cpp:882` | `d3d12_device_CreateDescriptorHeap` (`libs/vkd3d/device.c:4298`) → `d3d12_descriptor_heap_create` |  |
| `GetDescriptorHandleIncrementSize` | C++ equivalent (no COM) `d3d12_device.cpp:891` | `d3d12_device_GetDescriptorHandleIncrementSize` (`libs/vkd3d/device.c:4315`) |  |
| `CreateRootSignature` | does not exist | `d3d12_device_CreateRootSignature` (`libs/vkd3d/device.c:4338`) → `d3d12_root_signature_create` |  |
| `CreateConstantBufferView` | does not exist | `d3d12_device_CreateConstantBufferView` (`libs/vkd3d/device.c:4358`) → `d3d12_desc_create_cbv`, `d3d12_desc_write_atomic` |  |
| `CreateShaderResourceView` | does not exist | `d3d12_device_CreateShaderResourceView` (`libs/vkd3d/device.c:4370`) → `d3d12_desc_create_srv`, `d3d12_desc_write_atomic` |  |
| `CreateUnorderedAccessView` | does not exist | `d3d12_device_CreateUnorderedAccessView` (`libs/vkd3d/device.c:4384`) → `d3d12_desc_create_uav`, `d3d12_desc_write_atomic` |  |
| `CreateRenderTargetView` | C++ equivalent (no COM) `d3d12_device.cpp:895` | `d3d12_device_CreateRenderTargetView` (`libs/vkd3d/device.c:4399`) → `d3d12_rtv_desc_create_rtv` | mip/slice other than 0: empty |
| `CreateDepthStencilView` | C++ equivalent (no COM) `d3d12_device.cpp:920` | `d3d12_device_CreateDepthStencilView` (`libs/vkd3d/device.c:4410`) → `d3d12_dsv_desc_create_dsv` |  |
| `CreateSampler` | does not exist | `d3d12_device_CreateSampler` (`libs/vkd3d/device.c:4421`) → `d3d12_desc_create_sampler`, `d3d12_desc_write_atomic` |  |
| `CopyDescriptors` | does not exist | `d3d12_device_CopyDescriptors` (`libs/vkd3d/device.c:4433`) → `d3d12_desc_get_descriptor_heap`, `d3d12_desc_copy` |  |
| `CopyDescriptorsSimple` | does not exist | `d3d12_device_CopyDescriptorsSimple` (`libs/vkd3d/device.c:4496`) → `d3d12_device_CopyDescriptors` |  |
| `GetResourceAllocationInfo` | does not exist | `d3d12_device_GetResourceAllocationInfo` (`libs/vkd3d/device.c:4626`) → `d3d12_device_get_resource_allocation_info` |  |
| `GetCustomHeapProperties` | does not exist | `d3d12_device_GetCustomHeapProperties` (`libs/vkd3d/device.c:4642`) → `d3d12_device_is_uma` |  |
| `CreateCommittedResource` | C++ equivalent (no COM) `d3d12_device.cpp:830` | `d3d12_device_CreateCommittedResource` (`libs/vkd3d/device.c:4685`) → `d3d12_committed_resource_create` |  |
| `CreateHeap` | does not exist | `d3d12_device_CreateHeap` (`libs/vkd3d/device.c:4712`) → `d3d12_heap_create` |  |
| `CreatePlacedResource` | does not exist | `d3d12_device_CreatePlacedResource` (`libs/vkd3d/device.c:4731`) → `d3d12_placed_resource_create` |  |
| `CreateReservedResource` | does not exist | `d3d12_device_CreateReservedResource` (`libs/vkd3d/device.c:4757`) → `d3d12_reserved_resource_create` |  |
| `CreateSharedHandle` | does not exist | `d3d12_device_CreateSharedHandle` (`libs/vkd3d/device.c:4778`) **stub in Wine** |  |
| `OpenSharedHandle` | does not exist | `d3d12_device_OpenSharedHandle` (`libs/vkd3d/device.c:4790`) **stub in Wine** |  |
| `OpenSharedHandleByName` | does not exist | `d3d12_device_OpenSharedHandleByName` (`libs/vkd3d/device.c:4799`) **stub in Wine** |  |
| `MakeResident` | does not exist | `d3d12_device_MakeResident` (`libs/vkd3d/device.c:4810`) |  |
| `Evict` | does not exist | `d3d12_device_Evict` (`libs/vkd3d/device.c:4828`) (trivial) |  |
| `CreateFence` | C++ equivalent (no COM) `d3d12_device.cpp:941` | `d3d12_device_CreateFence` (`libs/vkd3d/device.c:4837`) → `d3d12_fence_create` |  |
| `GetDeviceRemovedReason` | does not exist | `d3d12_device_GetDeviceRemovedReason` (`libs/vkd3d/device.c:4853`) |  |
| `GetCopyableFootprints` | does not exist | `d3d12_device_GetCopyableFootprints` (`libs/vkd3d/device.c:4950`) → `d3d12_device_get_copyable_footprints` |  |
| `CreateQueryHeap` | does not exist | `d3d12_device_CreateQueryHeap` (`libs/vkd3d/device.c:4969`) → `d3d12_query_heap_create` |  |
| `SetStablePowerState` | does not exist | `d3d12_device_SetStablePowerState` (`libs/vkd3d/device.c:4985`) **stub in Wine** |  |
| `CreateCommandSignature` | does not exist | `d3d12_device_CreateCommandSignature` (`libs/vkd3d/device.c:4992`) → `d3d12_command_signature_create` |  |
| `GetResourceTiling` | does not exist | `d3d12_device_GetResourceTiling` (`libs/vkd3d/device.c:5010`) → `d3d12_resource_get_tiling` |  |
| `GetAdapterLuid` | does not exist | `d3d12_device_GetAdapterLuid` (`libs/vkd3d/device.c:5030`) |  |

### 7.2 ID3D12CommandQueue

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `UpdateTileMappings` | does not exist | `d3d12_command_queue_UpdateTileMappings` (`libs/vkd3d/command.c:6809`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `CopyTileMappings` | does not exist | `d3d12_command_queue_CopyTileMappings` (`libs/vkd3d/command.c:6912`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `ExecuteCommandLists` | C++ equivalent (no COM) `d3d12_device.cpp:776` | `d3d12_command_queue_ExecuteCommandLists` (`libs/vkd3d/command.c:6990`) → `vkd3d_calloc`, `d3d12_device_mark_as_removed` |  |
| `SetMarker` | does not exist | `d3d12_command_queue_SetMarker` (`libs/vkd3d/command.c:7046`) **stub in Wine** |  |
| `BeginEvent` | does not exist | `d3d12_command_queue_BeginEvent` (`libs/vkd3d/command.c:7053`) **stub in Wine** |  |
| `EndEvent` | does not exist | `d3d12_command_queue_EndEvent` (`libs/vkd3d/command.c:7060`) **stub in Wine** |  |
| `Signal` | C++ equivalent (no COM) `d3d12_device.cpp:789` | `d3d12_command_queue_Signal` (`libs/vkd3d/command.c:7095`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `Wait` | does not exist | `d3d12_command_queue_Wait` (`libs/vkd3d/command.c:7435`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `GetTimestampFrequency` | does not exist | `d3d12_command_queue_GetTimestampFrequency` (`libs/vkd3d/command.c:7466`) |  |
| `GetClockCalibration` | does not exist | `d3d12_command_queue_GetClockCalibration` (`libs/vkd3d/command.c:7487`) → `VK_CALL` |  |
| `GetDesc` | C++ equivalent (no COM) | `d3d12_command_queue_GetDesc` (`libs/vkd3d/command.c:7549`) | `desc_` field in the header |

### 7.3 ID3D12GraphicsCommandList

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetType` | C++ equivalent (no COM) | `d3d12_command_list_GetType` (`libs/vkd3d/command.c:2643`) | `GetType()` accessor in the header |
| `Close` | C++ equivalent (no COM) `d3d12_device.cpp:327` | `d3d12_command_list_Close` (`libs/vkd3d/command.c:2652`) → `d3d12_command_list_end_current_render_pass`, `VK_CALL` |  |
| `Reset` | C++ equivalent (no COM) `d3d12_device.cpp:306` | `d3d12_command_list_Reset` (`libs/vkd3d/command.c:2742`) → `d3d12_command_list_reset` |  |
| `ClearState` | does not exist | `d3d12_command_list_ClearState` (`libs/vkd3d/command.c:2753`) **stub in Wine** |  |
| `DrawInstanced` | C++ equivalent (no COM) `d3d12_device.cpp:723` | `d3d12_command_list_DrawInstanced` (`libs/vkd3d/command.c:3684`) → `d3d12_command_list_begin_render_pass`, `VK_CALL` |  |
| `DrawIndexedInstanced` | C++ equivalent (no COM) `d3d12_device.cpp:730` | `d3d12_command_list_DrawIndexedInstanced` (`libs/vkd3d/command.c:3708`) → `d3d12_command_list_begin_render_pass`, `d3d12_command_list_check_index_buffer_strip_cut_value` |  |
| `Dispatch` | does not exist | `d3d12_command_list_Dispatch` (`libs/vkd3d/command.c:3734`) → `d3d12_command_list_update_compute_state`, `VK_CALL` |  |
| `CopyBufferRegion` | C++ equivalent (no COM) `d3d12_device.cpp:750` | `d3d12_command_list_CopyBufferRegion` (`libs/vkd3d/command.c:3753`) → `d3d12_resource_is_buffer`, `d3d12_command_list_track_resource_usage` |  |
| `CopyTextureRegion` | does not exist | `d3d12_command_list_CopyTextureRegion` (`libs/vkd3d/command.c:4038`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` |  |
| `CopyResource` | does not exist | `d3d12_command_list_CopyResource` (`libs/vkd3d/command.c:4163`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` |  |
| `CopyTiles` | does not exist | `d3d12_command_list_CopyTiles` (`libs/vkd3d/command.c:4240`) **stub in Wine** |  |
| `ResolveSubresource` | does not exist | `d3d12_command_list_ResolveSubresource` (`libs/vkd3d/command.c:4251`) → `d3d12_resource_is_texture`, `d3d12_command_list_track_resource_usage` |  |
| `IASetPrimitiveTopology` | C++ equivalent (no COM) `d3d12_device.cpp:662` | `d3d12_command_list_IASetPrimitiveTopology` (`libs/vkd3d/command.c:4318`) → `d3d12_command_list_invalidate_current_pipeline` |  |
| `RSSetViewports` | C++ equivalent (no COM) `d3d12_device.cpp:609` | `d3d12_command_list_RSSetViewports` (`libs/vkd3d/command.c:4332`) → `VK_CALL` | viewport 0 only |
| `RSSetScissorRects` | C++ equivalent (no COM) `d3d12_device.cpp:617` | `d3d12_command_list_RSSetScissorRects` (`libs/vkd3d/command.c:4378`) → `VK_CALL` | rect 0 only |
| `OMSetBlendFactor` | C++ equivalent (no COM) `d3d12_device.cpp:551` | `d3d12_command_list_OMSetBlendFactor` (`libs/vkd3d/command.c:4407`) → `VK_CALL` |  |
| `OMSetStencilRef` | C++ equivalent (no COM) `d3d12_device.cpp:558` | `d3d12_command_list_OMSetStencilRef` (`libs/vkd3d/command.c:4419`) → `VK_CALL` |  |
| `SetPipelineState` | C++ equivalent (no COM) `d3d12_device.cpp:625` | `d3d12_command_list_SetPipelineState` (`libs/vkd3d/command.c:4431`) → `d3d12_command_list_invalidate_bindings`, `d3d12_command_list_invalidate_current_pipeline` |  |
| `ResourceBarrier` | C++ equivalent (no COM) `d3d12_device.cpp:351` | `d3d12_command_list_ResourceBarrier` (`libs/vkd3d/command.c:4486`) → `d3d12_command_list_end_current_render_pass`, `d3d12_command_list_mark_as_invalid` | merges A->B->C; no split barriers: to be confirmed |
| `ExecuteBundle` | does not exist | `d3d12_command_list_ExecuteBundle` (`libs/vkd3d/command.c:4715`) **stub in Wine** |  |
| `SetDescriptorHeaps` | does not exist | `d3d12_command_list_SetDescriptorHeaps` (`libs/vkd3d/command.c:4721`) |  |
| `SetComputeRootSignature` | does not exist | `d3d12_command_list_SetComputeRootSignature` (`libs/vkd3d/command.c:4747`) → `d3d12_command_list_set_root_signature` |  |
| `SetGraphicsRootSignature` | does not exist | `d3d12_command_list_SetGraphicsRootSignature` (`libs/vkd3d/command.c:4758`) → `d3d12_command_list_set_root_signature` |  |
| `SetComputeRootDescriptorTable` | does not exist | `d3d12_command_list_SetComputeRootDescriptorTable` (`libs/vkd3d/command.c:4800`) → `d3d12_command_list_set_descriptor_table` |  |
| `SetGraphicsRootDescriptorTable` | does not exist | `d3d12_command_list_SetGraphicsRootDescriptorTable` (`libs/vkd3d/command.c:4812`) → `d3d12_command_list_set_descriptor_table` |  |
| `SetComputeRoot32BitConstant` | does not exist | `d3d12_command_list_SetComputeRoot32BitConstant` (`libs/vkd3d/command.c:4837`) → `d3d12_command_list_set_root_constants` |  |
| `SetGraphicsRoot32BitConstant` | C++ equivalent (no COM) `d3d12_device.cpp:646` | `d3d12_command_list_SetGraphicsRoot32BitConstant` (`libs/vkd3d/command.c:4849`) → `d3d12_command_list_set_root_constants` |  |
| `SetComputeRoot32BitConstants` | does not exist | `d3d12_command_list_SetComputeRoot32BitConstants` (`libs/vkd3d/command.c:4861`) → `d3d12_command_list_set_root_constants` |  |
| `SetGraphicsRoot32BitConstants` | C++ equivalent (no COM) `d3d12_device.cpp:635` | `d3d12_command_list_SetGraphicsRoot32BitConstants` (`libs/vkd3d/command.c:4873`) → `d3d12_command_list_set_root_constants` |  |
| `SetComputeRootConstantBufferView` | does not exist | `d3d12_command_list_SetComputeRootConstantBufferView` (`libs/vkd3d/command.c:4936`) → `d3d12_command_list_set_root_cbv` |  |
| `SetGraphicsRootConstantBufferView` | C++ equivalent (no COM) `d3d12_device.cpp:651` | `d3d12_command_list_SetGraphicsRootConstantBufferView` (`libs/vkd3d/command.c:4947`) → `d3d12_command_list_set_root_cbv` |  |
| `SetComputeRootShaderResourceView` | does not exist | `d3d12_command_list_SetComputeRootShaderResourceView` (`libs/vkd3d/command.c:5007`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetGraphicsRootShaderResourceView` | does not exist | `d3d12_command_list_SetGraphicsRootShaderResourceView` (`libs/vkd3d/command.c:5019`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetComputeRootUnorderedAccessView` | does not exist | `d3d12_command_list_SetComputeRootUnorderedAccessView` (`libs/vkd3d/command.c:5031`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetGraphicsRootUnorderedAccessView` | does not exist | `d3d12_command_list_SetGraphicsRootUnorderedAccessView` (`libs/vkd3d/command.c:5043`) → `d3d12_command_list_set_root_descriptor` |  |
| `IASetIndexBuffer` | C++ equivalent (no COM) `d3d12_device.cpp:681` | `d3d12_command_list_IASetIndexBuffer` (`libs/vkd3d/command.c:5055`) → `vkd3d_gpu_va_allocator_dereference`, `VK_CALL` |  |
| `IASetVertexBuffers` | C++ equivalent (no COM) `d3d12_device.cpp:667` | `d3d12_command_list_IASetVertexBuffers` (`libs/vkd3d/command.c:5098`) → `vkd3d_bound_range`, `vkd3d_gpu_va_allocator_dereference` |  |
| `SOSetTargets` | does not exist | `d3d12_command_list_SOSetTargets` (`libs/vkd3d/command.c:5172`) → `d3d12_command_list_end_current_render_pass`, `vkd3d_bound_range` |  |
| `OMSetRenderTargets` | C++ equivalent (no COM) `d3d12_device.cpp:525` | `d3d12_command_list_OMSetRenderTargets` (`libs/vkd3d/command.c:5237`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_allocator_add_view` |  |
| `ClearDepthStencilView` | C++ equivalent (no COM) `d3d12_device.cpp:585` | `d3d12_command_list_ClearDepthStencilView` (`libs/vkd3d/command.c:5444`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` | clear with rects: open |
| `ClearRenderTargetView` | C++ equivalent (no COM) `d3d12_device.cpp:564` | `d3d12_command_list_ClearRenderTargetView` (`libs/vkd3d/command.c:5499`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` | clear with rects: open |
| `ClearUnorderedAccessViewUint` | does not exist | `d3d12_command_list_ClearUnorderedAccessViewUint` (`libs/vkd3d/command.c:5835`) → `d3d12_command_list_clear_uav`, `vkd3d_view_decref` |  |
| `ClearUnorderedAccessViewFloat` | does not exist | `d3d12_command_list_ClearUnorderedAccessViewFloat` (`libs/vkd3d/command.c:5868`) → `d3d12_command_list_clear_uav`, `vkd3d_view_decref` |  |
| `DiscardResource` | does not exist | `d3d12_command_list_DiscardResource` (`libs/vkd3d/command.c:5901`) |  |
| `BeginQuery` | does not exist | `d3d12_command_list_BeginQuery` (`libs/vkd3d/command.c:5907`) → `d3d12_command_list_end_current_render_pass`, `VK_CALL` |  |
| `EndQuery` | does not exist | `d3d12_command_list_EndQuery` (`libs/vkd3d/command.c:5937`) → `d3d12_command_list_end_current_render_pass`, `d3d12_query_heap_mark_result_as_available` |  |
| `ResolveQueryData` | does not exist | `d3d12_command_list_ResolveQueryData` (`libs/vkd3d/command.c:5982`) → `d3d12_resource_is_buffer`, `d3d12_command_list_end_current_render_pass` |  |
| `SetPredication` | does not exist | `d3d12_command_list_SetPredication` (`libs/vkd3d/command.c:6063`) → `d3d12_command_list_end_current_render_pass`, `d3d12_resource_is_buffer` |  |
| `SetMarker` | does not exist | `d3d12_command_list_SetMarker` (`libs/vkd3d/command.c:6135`) **stub in Wine** |  |
| `BeginEvent` | does not exist | `d3d12_command_list_BeginEvent` (`libs/vkd3d/command.c:6141`) **stub in Wine** |  |
| `EndEvent` | does not exist | `d3d12_command_list_EndEvent` (`libs/vkd3d/command.c:6147`) **stub in Wine** |  |
| `ExecuteIndirect` | does not exist | `d3d12_command_list_ExecuteIndirect` (`libs/vkd3d/command.c:6156`) → `d3d12_command_signature_incref`, `d3d12_command_list_begin_render_pass` |  |

### 7.4 ID3D12CommandAllocator

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `Reset` | C++ equivalent (no COM) `d3d12_device.cpp:247` | `d3d12_command_allocator_Reset` (`libs/vkd3d/command.c:1954`) → `d3d12_command_allocator_free_resources`, `VK_CALL` |  |

### 7.5 ID3D12Fence

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetCompletedValue` | C++ equivalent (no COM) `d3d12_device.cpp:220` | `d3d12_fence_GetCompletedValue` (`libs/vkd3d/command.c:1104`) → `vkd3d_mutex_lock`, `vkd3d_mutex_unlock` |  |
| `SetEventOnCompletion` | C++ equivalent (no COM) `d3d12_device.cpp:230` | `d3d12_fence_SetEventOnCompletion` (`libs/vkd3d/command.c:1135`) → `vkd3d_mutex_lock`, `vkd3d_mutex_unlock` | blocking `WaitForValue`; no event HANDLE |
| `Signal` | C++ equivalent (no COM) `d3d12_device.cpp:225` | `d3d12_fence_Signal` (`libs/vkd3d/command.c:1206`) → `d3d12_fence_signal_cpu_timeline_semaphore`, `d3d12_fence_signal` | `SignalFromCpu` |

### 7.6 ID3D12Resource

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `Map` | C++ equivalent (no COM) `d3d12_device.cpp:153` | `d3d12_resource_Map` (`libs/vkd3d/resource.c:1427`) → `d3d12_resource_is_cpu_accessible`, `d3d12_resource_desc_get_sub_resource_count` |  |
| `Unmap` | C++ equivalent (no COM) `d3d12_device.cpp:163` | `d3d12_resource_Unmap` (`libs/vkd3d/resource.c:1476`) → `d3d12_resource_desc_get_sub_resource_count`, `d3d12_resource_flush` |  |
| `GetDesc` | C++ equivalent (no COM) | `d3d12_resource_GetDesc` (`libs/vkd3d/resource.c:1498`) | accessor in the header |
| `GetGPUVirtualAddress` | C++ equivalent (no COM) `d3d12_device.cpp:167` | `d3d12_resource_GetGPUVirtualAddress` (`libs/vkd3d/resource.c:1509`) |  |
| `WriteToSubresource` | does not exist | `d3d12_resource_WriteToSubresource` (`libs/vkd3d/resource.c:1518`) → `d3d12_resource_is_buffer`, `d3d12_resource_get_level_box` |  |
| `ReadFromSubresource` | does not exist | `d3d12_resource_ReadFromSubresource` (`libs/vkd3d/resource.c:1603`) → `d3d12_resource_is_buffer`, `d3d12_resource_get_level_box` |  |
| `GetHeapProperties` | does not exist | `d3d12_resource_GetHeapProperties` (`libs/vkd3d/resource.c:1688`) |  |

### 7.7 ID3D12DescriptorHeap

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetDesc` | C++ equivalent (no COM) | `d3d12_descriptor_heap_GetDesc` (`libs/vkd3d/resource.c:4252`) | accessor in the header |
| `GetCPUDescriptorHandleForHeapStart` | C++ equivalent (no COM) `d3d12_device.cpp:178` | `d3d12_descriptor_heap_GetCPUDescriptorHandleForHeapStart` (`libs/vkd3d/resource.c:4263`) |  |
| `GetGPUDescriptorHandleForHeapStart` | C++ equivalent (no COM) `d3d12_device.cpp:182` | `d3d12_descriptor_heap_GetGPUDescriptorHandleForHeapStart` (`libs/vkd3d/resource.c:4275`) |  |

### 7.8a ID3D12Heap

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetDesc` | does not exist | `d3d12_heap_GetDesc` (`libs/vkd3d/resource.c:417`) |  |

### 7.8b ID3D12QueryHeap

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|

### 7.8c ID3D12CommandSignature

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|

### 7.8d ID3D12RootSignature

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|

### 7.8e ID3D12PipelineState

| Method | Our status | How Wine / vkd3d does it | Notes |
|---|---|---|---|
| `GetCachedBlob` | does not exist | `d3d12_pipeline_state_GetCachedBlob` (`libs/vkd3d/state.c:2410`) **stub in Wine** |  |

### 7.9 D3D12 extensions (Device1..10, CommandList1..7, etc.)

None exist. Own methods per interface according to Wine's IDL (`include/d3d12.idl`).

| Interface | Own methods |
|---|---|
| `ID3D12Object` | GetPrivateData, SetPrivateData, SetPrivateDataInterface, SetName |
| `ID3D12DeviceChild` | GetDevice |
| `ID3D12Pageable` | - |
| `ID3D12CommandList` | GetType |
| `ID3D12Device1` | CreatePipelineLibrary, SetEventOnMultipleFenceCompletion, SetResidencyPriority |
| `ID3D12Device2` | CreatePipelineState |
| `ID3D12Device3` | OpenExistingHeapFromAddress, OpenExistingHeapFromFileMapping, EnqueueMakeResident |
| `ID3D12Device4` | CreateCommandList1, CreateProtectedResourceSession, CreateCommittedResource1, CreateHeap1, CreateReservedResource1, GetResourceAllocationInfo1 |
| `ID3D12Device5` | CreateLifetimeTracker, RemoveDevice, EnumerateMetaCommands, EnumerateMetaCommandParameters, CreateMetaCommand, CreateStateObject, GetRaytracingAccelerationStructurePrebuildInfo, CheckDriverMatchingIdentifier |
| `ID3D12Device6` | SetBackgroundProcessingMode |
| `ID3D12Device7` | AddToStateObject, CreateProtectedResourceSession1 |
| `ID3D12Device8` | GetResourceAllocationInfo2, CreateCommittedResource2, CreatePlacedResource1, CreateSamplerFeedbackUnorderedAccessView, GetCopyableFootprints1 |
| `ID3D12Device9` | CreateShaderCacheSession, ShaderCacheControl, CreateCommandQueue1 |
| `ID3D12Device10` | CreateCommittedResource3, CreatePlacedResource2, CreateReservedResource2 |
| `ID3D12GraphicsCommandList1` | AtomicCopyBufferUINT, AtomicCopyBufferUINT64, OMSetDepthBounds, SetSamplePositions, ResolveSubresourceRegion, SetViewInstanceMask |
| `ID3D12GraphicsCommandList2` | WriteBufferImmediate |
| `ID3D12GraphicsCommandList3` | SetProtectedResourceSession |
| `ID3D12GraphicsCommandList4` | BeginRenderPass, EndRenderPass, InitializeMetaCommand, ExecuteMetaCommand, BuildRaytracingAccelerationStructure, EmitRaytracingAccelerationStructurePostbuildInfo, CopyRaytracingAccelerationStructure, SetPipelineState1, DispatchRays |
| `ID3D12GraphicsCommandList5` | RSSetShadingRate, RSSetShadingRateImage |
| `ID3D12GraphicsCommandList6` | DispatchMesh |
| `ID3D12GraphicsCommandList7` | Barrier |
| `ID3D12Resource1` | GetProtectedResourceSession |
| `ID3D12Resource2` | GetDesc1 |
| `ID3D12Heap1` | GetProtectedResourceSession |
| `ID3D12Fence1` | GetCreationFlags |
| `ID3D12PipelineLibrary` | StorePipeline, LoadGraphicsPipeline, LoadComputePipeline, GetSerializedSize, Serialize |
| `ID3D12PipelineLibrary1` | LoadPipeline |
| `ID3D12StateObject` | - |
| `ID3D12StateObjectProperties` | GetShaderIdentifier, GetShaderStackSize, GetPipelineStackSize, SetPipelineStackSize |
| `ID3D12ProtectedSession` | GetStatusFence, GetSessionStatus |
| `ID3D12MetaCommand` | GetRequiredParameterResourceSize |
| `ID3D12ShaderCacheSession` | FindValue, StoreValue, SetDeleteOnDestroy, GetDesc |

