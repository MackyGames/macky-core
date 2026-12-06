# Cobertura de DirectX por método: macky-core contra Wine y vkd3d

Matriz método por método de las interfaces COM de DirectX que `macky-core` implementa (o debería implementar) frente a la implementación de referencia de Wine (`ddraw`, `d3d8`, `dxgi`, `wined3d`) y de vkd3d (`libs/vkd3d`, D3D12). Sirve para saber qué es real, qué es stub y qué falta, y alimentar el [KANBAN.md](../KANBAN.md). **No cambia código.** D3D9 ya tiene su inventario en [d3d9-brechas.md](d3d9-brechas.md) y no se repite aquí.

Fecha: 2026-11-30. Referencias leídas en modo solo lectura: Wine `23d161d8c6b7`, vkd3d `5947216eb136` (clones superficiales en `referentes/`). Los hechos de Wine/vkd3d (no nuestras brechas) están curados en la KB: [`knowledge/directx/`](../knowledge/directx/).

## 1. Cómo leerlo

- **Nuestro estado:** `real` = hace lo que hace DirectDraw para nuestro modelo virtual; `parcial` = hace lo principal pero con una limitación anotada; `stub (OK sin efecto)` = responde éxito sin hacer lo que Wine sí hace; `stub (HRESULT de error)` = responde un `DDERR_*`/`E_*` fijo; `no existe` = la ranura ni se registra o la interfaz no se ofrece; `equivalente C++ (sin COM)` = DXGI/D3D12 de `render_core`, que son clases C++ y no objetos COM (todavía no se exponen al guest).
- **Referencias:** `archivo.cpp:línea` es el nombre del archivo en `src/x86_recomp/` (`x86_ddraw.cpp`) o `src/render_core/frontends/` (`d3d12_device.cpp`, `dxgi_device.cpp`), en esta rama. La columna de Wine da la función de la vtable más derivada y la ruta dentro del repo de Wine/vkd3d, más hasta dos llamadas internas a las que delega (extraídas del código, no inventadas); `stub en Wine` marca cuerpos con `FIXME` y `E_NOTIMPL`/`DDERR_UNSUPPORTED`.
- **Versiones:** en DirectDraw/Direct3D cada tabla une las versiones (`1,2,3,4,7`) y muestra el método de la versión mayor. El porcentaje cuenta métodos únicos por familia, no ranuras por versión.
- **"Por confirmar":** dato que no pude verificar sin el ejecutable del juego o sin correr nada.

## 2. Resumen

| API | Métodos únicos | real | parcial | stub OK | stub error | equivalente C++ | no existe | Real + parcial | Equivalente C++ |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| DirectDraw 1–7 (DirectDraw, Surface, Palette, Clipper, GammaControl) | 100 | 55 | 16 | 9 | 15 | 0 | 5 | 71 % | - |
| Direct3D 5–7 (IDirect3D…7, Device…7, Viewport, Material, Light, Texture, ExecuteBuffer, VertexBuffer) | 148 | 0 | 0 | 0 | 0 | 0 | 148 | 0 % | - |
| Direct3D 8 | 197 | 0 | 0 | 0 | 0 | 0 | 197 | 0 % | - |
| DXGI (1.0 base + extensiones 1.1–1.6) | 141 | 0 | 0 | 0 | 0 | 7 | 134 | 0 % | 5 % |
| Direct3D 12 (interfaces base + extensiones) | 199 | 0 | 0 | 0 | 0 | 45 | 154 | 0 % | 23 % |

Lectura honesta de los números:

- **DirectDraw** tiene COM completo hacia el guest. **DXGI y D3D12 también tienen puente COM x64 en main** (`src/x64_recomp/x64_d3d12_bridge.cpp`, commits `a03886d` y `4387054`): `CreateDXGIFactory(1,2)`, `D3D12CreateDevice` (ordinal 101) y vtables reales sobre la rebanada Metal 4, con DXIL traducido por Metal Shader Converter. Los porcentajes de DXGI y D3D12 de este documento se midieron sobre el **equivalente C++**, antes de ese puente; no se han vuelto a medir método por método.
- **PSO inutilizable en vez de fallo:** si el convertidor rechaza un shader, el pipeline no se puede construir, o el guardián de compilación recuerda una caída o un tiempo agotado de un arranque anterior (`<cache>/d3d12_guard/`), `Create*PipelineState` devuelve `S_OK` con un PSO marcado inutilizable y su razón (p. ej. `crashed compiler (remembered)`); sus draws y dispatches se descartan y se cuentan por razón (`D3D12DropCounter`). `MACKY_D3D12_STRICT_PSO=1` vuelve al `E_NOTIMPL` para depurar.
- **Direct3D 5–7 y Direct3D 8 son 0 %**: no existe ninguna interfaz. DirectDraw 2D no sirve a un juego 3D de DX6/7 aunque sus superficies sean reales.
- El porcentaje de D3D12 está inflado por las interfaces pequeñas completas (`CommandAllocator`, `Fence`, `DescriptorHeap`) y deprimido por las extensiones 1..10 de Device/CommandList, que ningún juego conocido necesita enteras. Mejor lectura: lo que falta de la interfaz **base** (sección 7.1 a 7.3).

### Lo que falta por juego

| Juego | API | Qué falta (más allá de lo ya real) |
|---|---|---|
| `sims1-mac` (Sims 1) | DirectDraw 2D, posiblemente D3D6/7 (su `docs/analisis.md` aún no llena la fila de API: **por confirmar**) | 2D: `GetDC`/`ReleaseDC` (GDI sobre superficies), `GetSurfaceFromDC`, `IDirectDrawGammaControl`, FOURCC/DXTn en `CreateSurface` y `GetFourCCCodes`, `Lock` con `DDLOCK_*` y `DDERR_SURFACELOST`, `Blt` con ROP y efectos `DDBLTFX`, clipper de solo HWND. Si usa Direct3D: toda la sección 4 (0 %). |
| `tarzan-mac` (Tarzan, DX6) | DirectDraw + Direct3D 6 (`glide2x.dll` falla a propósito para forzar la ruta DDraw/D3D6) | Lo anterior más el camino D3D6 completo: `QueryInterface` a `IDirect3D3`, `CreateDevice` (exige superficie `DDSCAPS_3DDEVICE` sin z-buffer y paleta si es P8), `IDirect3DDevice3` (escena, `DrawPrimitive`/`DrawIndexedPrimitive` y versiones VB, estados de render y de etapa de textura, `EnumTextureFormats`, `GetCaps`), `IDirect3DViewport3`, `IDirect3DMaterial3`, texturas por `QueryInterface` de superficie a `IDirect3DTexture2`, z-buffer adjunto. Lista mínima inferida de lo que exige D3D6; **por confirmar** contra `TARZAN.EXE`. |
| `aomretold-mac` (AoM Retold) | D3D12 + DXGI (x64), importa también `d3d11.dll!D3D11CreateDevice` y `d3dcompiler_47.dll!D3DCompile` | Puente COM x64 de `dxgi.dll`/`d3d12.dll` (en main desde `a03886d`; falta lo que sigue); `CreateRootSignature` y todo `SetGraphicsRoot*`/`SetDescriptorHeaps`/tablas; vistas CBV/SRV/UAV y `CreateSampler`; `CopyDescriptors*`; `CreateGraphicsPipelineState` desde DXIL (hoy solo MSL) y `CreateComputePipelineState` + `Dispatch`; `CopyTextureRegion`/`CopyResource`/`ResolveSubresource`; `CreateHeap`/`CreatePlacedResource`; `CheckFeatureSupport`; `ExecuteIndirect`/`CreateCommandSignature`; queries; `IDXGIFactory1..7`, `IDXGIAdapter1..4`, `IDXGIOutput`, `IDXGISwapChain1..4` (frame latency, `SetFullscreenState`, `ResizeTarget`); ordinales 101/102 de `d3d12.dll` por confirmar. |
| `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac` | D3D9 | Ver [d3d9-brechas.md](d3d9-brechas.md). |
| `pop-trilogy-mac` | D3D9 (y quizá D3D8 en *Sands of Time*: **por confirmar**) | D3D9: [d3d9-brechas.md](d3d9-brechas.md). D3D8: toda la sección 5 (0 %) si algún título la pide. |


## 3. DirectDraw 1–7

Nuestro lado: un solo constructor de tablas por interfaz (`DirectDrawSlots`, `SurfaceSlots`, `PaletteSlots`, `ClipperSlots` en `src/x86_recomp/x86_ddraw.cpp`); las versiones solo añaden ranuras al final, así que el estado de un método vale para todas las versiones donde existe. Wine implementa cada versión como un hilo delgado hacia la de versión mayor (por ejemplo `ddraw_surface1_Flip` atiende a todas). `IDirectDraw3` no se implementa ni en Wine ni en nuestro lado.

### 3.1 IDirectDraw / 2 / 4 / 7

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | 1,2,4,7 | parcial `x86_ddraw.cpp:791` | `ddraw7_QueryInterface` (`dlls/ddraw/ddraw.c:133`) | solo IIDs de IDirectDraw 1/2/4/7 e IUnknown; IDirect3D/2/3/7 devuelve E_NOINTERFACE (`:799`) |
| `AddRef` | 1,2,4,7 | real `x86_ddraw.cpp:801` | `ddraw7_AddRef` (`dlls/ddraw/ddraw.c:289`) |  |
| `Release` | 1,2,4,7 | real `x86_ddraw.cpp:802` | `ddraw7_Release` (`dlls/ddraw/ddraw.c:455`) → `ddraw_destroy` |  |
| `Compact` | 1,2,4,7 | stub (OK sin efecto) `x86_ddraw.cpp:803` | `ddraw7_Compact` (`dlls/ddraw/ddraw.c:1650`) (trivial) | DD_OK |
| `CreateClipper` | 1,2,4,7 | real `x86_ddraw.cpp:804` | `ddraw7_CreateClipper` (`dlls/ddraw/ddraw.c:3527`) |  |
| `CreatePalette` | 1,2,4,7 | real `x86_ddraw.cpp:805` | `ddraw7_CreatePalette` (`dlls/ddraw/ddraw.c:3586`) → `ddraw_palette_init` |  |
| `CreateSurface` | 1,2,4,7 | parcial `x86_ddraw.cpp:806` | `ddraw7_CreateSurface` (`dlls/ddraw/ddraw.c:2873`) → `ddraw_surface_create` | sin FOURCC/DXTn (`:534`), sin superficies 3D (textura, z-buffer reales); no exige nivel cooperativo (Wine: DDERR_NOCOOPERATIVELEVELSET) ni rechaza front/back explícitos (DDERR_INVALIDCAPS) |
| `DuplicateSurface` | 1,2,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:807` | `ddraw7_DuplicateSurface` (`dlls/ddraw/ddraw.c:3709`) **stub en Wine** | DDERR_UNSUPPORTED |
| `EnumDisplayModes` | 1,2,4,7 | real `x86_ddraw.cpp:808` | `ddraw7_EnumDisplayModes` (`dlls/ddraw/ddraw.c:2466`) → `wined3d_output_get_mode` | modos virtuales fijos |
| `EnumSurfaces` | 1,2,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:834` | `ddraw7_EnumSurfaces` (`dlls/ddraw/ddraw.c:3321`) → `ddraw7_CreateSurface`, `wined3d_output_get_display_mode` | DDERR_UNSUPPORTED |
| `FlipToGDISurface` | 1,2,4,7 | stub (OK sin efecto) `x86_ddraw.cpp:835` | `ddraw7_FlipToGDISurface` (`dlls/ddraw/ddraw.c:2135`) | DD_OK |
| `GetCaps` | 1,2,4,7 | parcial `x86_ddraw.cpp:836` | `ddraw7_GetCaps` (`dlls/ddraw/ddraw.c:1524`) → `wined3d_device_get_device_caps` | DDCAPS fijas (`:751`) |
| `GetDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:842` | `ddraw7_GetDisplayMode` (`dlls/ddraw/ddraw.c:1698`) → `wined3d_output_get_display_mode` |  |
| `GetFourCCCodes` | 1,2,4,7 | parcial `x86_ddraw.cpp:849` | `ddraw7_GetFourCCCodes` (`dlls/ddraw/ddraw.c:1790`) → `wined3d_output_get_display_mode`, `wined3d_check_device_format` | devuelve 0 códigos |
| `GetGDISurface` | 1,2,4,7 | real `x86_ddraw.cpp:854` | `ddraw7_GetGDISurface` (`dlls/ddraw/ddraw.c:2340`) → `wined3d_texture_get_sub_resource_parent` |  |
| `GetMonitorFrequency` | 1,2,4,7 | real `x86_ddraw.cpp:862` | `ddraw7_GetMonitorFrequency` (`dlls/ddraw/ddraw.c:1858`) → `wined3d_output_get_display_mode` |  |
| `GetScanLine` | 1,2,4,7 | real `x86_ddraw.cpp:867` | `ddraw7_GetScanLine` (`dlls/ddraw/ddraw.c:2256`) → `wined3d_output_get_raster_status` | reloj virtual VGA 60 Hz |
| `GetVerticalBlankStatus` | 1,2,4,7 | real `x86_ddraw.cpp:874` | `ddraw7_GetVerticalBlankStatus` (`dlls/ddraw/ddraw.c:1907`) → `wined3d_output_get_raster_status` |  |
| `Initialize` | 1,2,4,7 | real `x86_ddraw.cpp:880` | `ddraw7_Initialize` (`dlls/ddraw/ddraw.c:2070`) | DDERR_ALREADYINITIALIZED, como un objeto de DirectDrawCreate |
| `RestoreDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:881` | `ddraw7_RestoreDisplayMode` (`dlls/ddraw/ddraw.c:681`) → `wined3d_restore_display_modes`, `wined3d_output_get_display_mode` |  |
| `SetCooperativeLevel` | 1,2,4,7 | parcial `x86_ddraw.cpp:882` | `ddraw7_SetCooperativeLevel` (`dlls/ddraw/ddraw.c:1025`) → `ddraw_set_cooperative_level` | guarda hwnd y flags; valida EXCLUSIVE+FULLSCREEN; no exige uno de SETFOCUSWINDOW/NORMAL/EXCLUSIVE, ni valida CREATEDEVICEWINDOW/SETFOCUSWINDOW; sin efecto sobre ventana |
| `SetDisplayMode` | 1,2,4,7 | real `x86_ddraw.cpp:891` | `ddraw7_SetDisplayMode` (`dlls/ddraw/ddraw.c:1087`) → `wined3d_output_set_display_mode`, `wined3d_swapchain_resize_buffers` | modo virtual (cualquier tamaño a 8/16/24/32 bpp) |
| `WaitForVerticalBlank` | 1,2,4,7 | parcial `x86_ddraw.cpp:903` | `ddraw7_WaitForVerticalBlank` (`dlls/ddraw/ddraw.c:2209`) **stub en Wine** | bloquea hasta el vblank del reloj virtual (Wine es un stub que no espera); BLOCKBEGINEVENT devuelve DDERR_UNSUPPORTED |
| `GetAvailableVidMem` | 2,4,7 | parcial `x86_ddraw.cpp:909` | `ddraw7_GetAvailableVidMem` (`dlls/ddraw/ddraw.c:1974`) → `wined3d_output_get_display_mode`, `wined3d_calculate_format_pitch` | total reportado fijo (`kMax32BitReportedVramBytes`) |
| `GetSurfaceFromDC` | 4,7 | stub (HRESULT de error) `x86_ddraw.cpp:920` | `ddraw7_GetSurfaceFromDC` (`dlls/ddraw/ddraw.c:2746`) | DDERR_NOTFOUND (no hay GetDC) |
| `RestoreAllSurfaces` | 4,7 | real `x86_ddraw.cpp:925` | `ddraw7_RestoreAllSurfaces` (`dlls/ddraw/ddraw.c:2815`) | nada se pierde nunca |
| `TestCooperativeLevel` | 4,7 | real `x86_ddraw.cpp:926` | `ddraw7_TestCooperativeLevel` (`dlls/ddraw/ddraw.c:2308`) | siempre DD_OK (Metal no pierde recursos) |
| `GetDeviceIdentifier` | 4,7 | real `x86_ddraw.cpp:927` | `ddraw7_GetDeviceIdentifier` (`dlls/ddraw/ddraw.c:2672`) → `wined3d_adapter_get_identifier` |  |
| `StartModeTest` | 7 | stub (HRESULT de error) `x86_ddraw.cpp:929` | `ddraw7_StartModeTest` (`dlls/ddraw/ddraw.c:2854`) **stub en Wine** | DDERR_UNSUPPORTED |
| `EvaluateMode` | 7 | stub (HRESULT de error) `x86_ddraw.cpp:930` | `ddraw7_EvaluateMode` (`dlls/ddraw/ddraw.c:2648`) **stub en Wine** | DDERR_UNSUPPORTED |

### 3.2 IDirectDrawSurface / 2 / 3 / 4 / 7

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:939` | `ddraw_surface7_QueryInterface` (`dlls/ddraw/surface.c:228`) → `d3d_device_create` | solo IIDs de superficie; IDirect3DTexture/2, IDirectDrawGammaControl, IDirectDrawColorControl y IDirect3DDevice devuelven E_NOINTERFACE (`:947`) |
| `AddRef` | 1,2,3,4,7 | real `x86_ddraw.cpp:949` | `ddraw_surface7_AddRef` (`dlls/ddraw/surface.c:436`) → `ddraw_surface_add_iface` |  |
| `Release` | 1,2,3,4,7 | real `x86_ddraw.cpp:950` | `ddraw_surface7_Release` (`dlls/ddraw/surface.c:720`) → `ddraw_surface_release_iface` |  |
| `AddAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:951` | `ddraw_surface7_AddAttachedSurface` (`dlls/ddraw/surface.c:2129`) → `ddraw_surface_attach_surface` |  |
| `AddOverlayDirtyRect` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:958` | `ddraw_surface7_AddOverlayDirtyRect` (`dlls/ddraw/surface.c:2453`) (trivial) | no hay overlays (`not_overlay`) |
| `Blt` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:959` | `ddraw_surface7_Blt` (`dlls/ddraw/surface.c:1927`) → `ddraw_surface1_Blt` | ROP distintas de SRCCOPY/BLACKNESS/WHITENESS fallan (`:632`); sin efectos DDBLTFX (rotación, espejo parcial: por confirmar) |
| `BltBatch` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:960` | `ddraw_surface7_BltBatch` (`dlls/ddraw/surface.c:3075`) (trivial) | DDERR_UNSUPPORTED (DirectDraw nunca lo implementó) |
| `BltFast` | 1,2,3,4,7 | real `x86_ddraw.cpp:961` | `ddraw_surface7_BltFast` (`dlls/ddraw/surface.c:4563`) → `ddraw_surface_update_frontbuffer`, `wined3d_device_context_blt` |  |
| `DeleteAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:962` | `ddraw_surface7_DeleteAttachedSurface` (`dlls/ddraw/surface.c:2386`) → `ddraw_surface_delete_attached_surface` |  |
| `EnumAttachedSurfaces` | 1,2,3,4,7 | real `x86_ddraw.cpp:977` | `ddraw_surface7_EnumAttachedSurfaces` (`dlls/ddraw/surface.c:3133`) → `ddraw_surface7_AddRef` |  |
| `EnumOverlayZOrders` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1001` | `ddraw_surface7_EnumOverlayZOrders` (`dlls/ddraw/surface.c:3293`) **stub en Wine** | no hay overlays |
| `Flip` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:1002` | `ddraw_surface7_Flip` (`dlls/ddraw/surface.c:1523`) → `ddraw_surface1_Flip` | rota la memoria de la cadena y presenta en el vblank virtual; no devuelve DDERR_NOEXCLUSIVEMODE ni DDERR_SURFACELOST |
| `GetAttachedSurface` | 1,2,3,4,7 | real `x86_ddraw.cpp:1032` | `ddraw_surface7_GetAttachedSurface` (`dlls/ddraw/surface.c:855`) → `ddraw_surface_is_lost`, `ddraw_surface7_AddRef` |  |
| `GetBltStatus` | 1,2,3,4,7 | real `x86_ddraw.cpp:1046` | `ddraw_surface7_GetBltStatus` (`dlls/ddraw/surface.c:3370`) | blits síncronos |
| `GetCaps` | 1,2,3,4,7 | real `x86_ddraw.cpp:1047` | `ddraw_surface7_GetCaps` (`dlls/ddraw/surface.c:2683`) |  |
| `GetClipper` | 1,2,3,4,7 | real `x86_ddraw.cpp:1054` | `ddraw_surface7_GetClipper` (`dlls/ddraw/surface.c:4682`) → `ddraw_clipper_is_valid` |  |
| `GetColorKey` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:1062` | `ddraw_surface7_GetColorKey` (`dlls/ddraw/surface.c:3435`) | solo SRCBLT/DESTBLT; overlay: DDERR_NOCOLORKEY |
| `GetDC` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1077` | `ddraw_surface7_GetDC` (`dlls/ddraw/surface.c:2509`) → `ddraw_surface_update_frontbuffer`, `wined3d_texture_get_dc` | DDERR_UNSUPPORTED: pendiente GDI sobre superficies (ver docs/ddraw-referentes.md) |
| `GetFlipStatus` | 1,2,3,4,7 | real `x86_ddraw.cpp:1081` | `ddraw_surface7_GetFlipStatus` (`dlls/ddraw/surface.c:3539`) | los flips terminan al instante |
| `GetOverlayPosition` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1082` | `ddraw_surface7_GetOverlayPosition` (`dlls/ddraw/surface.c:3604`) → `wined3d_texture_get_overlay_position` | no hay overlays |
| `GetPalette` | 1,2,3,4,7 | real `x86_ddraw.cpp:1083` | `ddraw_surface7_GetPalette` (`dlls/ddraw/surface.c:5170`) → `ddraw_surface_is_lost` |  |
| `GetPixelFormat` | 1,2,3,4,7 | real `x86_ddraw.cpp:1091` | `ddraw_surface7_GetPixelFormat` (`dlls/ddraw/surface.c:3669`) |  |
| `GetSurfaceDesc` | 1,2,3,4,7 | real `x86_ddraw.cpp:1097` | `ddraw_surface7_GetSurfaceDesc` (`dlls/ddraw/surface.c:3736`) |  |
| `Initialize` | 1,2,3,4,7 | real `x86_ddraw.cpp:1102` | `ddraw_surface7_Initialize` (`dlls/ddraw/surface.c:3826`) (trivial) | DDERR_ALREADYINITIALIZED |
| `IsLost` | 1,2,3,4,7 | real `x86_ddraw.cpp:1103` | `ddraw_surface7_IsLost` (`dlls/ddraw/surface.c:3914`) → `ddraw_surface_is_lost` | nunca se pierde |
| `Lock` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:1104` | `ddraw_surface7_Lock` (`dlls/ddraw/surface.c:1196`) → `ddraw_surface_is_lost` | ignora DDLOCK_*; sin DDERR_SURFACELOST ni espera; puntero estable en memoria guest |
| `ReleaseDC` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1118` | `ddraw_surface7_ReleaseDC` (`dlls/ddraw/surface.c:2609`) → `wined3d_texture_release_dc`, `ddraw_surface_get_default_texture` | DDERR_UNSUPPORTED (con GetDC) |
| `Restore` | 1,2,3,4,7 | real `x86_ddraw.cpp:1119` | `ddraw_surface7_Restore` (`dlls/ddraw/surface.c:3969`) → `wined3d_swapchain_get_display_mode`, `wined3d_texture_get_sub_resource_desc` |  |
| `SetClipper` | 1,2,3,4,7 | real `x86_ddraw.cpp:1120` | `ddraw_surface7_SetClipper` (`dlls/ddraw/surface.c:4755`) → `ddraw_clipper_is_valid`, `wined3d_swapchain_set_window` |  |
| `SetColorKey` | 1,2,3,4,7 | parcial `x86_ddraw.cpp:1131` | `ddraw_surface7_SetColorKey` (`dlls/ddraw/surface.c:5320`) → `ddraw_surface_set_color_key` | solo SRCBLT/DESTBLT; overlay: error |
| `SetOverlayPosition` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1143` | `ddraw_surface7_SetOverlayPosition` (`dlls/ddraw/surface.c:4082`) → `wined3d_texture_set_overlay_position` | no hay overlays |
| `SetPalette` | 1,2,3,4,7 | real `x86_ddraw.cpp:1144` | `ddraw_surface7_SetPalette` (`dlls/ddraw/surface.c:5368`) → `ddraw_surface_is_lost`, `ddraw_surface_set_palette` |  |
| `Unlock` | 1,2,3,4,7 | real `x86_ddraw.cpp:1156` | `ddraw_surface7_Unlock` (`dlls/ddraw/surface.c:1314`) → `ddraw_surface1_Unlock` | presenta si es la primaria |
| `UpdateOverlay` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1165` | `ddraw_surface7_UpdateOverlay` (`dlls/ddraw/surface.c:4148`) → `wined3d_texture_update_overlay` | no hay overlays |
| `UpdateOverlayDisplay` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1166` | `ddraw_surface7_UpdateOverlayDisplay` (`dlls/ddraw/surface.c:4239`) (trivial) | no hay overlays |
| `UpdateOverlayZOrder` | 1,2,3,4,7 | stub (HRESULT de error) `x86_ddraw.cpp:1167` | `ddraw_surface7_UpdateOverlayZOrder` (`dlls/ddraw/surface.c:4295`) | no hay overlays |
| `GetDDInterface` | 2,3,4,7 | real `x86_ddraw.cpp:1169` | `ddraw_surface7_GetDDInterface` (`dlls/ddraw/surface.c:4376`) |  |
| `PageLock` | 2,3,4,7 | stub (OK sin efecto) `x86_ddraw.cpp:1177` | `ddraw_surface7_PageLock` (`dlls/ddraw/surface.c:2982`) (trivial) | DD_OK |
| `PageUnlock` | 2,3,4,7 | stub (OK sin efecto) `x86_ddraw.cpp:1178` | `ddraw_surface7_PageUnlock` (`dlls/ddraw/surface.c:3029`) (trivial) | DD_OK |
| `SetSurfaceDesc` | 3,4,7 | parcial `x86_ddraw.cpp:1181` | `ddraw_surface7_SetSurfaceDesc` (`dlls/ddraw/surface.c:4878`) → `wined3d_texture_update_desc`, `wined3d_texture_get_parent` | acepta lpSurface (memoria del juego); resto de campos: por confirmar |
| `SetPrivateData` | 4,7 | real `x86_ddraw.cpp:1203` | `ddraw_surface7_SetPrivateData` (`dlls/ddraw/surface.c:2829`) |  |
| `GetPrivateData` | 4,7 | real `x86_ddraw.cpp:1212` | `ddraw_surface7_GetPrivateData` (`dlls/ddraw/surface.c:2876`) → `wined3d_private_store_get_private_data` |  |
| `FreePrivateData` | 4,7 | real `x86_ddraw.cpp:1225` | `ddraw_surface7_FreePrivateData` (`dlls/ddraw/surface.c:2940`) → `wined3d_private_store_get_private_data`, `wined3d_private_store_free_private_data` |  |
| `GetUniquenessValue` | 4,7 | real `x86_ddraw.cpp:1231` | `ddraw_surface7_GetUniquenessValue` (`dlls/ddraw/surface.c:4452`) (trivial) |  |
| `ChangeUniquenessValue` | 4,7 | real `x86_ddraw.cpp:1237` | `ddraw_surface7_ChangeUniquenessValue` (`dlls/ddraw/surface.c:4436`) (trivial) |  |
| `SetPriority` | 7 | stub (OK sin efecto) `x86_ddraw.cpp:1261` | `ddraw_surface7_SetPriority` (`dlls/ddraw/surface.c:2751`) → `wined3d_texture_get_resource`, `wined3d_resource_set_priority` | guarda el valor; sin gestor de recursos |
| `GetPriority` | 7 | stub (OK sin efecto) `x86_ddraw.cpp:1262` | `ddraw_surface7_GetPriority` (`dlls/ddraw/surface.c:2782`) → `wined3d_texture_get_resource`, `wined3d_resource_get_priority` | devuelve lo guardado |
| `SetLOD` | 7 | stub (OK sin efecto) `x86_ddraw.cpp:1263` | `ddraw_surface7_SetLOD` (`dlls/ddraw/surface.c:4483`) → `wined3d_texture_set_lod`, `wined3d_stateblock_texture_changed` | guarda el valor; sin textura que lo use |
| `GetLOD` | 7 | stub (OK sin efecto) `x86_ddraw.cpp:1264` | `ddraw_surface7_GetLOD` (`dlls/ddraw/surface.c:4525`) → `wined3d_texture_get_lod` | devuelve lo guardado |

### 3.3 IDirectDrawPalette

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Palette | real `x86_ddraw.cpp:1272` | `ddraw_palette_QueryInterface` (`dlls/ddraw/palette.c:37`) |  |
| `AddRef` | Palette | real `x86_ddraw.cpp:1281` | `ddraw_palette_AddRef` (`dlls/ddraw/palette.c:64`) |  |
| `Release` | Palette | real `x86_ddraw.cpp:1282` | `ddraw_palette_Release` (`dlls/ddraw/palette.c:83`) → `wined3d_palette_decref` |  |
| `GetCaps` | Palette | real `x86_ddraw.cpp:1283` | `ddraw_palette_GetCaps` (`dlls/ddraw/palette.c:130`) |  |
| `GetEntries` | Palette | real `x86_ddraw.cpp:1289` | `ddraw_palette_GetEntries` (`dlls/ddraw/palette.c:199`) → `wined3d_palette_get_entries` |  |
| `Initialize` | Palette | real `x86_ddraw.cpp:1299` | `ddraw_palette_Initialize` (`dlls/ddraw/palette.c:121`) (trivial) | DDERR_ALREADYINITIALIZED |
| `SetEntries` | Palette | real `x86_ddraw.cpp:1300` | `ddraw_palette_SetEntries` (`dlls/ddraw/palette.c:160`) → `wined3d_palette_set_entries`, `ddraw_surface_update_frontbuffer` | actualiza la paleta viva del presentador sin re-subir píxeles |

### 3.4 IDirectDrawClipper

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Clipper | real `x86_ddraw.cpp:1313` | `ddraw_clipper_QueryInterface` (`dlls/ddraw/clipper.c:54`) → `ddraw_clipper_is_valid` |  |
| `AddRef` | Clipper | real `x86_ddraw.cpp:1322` | `ddraw_clipper_AddRef` (`dlls/ddraw/clipper.c:77`) → `ddraw_clipper_is_valid` |  |
| `Release` | Clipper | real `x86_ddraw.cpp:1323` | `ddraw_clipper_Release` (`dlls/ddraw/clipper.c:93`) → `ddraw_clipper_is_valid` |  |
| `GetClipList` | Clipper | parcial `x86_ddraw.cpp:1324` | `ddraw_clipper_GetClipList` (`dlls/ddraw/clipper.c:198`) → `ddraw_clipper_is_valid` | un clipper solo con HWND no devuelve la región visible de la ventana (PENDING `:1327`) |
| `GetHWnd` | Clipper | real `x86_ddraw.cpp:1358` | `ddraw_clipper_GetHWnd` (`dlls/ddraw/clipper.c:314`) → `ddraw_clipper_is_valid` |  |
| `Initialize` | Clipper | real `x86_ddraw.cpp:1364` | `ddraw_clipper_Initialize` (`dlls/ddraw/clipper.c:330`) → `ddraw_clipper_is_valid` | DDERR_ALREADYINITIALIZED |
| `IsClipListChanged` | Clipper | stub (OK sin efecto) `x86_ddraw.cpp:1365` | `ddraw_clipper_IsClipListChanged` (`dlls/ddraw/clipper.c:353`) → `ddraw_clipper_is_valid` **stub en Wine** | por confirmar: siempre "sin cambios" |
| `SetClipList` | Clipper | real `x86_ddraw.cpp:1370` | `ddraw_clipper_SetClipList` (`dlls/ddraw/clipper.c:281`) → `ddraw_clipper_is_valid` |  |
| `SetHWnd` | Clipper | parcial `x86_ddraw.cpp:1384` | `ddraw_clipper_SetHWnd` (`dlls/ddraw/clipper.c:121`) → `ddraw_clipper_is_valid` | guarda el HWND; no deriva la lista de recorte de la ventana |

### 3.5 IDirectDrawGammaControl

No existe en nuestro lado (la QI de superficie no lo reconoce). Lo usan los juegos para fundidos de gamma; por confirmar si Sims 1 o Tarzan lo piden. `IDirectDrawColorControl` tampoco existe (Wine tampoco lo implementa).

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | GammaControl | no existe  | `ddraw_gamma_control_QueryInterface` (`dlls/ddraw/surface.c:382`) → `ddraw_surface7_QueryInterface` |  |
| `AddRef` | GammaControl | no existe  | `ddraw_gamma_control_AddRef` (`dlls/ddraw/surface.c:511`) → `ddraw_surface_add_iface` |  |
| `Release` | GammaControl | no existe  | `ddraw_gamma_control_Release` (`dlls/ddraw/surface.c:795`) → `ddraw_surface_release_iface` |  |
| `GetGammaRamp` | GammaControl | no existe  | `ddraw_gamma_control_GetGammaRamp` (`dlls/ddraw/surface.c:5459`) → `wined3d_device_get_gamma_ramp` |  |
| `SetGammaRamp` | GammaControl | no existe  | `ddraw_gamma_control_SetGammaRamp` (`dlls/ddraw/surface.c:5501`) → `wined3d_device_set_gamma_ramp` |  |

## 4. Direct3D 5–7 (immediate mode sobre DirectDraw)

No existe nada de Direct3D inmediato: `IDirectDraw::QueryInterface` devuelve `E_NOINTERFACE` para `IDirect3D/2/3/7` (`src/x86_recomp/x86_ddraw.cpp:799`) y la de superficie lo mismo para `IDirect3DTexture/2` y `IDirect3DDevice` (`:947`). Cada tabla lista los métodos que habría que cubrir. Versión del juego: D3D5 = IDirect3D2/Device2, D3D6 = IDirect3D3/Device3, D3D7 = IDirect3D7/Device7; `IDirect3D`/`Device` (1) son DX3.

### 4.1 IDirect3D / 2 / 3 / 7

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,7 | no existe  | `d3d7_QueryInterface` (`dlls/ddraw/ddraw.c:235`) → `ddraw7_QueryInterface` |  |
| `AddRef` | 1,2,3,7 | no existe  | `d3d7_AddRef` (`dlls/ddraw/ddraw.c:337`) → `ddraw7_AddRef` |  |
| `Release` | 1,2,3,7 | no existe  | `d3d7_Release` (`dlls/ddraw/ddraw.c:507`) → `ddraw7_Release` |  |
| `Initialize` | 1 | no existe  | `d3d1_Initialize` (`dlls/ddraw/ddraw.c:2115`) (trivial) |  |
| `EnumDevices` | 1,2,3,7 | no existe  | `d3d7_EnumDevices` (`dlls/ddraw/ddraw.c:3806`) → `ddraw_get_d3dcaps` |  |
| `CreateLight` | 1,2,3 | no existe  | `d3d3_CreateLight` (`dlls/ddraw/ddraw.c:4025`) → `d3d_light_init` |  |
| `CreateMaterial` | 1,2,3 | no existe  | `d3d3_CreateMaterial` (`dlls/ddraw/ddraw.c:4088`) → `d3d_material_create` |  |
| `CreateViewport` | 1,2,3 | no existe  | `d3d3_CreateViewport` (`dlls/ddraw/ddraw.c:4173`) → `d3d_viewport_init` |  |
| `FindDevice` | 1,2,3 | no existe  | `d3d3_FindDevice` (`dlls/ddraw/ddraw.c:4328`) → `ddraw_find_device` |  |
| `CreateDevice` | 2,3,7 | no existe  | `d3d7_CreateDevice` (`dlls/ddraw/ddraw.c:4397`) → `d3d_device_create` |  |
| `CreateVertexBuffer` | 3,7 | no existe  | `d3d7_CreateVertexBuffer` (`dlls/ddraw/ddraw.c:4496`) → `d3d_vertex_buffer_create` |  |
| `EnumZBufferFormats` | 3,7 | no existe  | `d3d7_EnumZBufferFormats` (`dlls/ddraw/ddraw.c:4564`) → `wined3d_output_get_display_mode`, `wined3d_check_device_format` |  |
| `EvictManagedTextures` | 3,7 | no existe  | `d3d7_EvictManagedTextures` (`dlls/ddraw/ddraw.c:4701`) → `wined3d_device_evict_managed_resources` |  |

### 4.2 IDirect3DDevice / 2 / 3 / 7

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | 1,2,3,7 | no existe  | `d3d_device7_QueryInterface` (`dlls/ddraw/device.c:178`) |  |
| `AddRef` | 1,2,3,7 | no existe  | `d3d_device7_AddRef` (`dlls/ddraw/device.c:224`) |  |
| `Release` | 1,2,3,7 | no existe  | `d3d_device7_Release` (`dlls/ddraw/device.c:356`) |  |
| `Initialize` | 1 | no existe  | `d3d_device1_Initialize` (`dlls/ddraw/device.c:410`) (trivial) |  |
| `GetCaps` | 1,2,3,7 | no existe  | `d3d_device7_GetCaps_FPUSetup` (`dlls/ddraw/device.c:437`) → `d3d_device7_GetCaps` |  |
| `SwapTextureHandles` | 1,2 | no existe  | `d3d_device2_SwapTextureHandles` (`dlls/ddraw/device.c:564`) |  |
| `CreateExecuteBuffer` | 1 | no existe  | `d3d_device1_CreateExecuteBuffer` (`dlls/ddraw/device.c:684`) → `d3d_execute_buffer_init` |  |
| `GetStats` | 1,2,3 | no existe  | `d3d_device3_GetStats` (`dlls/ddraw/device.c:629`) **stub en Wine** |  |
| `Execute` | 1 | no existe  | `d3d_device1_Execute` (`dlls/ddraw/device.c:734`) → `d3d_execute_buffer_execute` |  |
| `AddViewport` | 1,2,3 | no existe  | `d3d_device3_AddViewport` (`dlls/ddraw/device.c:776`) |  |
| `DeleteViewport` | 1,2,3 | no existe  | `d3d_device3_DeleteViewport` (`dlls/ddraw/device.c:834`) |  |
| `NextViewport` | 1,2,3 | no existe  | `d3d_device3_NextViewport` (`dlls/ddraw/device.c:915`) |  |
| `Pick` | 1 | no existe  | `d3d_device1_Pick` (`dlls/ddraw/device.c:1023`) **stub en Wine** |  |
| `GetPickRecords` | 1 | no existe  | `d3d_device1_GetPickRecords` (`dlls/ddraw/device.c:1048`) **stub en Wine** |  |
| `EnumTextureFormats` | 1,2,3,7 | no existe  | `d3d_device7_EnumTextureFormats_FPUSetup` (`dlls/ddraw/device.c:1178`) → `d3d_device7_EnumTextureFormats` |  |
| `CreateMatrix` | 1 | no existe  | `d3d_device1_CreateMatrix` (`dlls/ddraw/device.c:1313`) → `ddraw_allocate_handle` |  |
| `SetMatrix` | 1 | no existe  | `d3d_device1_SetMatrix` (`dlls/ddraw/device.c:1367`) → `ddraw_get_object`, `wined3d_stateblock_set_transform` |  |
| `GetMatrix` | 1 | no existe  | `d3d_device1_GetMatrix` (`dlls/ddraw/device.c:1426`) → `ddraw_get_object` |  |
| `DeleteMatrix` | 1 | no existe  | `d3d_device1_DeleteMatrix` (`dlls/ddraw/device.c:1467`) → `ddraw_free_handle` |  |
| `BeginScene` | 1,2,3,7 | no existe  | `d3d_device7_BeginScene_FPUSetup` (`dlls/ddraw/device.c:1519`) → `d3d_device7_BeginScene` |  |
| `EndScene` | 1,2,3,7 | no existe  | `d3d_device7_EndScene_FPUSetup` (`dlls/ddraw/device.c:1592`) → `d3d_device7_EndScene` |  |
| `GetDirect3D` | 1,2,3,7 | no existe  | `d3d_device7_GetDirect3D` (`dlls/ddraw/device.c:1650`) |  |
| `SetCurrentViewport` | 2,3 | no existe  | `d3d_device3_SetCurrentViewport` (`dlls/ddraw/device.c:1730`) |  |
| `GetCurrentViewport` | 2,3 | no existe  | `d3d_device3_GetCurrentViewport` (`dlls/ddraw/device.c:1798`) |  |
| `SetRenderTarget` | 2,3,7 | no existe  | `d3d_device7_SetRenderTarget_FPUSetup` (`dlls/ddraw/device.c:1915`) → `d3d_device7_SetRenderTarget` |  |
| `GetRenderTarget` | 2,3,7 | no existe  | `d3d_device7_GetRenderTarget` (`dlls/ddraw/device.c:2058`) |  |
| `Begin` | 2,3 | no existe  | `d3d_device3_Begin` (`dlls/ddraw/device.c:2135`) |  |
| `BeginIndexed` | 2,3 | no existe  | `d3d_device3_BeginIndexed` (`dlls/ddraw/device.c:2195`) **stub en Wine** |  |
| `Vertex` | 2,3 | no existe  | `d3d_device3_Vertex` (`dlls/ddraw/device.c:2247`) |  |
| `Index` | 2,3 | no existe  | `d3d_device3_Index` (`dlls/ddraw/device.c:2299`) **stub en Wine** |  |
| `End` | 2,3 | no existe  | `d3d_device3_End` (`dlls/ddraw/device.c:3745`) → `d3d_device3_DrawPrimitive` |  |
| `GetRenderState` | 2,3,7 | no existe  | `d3d_device7_GetRenderState_FPUSetup` (`dlls/ddraw/device.c:2454`) → `d3d_device7_GetRenderState` |  |
| `SetRenderState` | 2,3,7 | no existe  | `d3d_device7_SetRenderState_FPUSetup` (`dlls/ddraw/device.c:2678`) → `d3d_device7_SetRenderState` |  |
| `GetLightState` | 2,3 | no existe  | `d3d_device3_GetLightState` (`dlls/ddraw/device.c:3034`) |  |
| `SetLightState` | 2,3 | no existe  | `d3d_device3_SetLightState` (`dlls/ddraw/device.c:2918`) → `ddraw_get_object` |  |
| `SetTransform` | 2,3,7 | no existe  | `d3d_device7_SetTransform_FPUSetup` (`dlls/ddraw/device.c:3147`) → `d3d_device7_SetTransform` |  |
| `GetTransform` | 2,3,7 | no existe  | `d3d_device7_GetTransform_FPUSetup` (`dlls/ddraw/device.c:3236`) → `d3d_device7_GetTransform` |  |
| `MultiplyTransform` | 2,3,7 | no existe  | `d3d_device7_MultiplyTransform_FPUSetup` (`dlls/ddraw/device.c:3319`) → `d3d_device7_MultiplyTransform` |  |
| `DrawPrimitive` | 2,3,7 | no existe  | `d3d_device7_DrawPrimitive_FPUSetup` (`dlls/ddraw/device.c:3510`) → `d3d_device7_DrawPrimitive` |  |
| `DrawIndexedPrimitive` | 2,3,7 | no existe  | `d3d_device7_DrawIndexedPrimitive_FPUSetup` (`dlls/ddraw/device.c:3663`) → `d3d_device7_DrawIndexedPrimitive` |  |
| `SetClipStatus` | 2,3,7 | no existe  | `d3d_device7_SetClipStatus` (`dlls/ddraw/device.c:3780`) **stub en Wine** |  |
| `GetClipStatus` | 2,3,7 | no existe  | `d3d_device7_GetClipStatus` (`dlls/ddraw/device.c:3817`) |  |
| `DrawPrimitiveStrided` | 3,7 | no existe  | `d3d_device7_DrawPrimitiveStrided_FPUSetup` (`dlls/ddraw/device.c:3973`) → `d3d_device7_DrawPrimitiveStrided` |  |
| `DrawIndexedPrimitiveStrided` | 3,7 | no existe  | `d3d_device7_DrawIndexedPrimitiveStrided_FPUSetup` (`dlls/ddraw/device.c:4079`) → `d3d_device7_DrawIndexedPrimitiveStrided` |  |
| `DrawPrimitiveVB` | 3,7 | no existe  | `d3d_device7_DrawPrimitiveVB_FPUSetup` (`dlls/ddraw/device.c:4204`) → `d3d_device7_DrawPrimitiveVB` |  |
| `DrawIndexedPrimitiveVB` | 3,7 | no existe  | `d3d_device7_DrawIndexedPrimitiveVB_FPUSetup` (`dlls/ddraw/device.c:4341`) → `d3d_device7_DrawIndexedPrimitiveVB` |  |
| `ComputeSphereVisibility` | 3,7 | no existe  | `d3d_device7_ComputeSphereVisibility` (`dlls/ddraw/device.c:4503`) |  |
| `GetTexture` | 3,7 | no existe  | `d3d_device7_GetTexture_FPUSetup` (`dlls/ddraw/device.c:4621`) → `d3d_device7_GetTexture` |  |
| `SetTexture` | 3,7 | no existe  | `d3d_device7_SetTexture_FPUSetup` (`dlls/ddraw/device.c:4703`) → `d3d_device7_SetTexture` |  |
| `GetTextureStageState` | 3,7 | no existe  | `d3d_device7_GetTextureStageState_FPUSetup` (`dlls/ddraw/device.c:4911`) → `d3d_device7_GetTextureStageState` |  |
| `SetTextureStageState` | 3,7 | no existe  | `d3d_device7_SetTextureStageState_FPUSetup` (`dlls/ddraw/device.c:5050`) → `d3d_device7_SetTextureStageState` |  |
| `ValidateDevice` | 3,7 | no existe  | `d3d_device7_ValidateDevice_FPUSetup` (`dlls/ddraw/device.c:5127`) → `d3d_device7_ValidateDevice` |  |
| `Clear` | 7 | no existe  | `d3d_device7_Clear_FPUSetup` (`dlls/ddraw/device.c:5203`) → `d3d_device7_Clear` |  |
| `SetViewport` | 7 | no existe  | `d3d_device7_SetViewport_FPUSetup` (`dlls/ddraw/device.c:5266`) → `d3d_device7_SetViewport` |  |
| `GetViewport` | 7 | no existe  | `d3d_device7_GetViewport_FPUSetup` (`dlls/ddraw/device.c:5307`) → `d3d_device7_GetViewport` |  |
| `SetMaterial` | 7 | no existe  | `d3d_device7_SetMaterial_FPUSetup` (`dlls/ddraw/device.c:5356`) → `d3d_device7_SetMaterial` |  |
| `GetMaterial` | 7 | no existe  | `d3d_device7_GetMaterial_FPUSetup` (`dlls/ddraw/device.c:5402`) → `d3d_device7_GetMaterial` |  |
| `SetLight` | 7 | no existe  | `d3d_device7_SetLight_FPUSetup` (`dlls/ddraw/device.c:5449`) → `d3d_device7_SetLight` |  |
| `GetLight` | 7 | no existe  | `d3d_device7_GetLight_FPUSetup` (`dlls/ddraw/device.c:5495`) → `d3d_device7_GetLight` |  |
| `BeginStateBlock` | 7 | no existe  | `d3d_device7_BeginStateBlock_FPUSetup` (`dlls/ddraw/device.c:5545`) → `d3d_device7_BeginStateBlock` |  |
| `EndStateBlock` | 7 | no existe  | `d3d_device7_EndStateBlock_FPUSetup` (`dlls/ddraw/device.c:5617`) → `d3d_device7_EndStateBlock` |  |
| `PreLoad` | 7 | no existe  | `d3d_device7_PreLoad_FPUSetup` (`dlls/ddraw/device.c:5667`) → `d3d_device7_PreLoad` |  |
| `ApplyStateBlock` | 7 | no existe  | `d3d_device7_ApplyStateBlock_FPUSetup` (`dlls/ddraw/device.c:5725`) → `d3d_device7_ApplyStateBlock` |  |
| `CaptureStateBlock` | 7 | no existe  | `d3d_device7_CaptureStateBlock_FPUSetup` (`dlls/ddraw/device.c:5785`) → `d3d_device7_CaptureStateBlock` |  |
| `DeleteStateBlock` | 7 | no existe  | `d3d_device7_DeleteStateBlock_FPUSetup` (`dlls/ddraw/device.c:5845`) → `d3d_device7_DeleteStateBlock` |  |
| `CreateStateBlock` | 7 | no existe  | `d3d_device7_CreateStateBlock_FPUSetup` (`dlls/ddraw/device.c:5931`) → `d3d_device7_CreateStateBlock` |  |
| `Load` | 7 | no existe  | `d3d_device7_Load_FPUSetup` (`dlls/ddraw/device.c:6279`) → `d3d_device7_Load` |  |
| `LightEnable` | 7 | no existe  | `d3d_device7_LightEnable_FPUSetup` (`dlls/ddraw/device.c:6327`) → `d3d_device7_LightEnable` |  |
| `GetLightEnable` | 7 | no existe  | `d3d_device7_GetLightEnable_FPUSetup` (`dlls/ddraw/device.c:6378`) → `d3d_device7_GetLightEnable` |  |
| `SetClipPlane` | 7 | no existe  | `d3d_device7_SetClipPlane_FPUSetup` (`dlls/ddraw/device.c:6440`) → `d3d_device7_SetClipPlane` |  |
| `GetClipPlane` | 7 | no existe  | `d3d_device7_GetClipPlane_FPUSetup` (`dlls/ddraw/device.c:6494`) → `d3d_device7_GetClipPlane` |  |
| `GetInfo` | 7 | no existe  | `d3d_device7_GetInfo` (`dlls/ddraw/device.c:6527`) |  |

### 4.3 IDirect3DVertexBuffer7 (y buffer de vértices de D3D6)

D3D6 tiene `IDirect3DVertexBuffer` (1) con casi los mismos métodos; Wine usa un solo objeto. Por confirmar el mapeo de versión 1 en Wine.

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_QueryInterface` (`dlls/ddraw/vertexbuffer.c:33`) |  |
| `AddRef` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_AddRef` (`dlls/ddraw/vertexbuffer.c:64`) |  |
| `Release` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_Release` (`dlls/ddraw/vertexbuffer.c:74`) → `wined3d_stateblock_set_stream_source`, `wined3d_vertex_declaration_decref` |  |
| `Lock` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_Lock` (`dlls/ddraw/vertexbuffer.c:153`) → `d3d_vertex_buffer_create_wined3d_buffer`, `wined3d_buffer_decref` |  |
| `Unlock` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_Unlock` (`dlls/ddraw/vertexbuffer.c:221`) → `wined3d_resource_unmap`, `wined3d_buffer_get_resource` |  |
| `ProcessVertices` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_ProcessVertices` (`dlls/ddraw/vertexbuffer.c:252`) → `wined3d_stateblock_set_render_state`, `wined3d_stateblock_set_stream_source` |  |
| `GetVertexBufferDesc` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_GetVertexBufferDesc` (`dlls/ddraw/vertexbuffer.c:334`) → `wined3d_buffer_get_resource`, `wined3d_resource_get_desc` |  |
| `Optimize` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_Optimize` (`dlls/ddraw/vertexbuffer.c:370`) |  |
| `ProcessVerticesStrided` | VertexBuffer7 | no existe  | `d3d_vertex_buffer7_ProcessVerticesStrided` (`dlls/ddraw/vertexbuffer.c:416`) **stub en Wine** |  |

### 4.4 IDirect3DTexture / 2

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Texture,Texture2 | no existe  | `d3d_texture2_QueryInterface` (`dlls/ddraw/surface.c:392`) → `ddraw_surface7_QueryInterface` |  |
| `AddRef` | Texture,Texture2 | no existe  | `d3d_texture2_AddRef` (`dlls/ddraw/surface.c:526`) |  |
| `Release` | Texture,Texture2 | no existe  | `d3d_texture2_Release` (`dlls/ddraw/surface.c:810`) |  |
| `Initialize` | Texture | no existe  | `d3d_texture1_Initialize` (`dlls/ddraw/surface.c:3896`) (trivial) |  |
| `GetHandle` | Texture,Texture2 | no existe  | `d3d_texture2_GetHandle` (`dlls/ddraw/surface.c:5589`) → `ddraw_allocate_handle` |  |
| `PaletteChanged` | Texture,Texture2 | no existe  | `d3d_texture2_PaletteChanged` (`dlls/ddraw/surface.c:5543`) **stub en Wine** |  |
| `Load` | Texture,Texture2 | no existe  | `d3d_texture2_Load` (`dlls/ddraw/surface.c:5671`) → `wined3d_texture_get_resource`, `ddraw_surface_get_default_texture` |  |
| `Unload` | Texture | no existe  | `d3d_texture1_Unload` (`dlls/ddraw/surface.c:5569`) (trivial) |  |

### 4.5 IDirect3DViewport (1/2/3)

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Viewport3 | no existe  | `d3d_viewport_QueryInterface` (`dlls/ddraw/viewport.c:235`) |  |
| `AddRef` | Viewport3 | no existe  | `d3d_viewport_AddRef` (`dlls/ddraw/viewport.c:264`) |  |
| `Release` | Viewport3 | no existe  | `d3d_viewport_Release` (`dlls/ddraw/viewport.c:283`) |  |
| `Initialize` | Viewport3 | no existe  | `d3d_viewport_Initialize` (`dlls/ddraw/viewport.c:312`) (trivial) |  |
| `GetViewport` | Viewport3 | no existe  | `d3d_viewport_GetViewport` (`dlls/ddraw/viewport.c:319`) |  |
| `SetViewport` | Viewport3 | no existe  | `d3d_viewport_SetViewport` (`dlls/ddraw/viewport.c:372`) → `ddraw_surface_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `TransformVertices` | Viewport3 | no existe  | `d3d_viewport_TransformVertices` (`dlls/ddraw/viewport.c:482`) |  |
| `LightElements` | Viewport3 | no existe  | `d3d_viewport_LightElements` (`dlls/ddraw/viewport.c:614`) (trivial) |  |
| `SetBackground` | Viewport3 | no existe  | `d3d_viewport_SetBackground` (`dlls/ddraw/viewport.c:622`) → `ddraw_get_object` |  |
| `GetBackground` | Viewport3 | no existe  | `d3d_viewport_GetBackground` (`dlls/ddraw/viewport.c:661`) |  |
| `SetBackgroundDepth` | Viewport3 | no existe  | `d3d_viewport_SetBackgroundDepth` (`dlls/ddraw/viewport.c:690`) **stub en Wine** |  |
| `GetBackgroundDepth` | Viewport3 | no existe  | `d3d_viewport_GetBackgroundDepth` (`dlls/ddraw/viewport.c:711`) **stub en Wine** |  |
| `Clear` | Viewport3 | no existe  | `d3d_viewport_Clear` (`dlls/ddraw/viewport.c:736`) |  |
| `AddLight` | Viewport3 | no existe  | `d3d_viewport_AddLight` (`dlls/ddraw/viewport.c:805`) |  |
| `DeleteLight` | Viewport3 | no existe  | `d3d_viewport_DeleteLight` (`dlls/ddraw/viewport.c:847`) |  |
| `NextLight` | Viewport3 | no existe  | `d3d_viewport_NextLight` (`dlls/ddraw/viewport.c:886`) |  |
| `GetViewport2` | Viewport3 | no existe  | `d3d_viewport_GetViewport2` (`dlls/ddraw/viewport.c:950`) |  |
| `SetViewport2` | Viewport3 | no existe  | `d3d_viewport_SetViewport2` (`dlls/ddraw/viewport.c:1002`) → `ddraw_surface_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `SetBackgroundDepth2` | Viewport3 | no existe  | `d3d_viewport_SetBackgroundDepth2` (`dlls/ddraw/viewport.c:1087`) **stub en Wine** |  |
| `GetBackgroundDepth2` | Viewport3 | no existe  | `d3d_viewport_GetBackgroundDepth2` (`dlls/ddraw/viewport.c:1108`) **stub en Wine** |  |
| `Clear2` | Viewport3 | no existe  | `d3d_viewport_Clear2` (`dlls/ddraw/viewport.c:1132`) |  |

### 4.6 IDirect3DMaterial / 2 / 3

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Material,Material2,Material3 | no existe  | `d3d_material3_QueryInterface` (`dlls/ddraw/material.c:63`) |  |
| `AddRef` | Material,Material2,Material3 | no existe  | `d3d_material3_AddRef` (`dlls/ddraw/material.c:114`) |  |
| `Release` | Material,Material2,Material3 | no existe  | `d3d_material3_Release` (`dlls/ddraw/material.c:134`) → `ddraw_free_handle` |  |
| `Initialize` | Material | no existe  | `d3d_material1_Initialize` (`dlls/ddraw/material.c:172`) (trivial) |  |
| `SetMaterial` | Material,Material2,Material3 | no existe  | `d3d_material3_SetMaterial` (`dlls/ddraw/material.c:225`) |  |
| `GetMaterial` | Material,Material2,Material3 | no existe  | `d3d_material3_GetMaterial` (`dlls/ddraw/material.c:255`) |  |
| `GetHandle` | Material,Material2,Material3 | no existe  | `d3d_material3_GetHandle` (`dlls/ddraw/material.c:291`) → `ddraw_allocate_handle` |  |
| `Reserve` | Material | no existe  | `d3d_material1_Reserve` (`dlls/ddraw/material.c:189`) (trivial) |  |
| `Unreserve` | Material | no existe  | `d3d_material1_Unreserve` (`dlls/ddraw/material.c:205`) (trivial) |  |

### 4.7 IDirect3DLight

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | Light | no existe  | `d3d_light_QueryInterface` (`dlls/ddraw/light.c:113`) **stub en Wine** |  |
| `AddRef` | Light | no existe  | `d3d_light_AddRef` (`dlls/ddraw/light.c:121`) |  |
| `Release` | Light | no existe  | `d3d_light_Release` (`dlls/ddraw/light.c:131`) |  |
| `Initialize` | Light | no existe  | `d3d_light_Initialize` (`dlls/ddraw/light.c:163`) (trivial) |  |
| `SetLight` | Light | no existe  | `d3d_light_SetLight` (`dlls/ddraw/light.c:170`) |  |
| `GetLight` | Light | no existe  | `d3d_light_GetLight` (`dlls/ddraw/light.c:225`) |  |

### 4.8 IDirect3DExecuteBuffer (D3D 1–3)

| Método | Versiones | Nuestro estado | Cómo lo hace Wine | Notas |
|---|---|---|---|---|
| `QueryInterface` | ExecuteBuffer | no existe  | `d3d_execute_buffer_QueryInterface` (`dlls/ddraw/executebuffer.c:544`) |  |
| `AddRef` | ExecuteBuffer | no existe  | `d3d_execute_buffer_AddRef` (`dlls/ddraw/executebuffer.c:571`) |  |
| `Release` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Release` (`dlls/ddraw/executebuffer.c:590`) → `wined3d_buffer_decref` |  |
| `Initialize` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Initialize` (`dlls/ddraw/executebuffer.c:624`) (trivial) |  |
| `Lock` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Lock` (`dlls/ddraw/executebuffer.c:645`) |  |
| `Unlock` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Unlock` (`dlls/ddraw/executebuffer.c:672`) (trivial) |  |
| `SetExecuteData` | ExecuteBuffer | no existe  | `d3d_execute_buffer_SetExecuteData` (`dlls/ddraw/executebuffer.c:693`) |  |
| `GetExecuteData` | ExecuteBuffer | no existe  | `d3d_execute_buffer_GetExecuteData` (`dlls/ddraw/executebuffer.c:725`) |  |
| `Validate` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Validate` (`dlls/ddraw/executebuffer.c:756`) |  |
| `Optimize` | ExecuteBuffer | no existe  | `d3d_execute_buffer_Optimize` (`dlls/ddraw/executebuffer.c:780`) (trivial) |  |

## 5. Direct3D 8

Hoy no existe en `macky-core`. La estrategia aprobada (`docs/directx-arquitectura.md`) es una segunda tabla de vtables sobre el mismo `Bridge` de `x86_d3d9_bridge.cpp` (sin D3DX), como hace Wine `d3d8` sobre `wined3d`. La columna "Qué haría falta" dice el método de D3D9 que lo cubre y la diferencia que hay que absorber; el estado del lado D3D9 está en [d3d9-brechas.md](d3d9-brechas.md) y no se repite. El sistema de handles DWORD de shaders y state blocks (`d3d8_allocate_handle`, `dlls/d3d8/device.c:471`) es el único componente nuevo grande.

### 5.1 IDirect3D8

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `QueryInterface` | no existe  | `d3d8_QueryInterface` (`dlls/d3d8/directx.c:32`) | IIDs de IDirect3D8/Device8; mismo andamiaje `x86_com`. |
| `AddRef` | no existe  | `d3d8_AddRef` (`dlls/d3d8/directx.c:50`) |  |
| `Release` | no existe  | `d3d8_Release` (`dlls/d3d8/directx.c:60`) → `wined3d_decref` |  |
| `RegisterSoftwareDevice` | no existe  | `d3d8_RegisterSoftwareDevice` (`dlls/d3d8/directx.c:80`) → `wined3d_register_software_device` | DDERR/NOTAVAILABLE; igual que D3D9 (`RegisterSoftwareDevice`). |
| `GetAdapterIdentifier` | no existe  | `d3d8_GetAdapterCount` (`dlls/d3d8/directx.c:94`) | D3D9 `GetAdapterIdentifier`; D3D8 no tiene `DeviceName` ni `DeviceIdentifier` separado: estructura más corta (por confirmar tamaños). |
| `GetAdapterModeCount` | no existe  | `d3d8_GetAdapterIdentifier` (`dlls/d3d8/directx.c:103`) → `wined3d_output_get_adapter`, `wined3d_adapter_get_identifier` | D3D9 lo exige con formato; D3D8 no: usar X8R8G8B8 o la lista del modo virtual. |
| `EnumAdapterModes` | no existe  | `d3d8_GetAdapterModeCount` (`dlls/d3d8/directx.c:142`) → `wined3d_output_get_mode_count` | D3D9 con formato; en D3D8 sin formato. |
| `GetAdapterDisplayMode` | no existe  | `d3d8_EnumAdapterModes` (`dlls/d3d8/directx.c:161`) → `wined3d_output_get_mode` |  |
| `CheckDeviceType` | no existe  | `d3d8_GetAdapterDisplayMode` (`dlls/d3d8/directx.c:191`) → `wined3d_output_get_display_mode` |  |
| `CheckDeviceFormat` | no existe  | `d3d8_CheckDeviceType` (`dlls/d3d8/directx.c:220`) → `wined3d_check_device_type` | mismo que D3D9 (`shims:1041`); D3D8 sin `D3DUSAGE_QUERY_*`. |
| `CheckDeviceMultiSampleType` | no existe  | `d3d8_CheckDeviceFormat` (`dlls/d3d8/directx.c:246`) → `wined3d_output_get_adapter`, `wined3d_check_device_multisample_type` |  |
| `CheckDepthStencilMatch` | no existe  | `d3d8_CheckDeviceMultiSampleType` (`dlls/d3d8/directx.c:318`) → `wined3d_output_get_adapter`, `wined3d_check_device_multisample_type` |  |
| `GetDeviceCaps` | no existe  | `d3d8_CheckDepthStencilMatch` (`dlls/d3d8/directx.c:346`) → `wined3d_output_get_adapter`, `wined3d_check_depth_stencil_match` | D3D8 usa `D3DCAPS8` (más corto que `D3DCAPS9`): convertir como Wine `d3dcaps_from_wined3dcaps` (`dlls/d3d8/device.c:383`; sustituye `D3DPRASTERCAPS_DEPTHBIAS` por `ZBIAS`) y quitar los caps que D3D8 no conoce. |
| `GetAdapterMonitor` | no existe  | `d3d8_GetDeviceCaps` (`dlls/d3d8/directx.c:371`) → `wined3d_output_get_adapter`, `wined3d_get_device_caps` |  |
| `CreateDevice` | no existe  | `d3d8_GetAdapterMonitor` (`dlls/d3d8/directx.c:398`) → `wined3d_output_get_desc` | D3DPRESENT_PARAMETERS8 (sin `MultiSampleQuality`; `FullScreen_PresentationInterval` en vez de `PresentationInterval` en fullscreen): convertir y llamar al `CreateDevice` del puente; sin `D3DCREATE_*` nuevos. |

### 5.2 IDirect3DDevice8

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `TestCooperativeLevel` | no existe  | `d3d8_device_TestCooperativeLevel` (`dlls/d3d8/device.c:649`) |  |
| `GetAvailableTextureMem` | no existe  | `d3d8_device_GetAvailableTextureMem` (`dlls/d3d8/device.c:669`) → `wined3d_device_get_available_texture_mem` | presupuesto de VRAM del puente. |
| `ResourceManagerDiscardBytes` | no existe  | `d3d8_device_ResourceManagerDiscardBytes` (`dlls/d3d8/device.c:683`) → `wined3d_device_evict_managed_resources` | Wine no hace nada; D3D9 no lo tiene. |
| `GetDirect3D` | no existe  | `d3d8_device_GetDirect3D` (`dlls/d3d8/device.c:699`) | objeto IDirect3D8 del que salió. |
| `GetDeviceCaps` | no existe  | `d3d8_device_GetDeviceCaps` (`dlls/d3d8/device.c:712`) → `wined3d_device_get_device_caps` | D3D8 usa `D3DCAPS8` (más corto que `D3DCAPS9`): convertir como Wine `d3dcaps_from_wined3dcaps` (`dlls/d3d8/device.c:383`; sustituye `D3DPRASTERCAPS_DEPTHBIAS` por `ZBIAS`) y quitar los caps que D3D8 no conoce. |
| `GetDisplayMode` | no existe  | `d3d8_device_GetDisplayMode` (`dlls/d3d8/device.c:732`) → `wined3d_device_get_display_mode` |  |
| `GetCreationParameters` | no existe  | `d3d8_device_GetCreationParameters` (`dlls/d3d8/device.c:755`) → `wined3d_device_get_creation_parameters` |  |
| `SetCursorProperties` | no existe  | `d3d8_device_SetCursorProperties` (`dlls/d3d8/device.c:771`) → `wined3d_device_set_cursor_properties` |  |
| `SetCursorPosition` | no existe  | `d3d8_device_SetCursorPosition` (`dlls/d3d8/device.c:817`) → `wined3d_device_set_cursor_position` |  |
| `ShowCursor` | no existe  | `d3d8_device_ShowCursor` (`dlls/d3d8/device.c:828`) → `wined3d_device_show_cursor` |  |
| `CreateAdditionalSwapChain` | no existe  | `d3d8_device_CreateAdditionalSwapChain` (`dlls/d3d8/device.c:842`) → `wined3d_device_get_swapchain_count`, `wined3d_device_get_swapchain` | D3D9 `CreateAdditionalSwapChain` con parámetros convertidos. |
| `Reset` | no existe  | `d3d8_device_Reset` (`dlls/d3d8/device.c:941`) → `wined3d_streaming_buffer_cleanup`, `wined3d_swapchain_get_desc` | convertir parámetros de presentación; D3D8 no exige liberar recursos DEFAULT con el mismo rigor. |
| `Present` | no existe  | `d3d8_device_Present` (`dlls/d3d8/device.c:1028`) → `wined3d_swapchain_get_parent` | 1:1. |
| `GetBackBuffer` | no existe  | `d3d8_device_GetBackBuffer` (`dlls/d3d8/device.c:1047`) → `wined3d_swapchain_get_back_buffer`, `wined3d_texture_get_sub_resource_parent` | D3D9 con `iSwapChain = 0`. |
| `GetRasterStatus` | no existe  | `d3d8_device_GetRasterStatus` (`dlls/d3d8/device.c:1077`) → `wined3d_device_get_raster_status` |  |
| `SetGammaRamp` | no existe  | `d3d8_device_SetGammaRamp` (`dlls/d3d8/device.c:1091`) → `wined3d_device_set_gamma_ramp` |  |
| `GetGammaRamp` | no existe  | `d3d8_device_GetGammaRamp` (`dlls/d3d8/device.c:1103`) → `wined3d_device_get_gamma_ramp` |  |
| `CreateTexture` | no existe  | `d3d8_device_CreateTexture` (`dlls/d3d8/device.c:1115`) → `d3d8_texture_2d_init`, `wined3d_texture_get_level_count` | D3D9 `CreateTexture` sin `pSharedHandle`. |
| `CreateVolumeTexture` | no existe  | `d3d8_device_CreateVolumeTexture` (`dlls/d3d8/device.c:1158`) → `d3d8_texture_3d_init` | ídem |
| `CreateCubeTexture` | no existe  | `d3d8_device_CreateCubeTexture` (`dlls/d3d8/device.c:1190`) → `d3d8_texture_cube_init`, `wined3d_texture_get_level_count` | ídem |
| `CreateVertexBuffer` | no existe  | `d3d8_device_CreateVertexBuffer` (`dlls/d3d8/device.c:1232`) | D3D9 `CreateVertexBuffer`; en D3D8 `D3DPOOL_MANAGED` con FVF; Wine sube buffers de memoria de sistema justo antes del draw (`d3d8_device_upload_sysmem_vertex_buffers`). |
| `CreateIndexBuffer` | no existe  | `d3d8_device_CreateIndexBuffer` (`dlls/d3d8/device.c:1259`) | ídem para índices (`d3d8_device_upload_sysmem_index_buffer`). |
| `CreateRenderTarget` | no existe  | `d3d8_device_CreateRenderTarget` (`dlls/d3d8/device.c:1337`) → `d3d8_device_create_surface` | D3D9 `CreateRenderTarget` con `Lockable` y sin multisample quality. |
| `CreateDepthStencilSurface` | no existe  | `d3d8_device_CreateDepthStencilSurface` (`dlls/d3d8/device.c:1359`) → `d3d8_device_create_surface` | D3D9 `CreateDepthStencilSurface` sin `Discard`. |
| `CreateImageSurface` | no existe  | `d3d8_device_CreateImageSurface` (`dlls/d3d8/device.c:1379`) → `d3d8_device_create_surface` | D3D9 `CreateOffscreenPlainSurface` en `D3DPOOL_SYSTEMMEM`. |
| `CopyRects` | no existe  | `d3d8_device_CopyRects` (`dlls/d3d8/device.c:1395`) → `wined3d_texture_get_sub_resource_desc`, `wined3d_device_context_blt` | Wine lo hace con blit de textura entera o rect a rect (`d3d8_device_CopyRects`); sobre el puente: `StretchRect` sin filtro / `UpdateSurface` según pools. Rechaza depth y formatos distintos con INVALIDCALL. |
| `UpdateTexture` | no existe  | `d3d8_device_UpdateTexture` (`dlls/d3d8/device.c:1483`) → `wined3d_device_update_texture` | D3D9 `UpdateTexture`; en D3D8 las texturas MANAGED se suben antes de cada draw (`d3d8_device_upload_managed_textures`). |
| `GetFrontBuffer` | no existe  | `d3d8_device_GetFrontBuffer` (`dlls/d3d8/device.c:1509`) → `wined3d_swapchain_get_front_buffer_data` | D3D9 `GetFrontBufferData` (formato A8R8G8B8). |
| `SetRenderTarget` | no existe  | `d3d8_device_SetRenderTarget` (`dlls/d3d8/device.c:1531`) → `d3d8_surface_get_device`, `wined3d_device_context_get_rendertarget_view` | D3D8 acepta (rt, zbuffer) a la vez; D3D9 separa `SetRenderTarget(index)` y `SetDepthStencilSurface`. |
| `GetRenderTarget` | no existe  | `d3d8_device_GetRenderTarget` (`dlls/d3d8/device.c:1613`) → `wined3d_device_context_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` | D3D9 `GetRenderTarget(0)`. |
| `GetDepthStencilSurface` | no existe  | `d3d8_device_GetDepthStencilSurface` (`dlls/d3d8/device.c:1646`) → `wined3d_device_context_get_depth_stencil_view`, `wined3d_rendertarget_view_get_sub_resource_parent` | 1:1. |
| `BeginScene` | no existe  | `d3d8_device_BeginScene` (`dlls/d3d8/device.c:1677`) → `wined3d_device_begin_scene` |  |
| `EndScene` | no existe  | `d3d8_device_EndScene` (`dlls/d3d8/device.c:1691`) → `wined3d_device_end_scene` |  |
| `Clear` | no existe  | `d3d8_device_Clear` (`dlls/d3d8/device.c:1705`) → `wined3d_stateblock_apply_clear_state`, `wined3d_device_clear` | 1:1. |
| `SetTransform` | no existe  | `d3d8_device_SetTransform` (`dlls/d3d8/device.c:1735`) → `wined3d_stateblock_set_transform` |  |
| `GetTransform` | no existe  | `d3d8_device_GetTransform` (`dlls/d3d8/device.c:1751`) |  |
| `MultiplyTransform` | no existe  | `d3d8_device_MultiplyTransform` (`dlls/d3d8/device.c:1766`) → `wined3d_stateblock_multiply_transform` |  |
| `SetViewport` | no existe  | `d3d8_device_SetViewport` (`dlls/d3d8/device.c:1782`) → `wined3d_device_context_get_rendertarget_view`, `wined3d_rendertarget_view_get_sub_resource_parent` |  |
| `GetViewport` | no existe  | `d3d8_device_GetViewport` (`dlls/d3d8/device.c:1822`) |  |
| `SetMaterial` | no existe  | `d3d8_device_SetMaterial` (`dlls/d3d8/device.c:1843`) → `wined3d_stateblock_set_material` |  |
| `GetMaterial` | no existe  | `d3d8_device_GetMaterial` (`dlls/d3d8/device.c:1857`) |  |
| `SetLight` | no existe  | `d3d8_device_SetLight` (`dlls/d3d8/device.c:1871`) → `wined3d_stateblock_set_light` |  |
| `GetLight` | no existe  | `d3d8_device_GetLight` (`dlls/d3d8/device.c:1886`) → `wined3d_stateblock_get_light` |  |
| `LightEnable` | no existe  | `d3d8_device_LightEnable` (`dlls/d3d8/device.c:1902`) → `wined3d_stateblock_set_light_enable` |  |
| `GetLightEnable` | no existe  | `d3d8_device_GetLightEnable` (`dlls/d3d8/device.c:1916`) → `wined3d_stateblock_get_light` |  |
| `SetClipPlane` | no existe  | `d3d8_device_SetClipPlane` (`dlls/d3d8/device.c:1931`) → `wined3d_stateblock_set_clip_plane` |  |
| `GetClipPlane` | no existe  | `d3d8_device_GetClipPlane` (`dlls/d3d8/device.c:1945`) |  |
| `SetRenderState` | no existe  | `d3d8_device_SetRenderState` (`dlls/d3d8/device.c:1992`) → `wined3d_stateblock_set_render_state` | estados casi idénticos; `D3DRS_ZBIAS` (D3D8) se traduce a depth bias (`dlls/d3d8/device.c:456` y `:2020`); `D3DRS_POINTSIZE` con `D3D8_RESZ_CODE` (0x7fa05000) pide un resolve de profundidad (formato `D3DFMT_RESZ`, `device.c:2001`). |
| `GetRenderState` | no existe  | `d3d8_device_GetRenderState` (`dlls/d3d8/device.c:2008`) |  |
| `BeginStateBlock` | no existe  | `d3d8_device_BeginStateBlock` (`dlls/d3d8/device.c:2032`) → `wined3d_stateblock_create` | D3D9; el token queda en la tabla de handles. |
| `EndStateBlock` | no existe  | `d3d8_device_EndStateBlock` (`dlls/d3d8/device.c:2055`) → `wined3d_stateblock_init_contained_states`, `d3d8_allocate_handle` | devuelve handle DWORD, no puntero. |
| `ApplyStateBlock` | no existe  | `d3d8_device_ApplyStateBlock` (`dlls/d3d8/device.c:2095`) → `d3d8_get_object`, `wined3d_stateblock_apply` | por handle. |
| `CaptureStateBlock` | no existe  | `d3d8_device_CaptureStateBlock` (`dlls/d3d8/device.c:2142`) → `d3d8_get_object`, `wined3d_stateblock_capture` | por handle. |
| `DeleteStateBlock` | no existe  | `d3d8_device_DeleteStateBlock` (`dlls/d3d8/device.c:2169`) → `d3d8_free_handle`, `wined3d_stateblock_decref` | por handle. |
| `CreateStateBlock` | no existe  | `d3d8_device_CreateStateBlock` (`dlls/d3d8/device.c:2195`) → `wined3d_stateblock_create`, `d3d8_allocate_handle` | D3D9 `CreateStateBlock`; handle DWORD (`D3D8_HANDLE_SB`). |
| `SetClipStatus` | no existe  | `d3d8_device_SetClipStatus` (`dlls/d3d8/device.c:2245`) → `wined3d_device_set_clip_status` |  |
| `GetClipStatus` | no existe  | `d3d8_device_GetClipStatus` (`dlls/d3d8/device.c:2260`) → `wined3d_device_get_clip_status` |  |
| `GetTexture` | no existe  | `d3d8_device_GetTexture` (`dlls/d3d8/device.c:2274`) → `wined3d_texture_get_parent` |  |
| `SetTexture` | no existe  | `d3d8_device_SetTexture` (`dlls/d3d8/device.c:2308`) → `wined3d_stateblock_set_texture`, `d3d8_texture_get_draw_texture` |  |
| `GetTextureStageState` | no existe  | `d3d8_device_GetTextureStageState` (`dlls/d3d8/device.c:2367`) | inverso de `SetTextureStageState` (misma tabla). |
| `SetTextureStageState` | no existe  | `d3d8_device_SetTextureStageState` (`dlls/d3d8/device.c:2395`) → `wined3d_stateblock_set_sampler_state`, `wined3d_stateblock_set_texture_stage_state` | Wine usa la tabla `tss_lookup`: los estados de dirección/filtro (`ADDRESSU/V`, `MAGFILTER`, ...) son estados de sampler en D3D9: dirigirlos a `SetSamplerState` (`:2395`). |
| `ValidateDevice` | no existe  | `d3d8_device_ValidateDevice` (`dlls/d3d8/device.c:2421`) → `wined3d_device_validate_device` | D3D9 `ValidateDevice`. |
| `GetInfo` | no existe  | `d3d8_device_GetInfo` (`dlls/d3d8/device.c:2444`) | Wine devuelve E_FAIL si `info_id < 4` y S_FALSE si no (`device.c:2444`). |
| `SetPaletteEntries` | no existe  | `d3d8_device_SetPaletteEntries` (`dlls/d3d8/device.c:2454`) (trivial) | Wine avisa y devuelve D3D_OK sin hacer nada (`device.c:2454`): sin texturas paletizadas; el puente D3D9 tampoco tiene paletas. |
| `GetPaletteEntries` | no existe  | `d3d8_device_GetPaletteEntries` (`dlls/d3d8/device.c:2465`) **stub en Wine** | ídem. |
| `SetCurrentTexturePalette` | no existe  | `d3d8_device_SetCurrentTexturePalette` (`dlls/d3d8/device.c:2473`) (trivial) | ídem. |
| `GetCurrentTexturePalette` | no existe  | `d3d8_device_GetCurrentTexturePalette` (`dlls/d3d8/device.c:2480`) **stub en Wine** | ídem. |
| `DrawPrimitive` | no existe  | `d3d8_device_DrawPrimitive` (`dlls/d3d8/device.c:2584`) → `d3d8_device_upload_managed_textures`, `d3d8_device_upload_sysmem_vertex_buffers` |  |
| `DrawIndexedPrimitive` | no existe  | `d3d8_device_DrawIndexedPrimitive` (`dlls/d3d8/device.c:2617`) → `d3d8_device_upload_managed_textures`, `d3d8_device_upload_sysmem_vertex_buffers` | D3D8 no tiene `BaseVertexIndex` en el draw: viene de `SetIndices(ib, base)`; al dibujar pasar ese valor como `BaseVertexIndex` a D3D9 (`d3d8_device_DrawIndexedPrimitive`). |
| `DrawPrimitiveUP` | no existe  | `d3d8_device_DrawPrimitiveUP` (`dlls/d3d8/device.c:2668`) → `wined3d_streaming_buffer_upload`, `wined3d_stateblock_set_stream_source` | 1:1 con D3D9. |
| `DrawIndexedPrimitiveUP` | no existe  | `d3d8_device_DrawIndexedPrimitiveUP` (`dlls/d3d8/device.c:2709`) → `wined3d_streaming_buffer_upload`, `wined3d_stateblock_set_stream_source` | 1:1 con D3D9. |
| `ProcessVertices` | no existe  | `d3d8_device_ProcessVertices` (`dlls/d3d8/device.c:2768`) → `wined3d_bit_scan`, `wined3d_buffer_get_parent` |  |
| `CreateVertexShader` | no existe  | `d3d8_device_CreateVertexShader` (`dlls/d3d8/device.c:2823`) → `d3d8_allocate_handle`, `d3d8_vertex_shader_init` | D3D8 recibe una declaración en tokens `D3DVSD_*` + bytecode vs_1_x y devuelve un HANDLE DWORD: convertir los tokens a `D3DVERTEXELEMENT9` (Wine `convert_to_wined3d_declaration`, `vertexdeclaration.c:250`) y registrar el shader en una tabla de handles (`d3d8_allocate_handle`). |
| `SetVertexShader` | no existe  | `d3d8_device_SetVertexShader` (`dlls/d3d8/device.c:2936`) → `wined3d_stateblock_set_vertex_declaration`, `d3d8_device_get_fvf_declaration` | el DWORD es un FVF o un handle: `<= VS_HIGHESTFIXEDFXF` es FVF (declaración implícita, sin shader); si no, se resta `VS_HIGHESTFIXEDFXF + 1` y se busca en la tabla (`device.c:2936`). |
| `GetVertexShader` | no existe  | `d3d8_device_GetVertexShader` (`dlls/d3d8/device.c:2975`) → `wined3d_vertex_declaration_get_parent` | devolver el handle/FVF guardado. |
| `DeleteVertexShader` | no existe  | `d3d8_device_DeleteVertexShader` (`dlls/d3d8/device.c:3000`) → `d3d8_free_handle`, `d3d8_vertex_shader_destroy` | liberar el handle de la tabla. |
| `SetVertexShaderConstant` | no existe  | `d3d8_device_SetVertexShaderConstant` (`dlls/d3d8/device.c:3027`) → `wined3d_stateblock_set_vs_consts_f` | D3D9 `SetVertexShaderConstantF` (float4 por registro). |
| `GetVertexShaderConstant` | no existe  | `d3d8_device_GetVertexShaderConstant` (`dlls/d3d8/device.c:3050`) → `wined3d_stateblock_get_vs_consts_f` | D3D9 `GetVertexShaderConstantF`. |
| `GetVertexShaderDeclaration` | no existe  | `d3d8_device_GetVertexShaderDeclaration` (`dlls/d3d8/device.c:3065`) → `d3d8_get_object` | guardar los tokens originales. |
| `GetVertexShaderFunction` | no existe  | `d3d8_device_GetVertexShaderFunction` (`dlls/d3d8/device.c:3102`) → `d3d8_get_object`, `wined3d_shader_get_byte_code` | guardar el bytecode original. |
| `SetStreamSource` | no existe  | `d3d8_device_SetStreamSource` (`dlls/d3d8/device.c:3405`) → `wined3d_stateblock_set_stream_source` | D3D9 con offset 0. |
| `GetStreamSource` | no existe  | `d3d8_device_GetStreamSource` (`dlls/d3d8/device.c:3450`) → `wined3d_buffer_get_parent` |  |
| `SetIndices` | no existe  | `d3d8_device_SetIndices` (`dlls/d3d8/device.c:3133`) → `wined3d_stateblock_set_base_vertex_index`, `wined3d_stateblock_set_index_buffer` | guardar `BaseVertexIndex` y pasarlo al draw; D3D9 lo recibe en `DrawIndexedPrimitive`. |
| `GetIndices` | no existe  | `d3d8_device_GetIndices` (`dlls/d3d8/device.c:3163`) → `wined3d_buffer_get_parent` | devolver el buffer y el base guardado. |
| `CreatePixelShader` | no existe  | `d3d8_device_CreatePixelShader` (`dlls/d3d8/device.c:3195`) → `d3d8_allocate_handle`, `d3d8_pixel_shader_init` | bytecode ps_1_x -> handle; D3D9 `CreatePixelShader`; el traductor SM1 del puente ya cubre ps_1_1..1_4 (por confirmar 1_4). |
| `SetPixelShader` | no existe  | `d3d8_device_SetPixelShader` (`dlls/d3d8/device.c:3242`) → `wined3d_stateblock_set_pixel_shader`, `d3d8_get_object` | handle; 0 desactiva el shader (en D3D9 es NULL). |
| `GetPixelShader` | no existe  | `d3d8_device_GetPixelShader` (`dlls/d3d8/device.c:3272`) → `wined3d_shader_get_parent` | handle guardado. |
| `DeletePixelShader` | no existe  | `d3d8_device_DeletePixelShader` (`dlls/d3d8/device.c:3300`) → `d3d8_free_handle`, `d3d8_pixel_shader_destroy` | liberar handle. |
| `SetPixelShaderConstant` | no existe  | `d3d8_device_SetPixelShaderConstant` (`dlls/d3d8/device.c:3326`) → `wined3d_stateblock_set_ps_consts_f` | D3D9 `SetPixelShaderConstantF`. |
| `GetPixelShaderConstant` | no existe  | `d3d8_device_GetPixelShaderConstant` (`dlls/d3d8/device.c:3341`) → `wined3d_bound_range`, `wined3d_stateblock_get_ps_consts_f` | D3D9 `GetPixelShaderConstantF`. |
| `GetPixelShaderFunction` | no existe  | `d3d8_device_GetPixelShaderFunction` (`dlls/d3d8/device.c:3359`) → `d3d8_get_object`, `wined3d_shader_get_byte_code` | bytecode guardado. |
| `DrawRectPatch` | no existe  | `d3d8_device_DrawRectPatch` (`dlls/d3d8/device.c:3383`) (trivial) | parches: D3D9 del puente no los tiene (por confirmar). |
| `DrawTriPatch` | no existe  | `d3d8_device_DrawTriPatch` (`dlls/d3d8/device.c:3391`) (trivial) | ídem. |
| `DeletePatch` | no existe  | `d3d8_device_DeletePatch` (`dlls/d3d8/device.c:3399`) **stub en Wine** | ídem. |

### 5.3 Recursos y cadenas de D3D8

Los objetos de recurso de D3D8 son los mismos de D3D9 menos `D3DPOOL`/`Usage` nuevos: `GetDesc` devuelve `D3DSURFACE_DESC` de D3D8 (sin `MultiSampleQuality`). Todos "no existen"; cada fila es una interfaz con sus métodos propios.

| Interfaz | Métodos propios (sin IUnknown) | Wine |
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

Nuestro lado no son objetos COM sino clases C++ puras (`include/macky/dxgi/dxgi_device.hpp`): la lista dice qué método tiene equivalente en C++ ("equivalente C++") y cuál no existe. El puente COM x64 para `dxgi.dll`/`d3d12.dll` ya está en main (`src/x64_recomp/x64_d3d12_bridge.cpp`, commits `a03886d` y `4387054`, con `CreateDXGIFactory(1,2)` y los ordinales 101/102 de `d3d12.dll`) y reenvía a estas clases; las tablas de abajo se escribieron antes y siguen nombrando el equivalente C++, no la ranura COM.

### 6.1 IDXGIFactory (base)

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `EnumAdapters` | equivalente C++ (sin COM) `dxgi_device.cpp:161` | `dxgi_factory_EnumAdapters` (`dlls/dxgi/factory.c:163`) → `dxgi_factory_EnumAdapters1` |  |
| `MakeWindowAssociation` | no existe  | `dxgi_factory_MakeWindowAssociation` (`dlls/dxgi/factory.c:171`) → `wined3d_unregister_windows`, `wined3d_register_window` |  |
| `GetWindowAssociation` | no existe  | `dxgi_factory_GetWindowAssociation` (`dlls/dxgi/factory.c:193`) |  |
| `CreateSwapChain` | equivalente C++ (sin COM) `dxgi_device.cpp:174` | `dxgi_factory_CreateSwapChain` (`dlls/dxgi/factory.c:206`) | `CreateSwapChainForLayer`: recibe un CAMetalLayer, no HWND ni cola |
| `CreateSoftwareAdapter` | no existe  | `dxgi_factory_CreateSoftwareAdapter` (`dlls/dxgi/factory.c:243`) **stub en Wine** |  |

### 6.2 IDXGIAdapter (base)

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `EnumOutputs` | no existe  | `dxgi_adapter_EnumOutputs` (`dlls/dxgi/adapter.c:128`) → `wined3d_adapter_get_output_count`, `dxgi_output_create` |  |
| `GetDesc` | equivalente C++ (sin COM) `dxgi_device.cpp:63` | `dxgi_adapter_GetDesc` (`dlls/dxgi/adapter.c:196`) → `dxgi_adapter_get_desc` | `GetDesc1` |
| `CheckInterfaceSupport` | no existe  | `dxgi_adapter_CheckInterfaceSupport` (`dlls/dxgi/adapter.c:213`) → `wined3d_get_device_caps`, `wined3d_adapter_get_identifier` |  |

### 6.3 IDXGISwapChain (base)

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `Present` | equivalente C++ (sin COM) `dxgi_device.cpp:113` | `d3d12_swapchain_Present` (`dlls/dxgi/swapchain.c:2420`) → `d3d12_swapchain_present` | sync_interval no llega a `displaySyncEnabled` |
| `GetBuffer` | equivalente C++ (sin COM) `dxgi_device.cpp:103` | `d3d12_swapchain_GetBuffer` (`dlls/dxgi/swapchain.c:2429`) | devuelve `GpuTexture*`; `WrapSwapChainBackBuffer` lo envuelve como recurso D3D12 |
| `SetFullscreenState` | no existe  | `d3d12_swapchain_SetFullscreenState` (`dlls/dxgi/swapchain.c:2447`) → `dxgi_validate_swapchain_fullscreen_desc`, `wined3d_swapchain_state_set_fullscreen` |  |
| `GetFullscreenState` | no existe  | `d3d12_swapchain_GetFullscreenState` (`dlls/dxgi/swapchain.c:2529`) → `wined3d_swapchain_state_is_windowed` |  |
| `GetDesc` | equivalente C++ (sin COM) `dxgi_device.cpp:107` | `d3d12_swapchain_GetDesc` (`dlls/dxgi/swapchain.c:2568`) → `wined3d_swapchain_state_is_windowed` | `GetDesc1` |
| `ResizeBuffers` | equivalente C++ (sin COM) `dxgi_device.cpp:138` | `d3d12_swapchain_ResizeBuffers` (`dlls/dxgi/swapchain.c:2706`) → `d3d12_swapchain_resize_buffers` |  |
| `ResizeTarget` | no existe  | `d3d12_swapchain_ResizeTarget` (`dlls/dxgi/swapchain.c:2717`) → `dxgi_swapchain_resize_target` |  |
| `GetContainingOutput` | no existe  | `d3d12_swapchain_GetContainingOutput` (`dlls/dxgi/swapchain.c:2727`) → `vkd3d_get_device_parent` |  |
| `GetFrameStatistics` | no existe  | `d3d12_swapchain_GetFrameStatistics` (`dlls/dxgi/swapchain.c:2765`) **stub en Wine** |  |
| `GetLastPresentCount` | no existe  | `d3d12_swapchain_GetLastPresentCount` (`dlls/dxgi/swapchain.c:2773`) |  |

### 6.4 IDXGIOutput (base)

No existe. En Apple Silicon hay una pantalla por `NSScreen`; `GetDisplayModeList`/`FindClosestMatchingMode` se pueden responder con la lista de modos virtuales de DDraw.

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetDesc` | no existe  | `dxgi_output_GetDesc` (`dlls/dxgi/output.c:289`) → `wined3d_output_get_desc`, `wined3d_output_get_display_mode` |  |
| `GetDisplayModeList` | no existe  | `dxgi_output_GetDisplayModeList` (`dlls/dxgi/output.c:329`) → `dxgi_output_get_display_mode_list` **stub en Wine** |  |
| `FindClosestMatchingMode` | no existe  | `dxgi_output_FindClosestMatchingMode` (`dlls/dxgi/output.c:341`) → `dxgi_output_find_closest_matching_mode` |  |
| `WaitForVBlank` | no existe  | `dxgi_output_WaitForVBlank` (`dlls/dxgi/output.c:364`) **stub en Wine** |  |
| `TakeOwnership` | no existe  | `dxgi_output_TakeOwnership` (`dlls/dxgi/output.c:376`) → `wined3d_output_take_ownership` |  |
| `ReleaseOwnership` | no existe  | `dxgi_output_ReleaseOwnership` (`dlls/dxgi/output.c:393`) → `wined3d_output_release_ownership` |  |
| `GetGammaControlCapabilities` | no existe  | `dxgi_output_GetGammaControlCapabilities` (`dlls/dxgi/output.c:404`) |  |
| `SetGammaControl` | no existe  | `dxgi_output_SetGammaControl` (`dlls/dxgi/output.c:436`) → `wined3d_output_set_gamma_ramp` |  |
| `GetGammaControl` | no existe  | `dxgi_output_GetGammaControl` (`dlls/dxgi/output.c:468`) **stub en Wine** |  |
| `SetDisplaySurface` | no existe  | `dxgi_output_SetDisplaySurface` (`dlls/dxgi/output.c:476`) **stub en Wine** |  |
| `GetDisplaySurfaceData` | no existe  | `dxgi_output_GetDisplaySurfaceData` (`dlls/dxgi/output.c:483`) **stub en Wine** |  |
| `GetFrameStatistics` | no existe  | `dxgi_output_GetFrameStatistics` (`dlls/dxgi/output.c:490`) **stub en Wine** |  |

### 6.5 IDXGIDevice (base)

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetAdapter` | no existe  | `dxgi_device_GetAdapter` (`dlls/dxgi/device.c:163`) |  |
| `CreateSurface` | no existe  | `dxgi_device_CreateSurface` (`dlls/dxgi/device.c:174`) → `wined3d_texture_create`, `wined3d_texture_decref` |  |
| `QueryResourceResidency` | no existe  | `dxgi_device_QueryResourceResidency` (`dlls/dxgi/device.c:246`) **stub en Wine** |  |
| `SetGPUThreadPriority` | no existe  | `dxgi_device_SetGPUThreadPriority` (`dlls/dxgi/device.c:255`) **stub en Wine** |  |
| `GetGPUThreadPriority` | no existe  | `dxgi_device_GetGPUThreadPriority` (`dlls/dxgi/device.c:262`) **stub en Wine** |  |

### 6.6 Extensiones de DXGI (1.1 a 1.6)

Ninguna existe. Métodos propios por interfaz según el IDL de Wine (`include/dxgi1_*.idl`); todas heredan de las anteriores.

| Interfaz | Métodos propios |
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

Mismas reglas que DXGI: clases C++ (`include/macky/d3d12/d3d12_device.hpp`), sin COM, probadas en Metal 4 con `test_d3d12_metal4`. Las filas comunes `QueryInterface/AddRef/Release/GetPrivateData/SetPrivateData/SetPrivateDataInterface/SetName/GetDevice` no se repiten: no existen como COM. La referencia es vkd3d (`libs/vkd3d`), cuya tabla de vtable es la de `ID3D12Device9`, `ID3D12GraphicsCommandList6`, etc.; aquí se listan los métodos de la interfaz base (los de versiones 1..10 de Device y 1..7 de CommandList se resumen en 7.9).

### 7.1 ID3D12Device

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetNodeCount` | no existe  | `d3d12_device_GetNodeCount` (`libs/vkd3d/device.c:3231`) |  |
| `CreateCommandQueue` | equivalente C++ (sin COM) `d3d12_device.cpp:808` | `d3d12_device_CreateCommandQueue` (`libs/vkd3d/device.c:3238`) → `d3d12_command_queue_create` |  |
| `CreateCommandAllocator` | equivalente C++ (sin COM) `d3d12_device.cpp:816` | `d3d12_device_CreateCommandAllocator` (`libs/vkd3d/device.c:3255`) → `d3d12_command_allocator_create` |  |
| `CreateGraphicsPipelineState` | equivalente C++ (sin COM) `d3d12_device.cpp:945` | `d3d12_device_CreateGraphicsPipelineState` (`libs/vkd3d/device.c:3272`) → `d3d12_pipeline_state_create_graphics` | solo desde MSL (`CreateGraphicsPipelineStateFromMsl`), no DXIL/bytecode |
| `CreateComputePipelineState` | no existe  | `d3d12_device_CreateComputePipelineState` (`libs/vkd3d/device.c:3289`) → `d3d12_pipeline_state_create_compute` |  |
| `CreateCommandList` | equivalente C++ (sin COM) `d3d12_device.cpp:821` | `d3d12_device_CreateCommandList` (`libs/vkd3d/device.c:3306`) → `d3d12_command_list_create`, `d3d12_command_list_reset` |  |
| `CheckFeatureSupport` | no existe  | `d3d12_device_CheckFeatureSupport` (`libs/vkd3d/device.c:3438`) → `d3d12_device_is_uma`, `vkd3d_get_format` |  |
| `CreateDescriptorHeap` | equivalente C++ (sin COM) `d3d12_device.cpp:882` | `d3d12_device_CreateDescriptorHeap` (`libs/vkd3d/device.c:4298`) → `d3d12_descriptor_heap_create` |  |
| `GetDescriptorHandleIncrementSize` | equivalente C++ (sin COM) `d3d12_device.cpp:891` | `d3d12_device_GetDescriptorHandleIncrementSize` (`libs/vkd3d/device.c:4315`) |  |
| `CreateRootSignature` | no existe  | `d3d12_device_CreateRootSignature` (`libs/vkd3d/device.c:4338`) → `d3d12_root_signature_create` |  |
| `CreateConstantBufferView` | no existe  | `d3d12_device_CreateConstantBufferView` (`libs/vkd3d/device.c:4358`) → `d3d12_desc_create_cbv`, `d3d12_desc_write_atomic` |  |
| `CreateShaderResourceView` | no existe  | `d3d12_device_CreateShaderResourceView` (`libs/vkd3d/device.c:4370`) → `d3d12_desc_create_srv`, `d3d12_desc_write_atomic` |  |
| `CreateUnorderedAccessView` | no existe  | `d3d12_device_CreateUnorderedAccessView` (`libs/vkd3d/device.c:4384`) → `d3d12_desc_create_uav`, `d3d12_desc_write_atomic` |  |
| `CreateRenderTargetView` | equivalente C++ (sin COM) `d3d12_device.cpp:895` | `d3d12_device_CreateRenderTargetView` (`libs/vkd3d/device.c:4399`) → `d3d12_rtv_desc_create_rtv` | mip/slice distintos de 0: vacíos |
| `CreateDepthStencilView` | equivalente C++ (sin COM) `d3d12_device.cpp:920` | `d3d12_device_CreateDepthStencilView` (`libs/vkd3d/device.c:4410`) → `d3d12_dsv_desc_create_dsv` |  |
| `CreateSampler` | no existe  | `d3d12_device_CreateSampler` (`libs/vkd3d/device.c:4421`) → `d3d12_desc_create_sampler`, `d3d12_desc_write_atomic` |  |
| `CopyDescriptors` | no existe  | `d3d12_device_CopyDescriptors` (`libs/vkd3d/device.c:4433`) → `d3d12_desc_get_descriptor_heap`, `d3d12_desc_copy` |  |
| `CopyDescriptorsSimple` | no existe  | `d3d12_device_CopyDescriptorsSimple` (`libs/vkd3d/device.c:4496`) → `d3d12_device_CopyDescriptors` |  |
| `GetResourceAllocationInfo` | no existe  | `d3d12_device_GetResourceAllocationInfo` (`libs/vkd3d/device.c:4626`) → `d3d12_device_get_resource_allocation_info` |  |
| `GetCustomHeapProperties` | no existe  | `d3d12_device_GetCustomHeapProperties` (`libs/vkd3d/device.c:4642`) → `d3d12_device_is_uma` |  |
| `CreateCommittedResource` | equivalente C++ (sin COM) `d3d12_device.cpp:830` | `d3d12_device_CreateCommittedResource` (`libs/vkd3d/device.c:4685`) → `d3d12_committed_resource_create` |  |
| `CreateHeap` | no existe  | `d3d12_device_CreateHeap` (`libs/vkd3d/device.c:4712`) → `d3d12_heap_create` |  |
| `CreatePlacedResource` | no existe  | `d3d12_device_CreatePlacedResource` (`libs/vkd3d/device.c:4731`) → `d3d12_placed_resource_create` |  |
| `CreateReservedResource` | no existe  | `d3d12_device_CreateReservedResource` (`libs/vkd3d/device.c:4757`) → `d3d12_reserved_resource_create` |  |
| `CreateSharedHandle` | no existe  | `d3d12_device_CreateSharedHandle` (`libs/vkd3d/device.c:4778`) **stub en Wine** |  |
| `OpenSharedHandle` | no existe  | `d3d12_device_OpenSharedHandle` (`libs/vkd3d/device.c:4790`) **stub en Wine** |  |
| `OpenSharedHandleByName` | no existe  | `d3d12_device_OpenSharedHandleByName` (`libs/vkd3d/device.c:4799`) **stub en Wine** |  |
| `MakeResident` | no existe  | `d3d12_device_MakeResident` (`libs/vkd3d/device.c:4810`) |  |
| `Evict` | no existe  | `d3d12_device_Evict` (`libs/vkd3d/device.c:4828`) (trivial) |  |
| `CreateFence` | equivalente C++ (sin COM) `d3d12_device.cpp:941` | `d3d12_device_CreateFence` (`libs/vkd3d/device.c:4837`) → `d3d12_fence_create` |  |
| `GetDeviceRemovedReason` | no existe  | `d3d12_device_GetDeviceRemovedReason` (`libs/vkd3d/device.c:4853`) |  |
| `GetCopyableFootprints` | no existe  | `d3d12_device_GetCopyableFootprints` (`libs/vkd3d/device.c:4950`) → `d3d12_device_get_copyable_footprints` |  |
| `CreateQueryHeap` | no existe  | `d3d12_device_CreateQueryHeap` (`libs/vkd3d/device.c:4969`) → `d3d12_query_heap_create` |  |
| `SetStablePowerState` | no existe  | `d3d12_device_SetStablePowerState` (`libs/vkd3d/device.c:4985`) **stub en Wine** |  |
| `CreateCommandSignature` | no existe  | `d3d12_device_CreateCommandSignature` (`libs/vkd3d/device.c:4992`) → `d3d12_command_signature_create` |  |
| `GetResourceTiling` | no existe  | `d3d12_device_GetResourceTiling` (`libs/vkd3d/device.c:5010`) → `d3d12_resource_get_tiling` |  |
| `GetAdapterLuid` | no existe  | `d3d12_device_GetAdapterLuid` (`libs/vkd3d/device.c:5030`) |  |

### 7.2 ID3D12CommandQueue

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `UpdateTileMappings` | no existe  | `d3d12_command_queue_UpdateTileMappings` (`libs/vkd3d/command.c:6809`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `CopyTileMappings` | no existe  | `d3d12_command_queue_CopyTileMappings` (`libs/vkd3d/command.c:6912`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `ExecuteCommandLists` | equivalente C++ (sin COM) `d3d12_device.cpp:776` | `d3d12_command_queue_ExecuteCommandLists` (`libs/vkd3d/command.c:6990`) → `vkd3d_calloc`, `d3d12_device_mark_as_removed` |  |
| `SetMarker` | no existe  | `d3d12_command_queue_SetMarker` (`libs/vkd3d/command.c:7046`) **stub en Wine** |  |
| `BeginEvent` | no existe  | `d3d12_command_queue_BeginEvent` (`libs/vkd3d/command.c:7053`) **stub en Wine** |  |
| `EndEvent` | no existe  | `d3d12_command_queue_EndEvent` (`libs/vkd3d/command.c:7060`) **stub en Wine** |  |
| `Signal` | equivalente C++ (sin COM) `d3d12_device.cpp:789` | `d3d12_command_queue_Signal` (`libs/vkd3d/command.c:7095`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `Wait` | no existe  | `d3d12_command_queue_Wait` (`libs/vkd3d/command.c:7435`) → `vkd3d_mutex_lock`, `d3d12_command_queue_op_array_require_space` |  |
| `GetTimestampFrequency` | no existe  | `d3d12_command_queue_GetTimestampFrequency` (`libs/vkd3d/command.c:7466`) |  |
| `GetClockCalibration` | no existe  | `d3d12_command_queue_GetClockCalibration` (`libs/vkd3d/command.c:7487`) → `VK_CALL` |  |
| `GetDesc` | equivalente C++ (sin COM)  | `d3d12_command_queue_GetDesc` (`libs/vkd3d/command.c:7549`) | campo `desc_` del header |

### 7.3 ID3D12GraphicsCommandList

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetType` | equivalente C++ (sin COM)  | `d3d12_command_list_GetType` (`libs/vkd3d/command.c:2643`) | accesor `GetType()` del header |
| `Close` | equivalente C++ (sin COM) `d3d12_device.cpp:327` | `d3d12_command_list_Close` (`libs/vkd3d/command.c:2652`) → `d3d12_command_list_end_current_render_pass`, `VK_CALL` |  |
| `Reset` | equivalente C++ (sin COM) `d3d12_device.cpp:306` | `d3d12_command_list_Reset` (`libs/vkd3d/command.c:2742`) → `d3d12_command_list_reset` |  |
| `ClearState` | no existe  | `d3d12_command_list_ClearState` (`libs/vkd3d/command.c:2753`) **stub en Wine** |  |
| `DrawInstanced` | equivalente C++ (sin COM) `d3d12_device.cpp:723` | `d3d12_command_list_DrawInstanced` (`libs/vkd3d/command.c:3684`) → `d3d12_command_list_begin_render_pass`, `VK_CALL` |  |
| `DrawIndexedInstanced` | equivalente C++ (sin COM) `d3d12_device.cpp:730` | `d3d12_command_list_DrawIndexedInstanced` (`libs/vkd3d/command.c:3708`) → `d3d12_command_list_begin_render_pass`, `d3d12_command_list_check_index_buffer_strip_cut_value` |  |
| `Dispatch` | no existe  | `d3d12_command_list_Dispatch` (`libs/vkd3d/command.c:3734`) → `d3d12_command_list_update_compute_state`, `VK_CALL` |  |
| `CopyBufferRegion` | equivalente C++ (sin COM) `d3d12_device.cpp:750` | `d3d12_command_list_CopyBufferRegion` (`libs/vkd3d/command.c:3753`) → `d3d12_resource_is_buffer`, `d3d12_command_list_track_resource_usage` |  |
| `CopyTextureRegion` | no existe  | `d3d12_command_list_CopyTextureRegion` (`libs/vkd3d/command.c:4038`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` |  |
| `CopyResource` | no existe  | `d3d12_command_list_CopyResource` (`libs/vkd3d/command.c:4163`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` |  |
| `CopyTiles` | no existe  | `d3d12_command_list_CopyTiles` (`libs/vkd3d/command.c:4240`) **stub en Wine** |  |
| `ResolveSubresource` | no existe  | `d3d12_command_list_ResolveSubresource` (`libs/vkd3d/command.c:4251`) → `d3d12_resource_is_texture`, `d3d12_command_list_track_resource_usage` |  |
| `IASetPrimitiveTopology` | equivalente C++ (sin COM) `d3d12_device.cpp:662` | `d3d12_command_list_IASetPrimitiveTopology` (`libs/vkd3d/command.c:4318`) → `d3d12_command_list_invalidate_current_pipeline` |  |
| `RSSetViewports` | equivalente C++ (sin COM) `d3d12_device.cpp:609` | `d3d12_command_list_RSSetViewports` (`libs/vkd3d/command.c:4332`) → `VK_CALL` | solo el viewport 0 |
| `RSSetScissorRects` | equivalente C++ (sin COM) `d3d12_device.cpp:617` | `d3d12_command_list_RSSetScissorRects` (`libs/vkd3d/command.c:4378`) → `VK_CALL` | solo el rect 0 |
| `OMSetBlendFactor` | equivalente C++ (sin COM) `d3d12_device.cpp:551` | `d3d12_command_list_OMSetBlendFactor` (`libs/vkd3d/command.c:4407`) → `VK_CALL` |  |
| `OMSetStencilRef` | equivalente C++ (sin COM) `d3d12_device.cpp:558` | `d3d12_command_list_OMSetStencilRef` (`libs/vkd3d/command.c:4419`) → `VK_CALL` |  |
| `SetPipelineState` | equivalente C++ (sin COM) `d3d12_device.cpp:625` | `d3d12_command_list_SetPipelineState` (`libs/vkd3d/command.c:4431`) → `d3d12_command_list_invalidate_bindings`, `d3d12_command_list_invalidate_current_pipeline` |  |
| `ResourceBarrier` | equivalente C++ (sin COM) `d3d12_device.cpp:351` | `d3d12_command_list_ResourceBarrier` (`libs/vkd3d/command.c:4486`) → `d3d12_command_list_end_current_render_pass`, `d3d12_command_list_mark_as_invalid` | fusiona A->B->C; sin split barriers: por confirmar |
| `ExecuteBundle` | no existe  | `d3d12_command_list_ExecuteBundle` (`libs/vkd3d/command.c:4715`) **stub en Wine** |  |
| `SetDescriptorHeaps` | no existe  | `d3d12_command_list_SetDescriptorHeaps` (`libs/vkd3d/command.c:4721`) |  |
| `SetComputeRootSignature` | no existe  | `d3d12_command_list_SetComputeRootSignature` (`libs/vkd3d/command.c:4747`) → `d3d12_command_list_set_root_signature` |  |
| `SetGraphicsRootSignature` | no existe  | `d3d12_command_list_SetGraphicsRootSignature` (`libs/vkd3d/command.c:4758`) → `d3d12_command_list_set_root_signature` |  |
| `SetComputeRootDescriptorTable` | no existe  | `d3d12_command_list_SetComputeRootDescriptorTable` (`libs/vkd3d/command.c:4800`) → `d3d12_command_list_set_descriptor_table` |  |
| `SetGraphicsRootDescriptorTable` | no existe  | `d3d12_command_list_SetGraphicsRootDescriptorTable` (`libs/vkd3d/command.c:4812`) → `d3d12_command_list_set_descriptor_table` |  |
| `SetComputeRoot32BitConstant` | no existe  | `d3d12_command_list_SetComputeRoot32BitConstant` (`libs/vkd3d/command.c:4837`) → `d3d12_command_list_set_root_constants` |  |
| `SetGraphicsRoot32BitConstant` | equivalente C++ (sin COM) `d3d12_device.cpp:646` | `d3d12_command_list_SetGraphicsRoot32BitConstant` (`libs/vkd3d/command.c:4849`) → `d3d12_command_list_set_root_constants` |  |
| `SetComputeRoot32BitConstants` | no existe  | `d3d12_command_list_SetComputeRoot32BitConstants` (`libs/vkd3d/command.c:4861`) → `d3d12_command_list_set_root_constants` |  |
| `SetGraphicsRoot32BitConstants` | equivalente C++ (sin COM) `d3d12_device.cpp:635` | `d3d12_command_list_SetGraphicsRoot32BitConstants` (`libs/vkd3d/command.c:4873`) → `d3d12_command_list_set_root_constants` |  |
| `SetComputeRootConstantBufferView` | no existe  | `d3d12_command_list_SetComputeRootConstantBufferView` (`libs/vkd3d/command.c:4936`) → `d3d12_command_list_set_root_cbv` |  |
| `SetGraphicsRootConstantBufferView` | equivalente C++ (sin COM) `d3d12_device.cpp:651` | `d3d12_command_list_SetGraphicsRootConstantBufferView` (`libs/vkd3d/command.c:4947`) → `d3d12_command_list_set_root_cbv` |  |
| `SetComputeRootShaderResourceView` | no existe  | `d3d12_command_list_SetComputeRootShaderResourceView` (`libs/vkd3d/command.c:5007`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetGraphicsRootShaderResourceView` | no existe  | `d3d12_command_list_SetGraphicsRootShaderResourceView` (`libs/vkd3d/command.c:5019`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetComputeRootUnorderedAccessView` | no existe  | `d3d12_command_list_SetComputeRootUnorderedAccessView` (`libs/vkd3d/command.c:5031`) → `d3d12_command_list_set_root_descriptor` |  |
| `SetGraphicsRootUnorderedAccessView` | no existe  | `d3d12_command_list_SetGraphicsRootUnorderedAccessView` (`libs/vkd3d/command.c:5043`) → `d3d12_command_list_set_root_descriptor` |  |
| `IASetIndexBuffer` | equivalente C++ (sin COM) `d3d12_device.cpp:681` | `d3d12_command_list_IASetIndexBuffer` (`libs/vkd3d/command.c:5055`) → `vkd3d_gpu_va_allocator_dereference`, `VK_CALL` |  |
| `IASetVertexBuffers` | equivalente C++ (sin COM) `d3d12_device.cpp:667` | `d3d12_command_list_IASetVertexBuffers` (`libs/vkd3d/command.c:5098`) → `vkd3d_bound_range`, `vkd3d_gpu_va_allocator_dereference` |  |
| `SOSetTargets` | no existe  | `d3d12_command_list_SOSetTargets` (`libs/vkd3d/command.c:5172`) → `d3d12_command_list_end_current_render_pass`, `vkd3d_bound_range` |  |
| `OMSetRenderTargets` | equivalente C++ (sin COM) `d3d12_device.cpp:525` | `d3d12_command_list_OMSetRenderTargets` (`libs/vkd3d/command.c:5237`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_allocator_add_view` |  |
| `ClearDepthStencilView` | equivalente C++ (sin COM) `d3d12_device.cpp:585` | `d3d12_command_list_ClearDepthStencilView` (`libs/vkd3d/command.c:5444`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` | clear con rects: abierto |
| `ClearRenderTargetView` | equivalente C++ (sin COM) `d3d12_device.cpp:564` | `d3d12_command_list_ClearRenderTargetView` (`libs/vkd3d/command.c:5499`) → `d3d12_command_list_track_resource_usage`, `d3d12_command_list_end_current_render_pass` | clear con rects: abierto |
| `ClearUnorderedAccessViewUint` | no existe  | `d3d12_command_list_ClearUnorderedAccessViewUint` (`libs/vkd3d/command.c:5835`) → `d3d12_command_list_clear_uav`, `vkd3d_view_decref` |  |
| `ClearUnorderedAccessViewFloat` | no existe  | `d3d12_command_list_ClearUnorderedAccessViewFloat` (`libs/vkd3d/command.c:5868`) → `d3d12_command_list_clear_uav`, `vkd3d_view_decref` |  |
| `DiscardResource` | no existe  | `d3d12_command_list_DiscardResource` (`libs/vkd3d/command.c:5901`) |  |
| `BeginQuery` | no existe  | `d3d12_command_list_BeginQuery` (`libs/vkd3d/command.c:5907`) → `d3d12_command_list_end_current_render_pass`, `VK_CALL` |  |
| `EndQuery` | no existe  | `d3d12_command_list_EndQuery` (`libs/vkd3d/command.c:5937`) → `d3d12_command_list_end_current_render_pass`, `d3d12_query_heap_mark_result_as_available` |  |
| `ResolveQueryData` | no existe  | `d3d12_command_list_ResolveQueryData` (`libs/vkd3d/command.c:5982`) → `d3d12_resource_is_buffer`, `d3d12_command_list_end_current_render_pass` |  |
| `SetPredication` | no existe  | `d3d12_command_list_SetPredication` (`libs/vkd3d/command.c:6063`) → `d3d12_command_list_end_current_render_pass`, `d3d12_resource_is_buffer` |  |
| `SetMarker` | no existe  | `d3d12_command_list_SetMarker` (`libs/vkd3d/command.c:6135`) **stub en Wine** |  |
| `BeginEvent` | no existe  | `d3d12_command_list_BeginEvent` (`libs/vkd3d/command.c:6141`) **stub en Wine** |  |
| `EndEvent` | no existe  | `d3d12_command_list_EndEvent` (`libs/vkd3d/command.c:6147`) **stub en Wine** |  |
| `ExecuteIndirect` | no existe  | `d3d12_command_list_ExecuteIndirect` (`libs/vkd3d/command.c:6156`) → `d3d12_command_signature_incref`, `d3d12_command_list_begin_render_pass` |  |

### 7.4 ID3D12CommandAllocator

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `Reset` | equivalente C++ (sin COM) `d3d12_device.cpp:247` | `d3d12_command_allocator_Reset` (`libs/vkd3d/command.c:1954`) → `d3d12_command_allocator_free_resources`, `VK_CALL` |  |

### 7.5 ID3D12Fence

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetCompletedValue` | equivalente C++ (sin COM) `d3d12_device.cpp:220` | `d3d12_fence_GetCompletedValue` (`libs/vkd3d/command.c:1104`) → `vkd3d_mutex_lock`, `vkd3d_mutex_unlock` |  |
| `SetEventOnCompletion` | equivalente C++ (sin COM) `d3d12_device.cpp:230` | `d3d12_fence_SetEventOnCompletion` (`libs/vkd3d/command.c:1135`) → `vkd3d_mutex_lock`, `vkd3d_mutex_unlock` | `WaitForValue` bloqueante; sin HANDLE de evento |
| `Signal` | equivalente C++ (sin COM) `d3d12_device.cpp:225` | `d3d12_fence_Signal` (`libs/vkd3d/command.c:1206`) → `d3d12_fence_signal_cpu_timeline_semaphore`, `d3d12_fence_signal` | `SignalFromCpu` |

### 7.6 ID3D12Resource

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `Map` | equivalente C++ (sin COM) `d3d12_device.cpp:153` | `d3d12_resource_Map` (`libs/vkd3d/resource.c:1427`) → `d3d12_resource_is_cpu_accessible`, `d3d12_resource_desc_get_sub_resource_count` |  |
| `Unmap` | equivalente C++ (sin COM) `d3d12_device.cpp:163` | `d3d12_resource_Unmap` (`libs/vkd3d/resource.c:1476`) → `d3d12_resource_desc_get_sub_resource_count`, `d3d12_resource_flush` |  |
| `GetDesc` | equivalente C++ (sin COM)  | `d3d12_resource_GetDesc` (`libs/vkd3d/resource.c:1498`) | accesor del header |
| `GetGPUVirtualAddress` | equivalente C++ (sin COM) `d3d12_device.cpp:167` | `d3d12_resource_GetGPUVirtualAddress` (`libs/vkd3d/resource.c:1509`) |  |
| `WriteToSubresource` | no existe  | `d3d12_resource_WriteToSubresource` (`libs/vkd3d/resource.c:1518`) → `d3d12_resource_is_buffer`, `d3d12_resource_get_level_box` |  |
| `ReadFromSubresource` | no existe  | `d3d12_resource_ReadFromSubresource` (`libs/vkd3d/resource.c:1603`) → `d3d12_resource_is_buffer`, `d3d12_resource_get_level_box` |  |
| `GetHeapProperties` | no existe  | `d3d12_resource_GetHeapProperties` (`libs/vkd3d/resource.c:1688`) |  |

### 7.7 ID3D12DescriptorHeap

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetDesc` | equivalente C++ (sin COM)  | `d3d12_descriptor_heap_GetDesc` (`libs/vkd3d/resource.c:4252`) | accesor del header |
| `GetCPUDescriptorHandleForHeapStart` | equivalente C++ (sin COM) `d3d12_device.cpp:178` | `d3d12_descriptor_heap_GetCPUDescriptorHandleForHeapStart` (`libs/vkd3d/resource.c:4263`) |  |
| `GetGPUDescriptorHandleForHeapStart` | equivalente C++ (sin COM) `d3d12_device.cpp:182` | `d3d12_descriptor_heap_GetGPUDescriptorHandleForHeapStart` (`libs/vkd3d/resource.c:4275`) |  |

### 7.8a ID3D12Heap

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetDesc` | no existe  | `d3d12_heap_GetDesc` (`libs/vkd3d/resource.c:417`) |  |

### 7.8b ID3D12QueryHeap

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|

### 7.8c ID3D12CommandSignature

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|

### 7.8d ID3D12RootSignature

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|

### 7.8e ID3D12PipelineState

| Método | Nuestro estado | Cómo lo hace Wine / vkd3d | Notas |
|---|---|---|---|
| `GetCachedBlob` | no existe  | `d3d12_pipeline_state_GetCachedBlob` (`libs/vkd3d/state.c:2410`) **stub en Wine** |  |

### 7.9 Extensiones de D3D12 (Device1..10, CommandList1..7, etc.)

Ninguna existe. Métodos propios por interfaz según el IDL de Wine (`include/d3d12.idl`).

| Interfaz | Métodos propios |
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

