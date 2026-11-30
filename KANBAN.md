# macky-core — Kanban Board

Tablero local de tareas de `macky-core` (columnas: **Backlog → In progress → Done**).
Arquitectura de referencia: [docs/directx-arquitectura.md](docs/directx-arquitectura.md).

## Backlog

### D3D9 — P0 (fidelidad visual para `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac`, `pop-trilogy-mac`)
*(Todos los P0 completados.)*

### D3D9 — P1 / P2 y cimientos comunes DX7–DX12 (`render_core/gpu/`)
- [ ] **D3D9 P1 (opcional/restante):** texgen y gamma ramp al presentar.
- [ ] **Migrar `d3d9_shader_translator.cpp` al nuevo `shader_ir.hpp`** (conectar frontend SM1–3 al IR común).

### DirectDraw / DX6–7 (`sims1-mac`, `tarzan-mac`)
- [ ] **D3D6/7 sobre `GpuDrawDesc`** (bloqueado hasta cerrar Fase 0 de `tarzan-mac` y `sims1-mac`).

### DX8 / DX10 / DX11 / DX12 (condicionados a Fase 0 de juegos)
- [ ] **DX8 (`d3d8` sobre `x86_d3d9_bridge`):** segunda tabla de vtables sin D3DX (cuando un juego en Fase 0 pida `d3d8.dll`).
- [ ] **DX10 / DX11 / DX12 (`dxgi`, `d3d11`+fachada `d3d10`, `d3d12` + MSC para DXIL):** bloqueado hasta Fase 0 de `aomretold-mac` (junto con `x86_recomp` x64). Base de backend fijada en **Metal 4 (macOS 26)**.

### Referentes externos y transversales por revisar/implementar
- [ ] **Estudiar `cnc-ddraw` y `DDrawCompat`:** referentes de compatibilidad fiel para DirectDraw 1–7 (quirks de paletas de 8 bits, `GetDC`/GDI sobre superficies y tiempos de vsync para `sims1-mac` y `tarzan-mac`).

## In progress

*(Vacío — `metal_backend.mm` ya corre sobre Metal 4 por defecto con `MACKY_GPU_LEGACY=1` de respaldo y 16/16 `ctest` en verde en ambos modos.)*

## Done

- [x] 2026-11-30: **Helper compartido de guardados y `Keep Downloaded` (iCloud Drive) en `macky-core`:** `macky::ApplyKeepDownloadedOnce` (`com.apple.fileprovider.pinned#PX`, una vez por Mac sin pisar cambios del usuario en Finder) y `macky::ConfigureGameSaveRoot("<Juego>", "<strip_prefix>")` en [win32_vfs.hpp](include/macky/win32_vfs.hpp) / [win32_vfs.cpp](src/win32_shims/win32_vfs.cpp), documentado como estándar en [AGENTS.md](AGENTS.md) y probado en [test_win32_vfs.cpp](tests/test_win32_vfs.cpp) (`ctest` 16/16).

- [x] 2026-11-30: **Ruta Metal 4 activa en `metal_backend.mm` con interruptor `MACKY_GPU_LEGACY=1`:** `MTL4CommandQueue`, 3 `MTL4CommandAllocator`, `MTL4CommandBuffer`, `MTL4ArgumentTable`, `MTLResidencySet`, `MTLSharedEvent` timeline y `MTL4ComputeCommandEncoder` para blits/readback/mipmaps; 0 warnings con `-mmacosx-version-min=15.0`. Validado **16/16 `ctest` en Metal 4**, **16/16 en `MACKY_GPU_LEGACY=1`** y **0 errores bajo `MTL_DEBUG_LAYER=1`**. Benchmark 20 frames (5.000 draws): 70,6–71,3 ms/frame Metal 4 vs 70,0 ms/frame Metal 3 (paridad en CPU; pendiente perfilar con Metal System Trace y activar pipelines no especializadas). Síntoma `CAMetalLayer.residencySet` registrado en [docs/sintomas.md](docs/sintomas.md).
- [x] 2026-11-30: **Prueba diferencial `tests/test_d3d9_gpu_vs_ref.cpp`:** compara píxel a píxel (±1 LSB y profundidad ±1e-5) `MetalBackend::Draw` contra `d3d9_softraster` en 6 escenarios (triángulo interpolado, quad texturizado, cascada TSS, alpha test, depth test y blending + scissor), verde en Metal 4 y en Legacy (`ctest` 16/16).

- [x] 2026-11-30: **Paridad completa de `render_core/gpu/` sobre Metal 4 + `GpuPresenter`:** `border_rgba` alineado (`0xAABBGGRR`), vistas sRGB (`0x80` → `0.2159`), Cube/3D + `GenerateMipmaps` en encoder compute Metal 4, `SetRasterState`/`SetBlendColor`, queries de oclusión (4096 slots), persistencia atómica `MTL4Archive`/`MTL4PipelineDataSetSerializer` (`ArchiveHitCount()==1`) y `GpuPresenter` (`waitForDrawable`/`signalDrawable`/`present`) ([gpu_types.hpp](include/macky/gpu/gpu_types.hpp), [gpu_device.hpp](include/macky/gpu/gpu_device.hpp), [gpu_presenter.hpp](include/macky/gpu/gpu_presenter.hpp), [gpu_metal4.mm](src/render_core/gpu/gpu_metal4.mm), [test_gpu_metal4.cpp](tests/test_gpu_metal4.cpp)). Probado en M4 Pro con `MTL_DEBUG_LAYER=1` y `ctest` (15/15).
- [x] 2026-11-30: **Dirty tracking por grupo en `x86_d3d9_bridge.cpp`:** caché de `GpuDrawDesc` por bits sucios y eliminación de copias temporales por draw (0 diferencias campo a campo en 8.025 draws). Medido en `d3d9_bench`: **`DrawPrimitive` −31 % (9,43 → 6,51 µs)** y **frame −18 % (87,4 → 72,0 ms)** (`ctest` 15/15).

- [x] 2026-11-30: **Núcleo `render_core/gpu/` sobre Metal 4 (`gpu_types.hpp`, `gpu_device.hpp`, `gpu_metal4.mm`, `test_gpu_metal4.cpp`):** `MTL4CommandQueue`, 3 `MTL4CommandAllocator`, `MTL4CommandBuffer`, `MTL4ArgumentTable`, `MTLResidencySet`, `MTL4Compiler` (`MTLMathModeSafe`), `MTLSharedEvent` timeline, liberación diferida, `lodBias` nativo y `GpuRingBuffer` 4 MB alineado a 256 B. Validado en GPU Apple M4 Pro con `MTL_DEBUG_LAYER=1`, `MTL_SHADER_VALIDATION=1`, ASan/UBSan y `ctest` (15/15).
- [x] 2026-11-30: **Traductor puro `d3d9_to_gpu.{hpp,cpp}` + `test_d3d9_to_gpu.cpp`:** conversión C++17 sin GPU de todos los enums y descriptores D3D9 → `macky::gpu::*` (`ctest` 15/15).
- [x] 2026-11-30: **Quick wins Metal 4/DXMT:** `D3DSAMP_MIPMAPLODBIAS` conectado a `MTLSamplerDescriptor.lodBias` (macOS 26), `Clear` diferido a `MTLLoadActionClear` cubierto con test GPU, `kIrVersion = 1` en `HashIrProgram`, y `PLAN.md`/`AGENTS.md` actualizados a headers C++17 + Objective-C++/ARC (`ctest` 15/15).

- [x] 2026-11-30: **D3D9 P1 final (MRT 4 RTs + RTs flotantes + Fog & 6 Clip Planes + `MTLMathModeSafe` + Queries reales):** `R16F`/`G16R16F`/`A16B16G16R16F`/`R32F`/`A2R10G10B10` (`BGR10A2Unorm`), 4 RTs simultáneos (`oC0..oC3`, `kTranslatorVersion = 4`), `MTLMathModeSafe` en compilación MSL (`metal_backend.mm` + `shader_aot.mm`), niebla de tabla/vértice, 6 clip planes (`[[clip_distance]]`), queries reales de oclusión (`MTLVisibilityResultModeCounting`) y evento, y caps actualizados (`NumSimultaneousRTs=4`, `MaxUserClipPlanes=6`). Probado en GPU Metal real (`ctest` 13/13); pendiente prueba en `.app` empaquetada.
- [x] 2026-11-30: **Conexión `DDrawPresenter` ↔ `x86_ddraw.cpp`:** `SetDDrawPresenter` conectando `Flip()`, `Blt`/`BltFast`, `Unlock` y `SetEntries()` (animación de paleta viva P8 sin re-subir píxeles) con `TestDdrawPresenterEndToEnd` en GPU Metal real (`ctest` 13/13).
- [x] 2026-11-30: **Arnés de medición (`tools/d3d9_bench.cpp` + `docs/medicion.md`):** benchmark headless reproducible de 5.000 draws alternando estado (línea base M4 Pro: 77,7 ms/frame, 15,5 µs/draw, 41 MB RSS, 100 % Metal GPU) y guía `xctrace`/Instruments contra CrossOver y Sikarugir.

- [x] 2026-11-30: **D3D9 P1 (8 luces FFP + point sprites + caps `0x13B`/`8` + telemetría al cerrar):** iluminación FFP de 8 luces (direccional, puntual con rango/atenuación, foco con Theta/Phi/Falloff, material, ambiente, especular, normales) en [basic.metal](src/render_core/shaders/basic.metal), [metal_backend.mm](src/render_core/metal_backend.mm) y [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp); restaurados `VertexProcessingCaps=0x13B` y `MaxActiveLights=8` ([x86_shims_dx.cpp](src/x86_recomp/x86_shims_dx.cpp), ref. `Sims2EP9.exe 0x6b2980-0x6b29c5`); `POINTLIST`/point sprites en Metal sin fallback; telemetría al cerrar de caché de shaders y rechazos de `CheckDeviceFormat`. Probado con `ctest` (13/13 en Metal real); pendiente prueba en `sims2-mac` empaquetado.
- [x] 2026-11-30: **Shim `dinput8.dll` sobre SDL2 (`dinput8_types.hpp`, `x86_dinput8.{hpp,cpp}`, `test_dinput8.cpp`):** `DirectInput8Create`, `IDirectInput8A` (11 slots), `IDirectInputDevice8A` (32 slots) con `SetDataFormat` por objeto, teclado/ratón/gamepad SDL2 + buffer de eventos `GetDeviceData` y 52 llamadas COM x86 verificando pila. Probado con `ctest` (13/13).
- [x] 2026-11-30: **Estudio `DXMT`/`airconv` + diseño `render_core/gpu/` sobre Metal 4:** informe técnico verificado contra headers del SDK de macOS 26 en [docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md).

- [x] 2026-11-30: **Ring de constantes/dinámicos + clave PSO POD + presentación directa sin readback:** `PipelineKey` POD sin heap en `Draw`, `GpuRingBuffer` 4 MB en `MTLStorageModeShared` alineado a 256 B, `SetPresentLayer`/`PresentRenderTargetToLayer` directo a `CAMetalLayer` sin readback CPU, y `Lock`/`Unlock` con rango + `DISCARD`/`NOOVERWRITE`/`READONLY` ([render_core.hpp](include/macky/render_core.hpp), [metal_backend.mm](src/render_core/metal_backend.mm), [basic.metal](src/render_core/shaders/basic.metal), [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp)). Probado con `ctest` (12/12 en Metal real); pendiente conectar `SetPresentMetalLayer` en host y medir rendimiento en `.app` empaquetada.
- [x] 2026-11-30: **Cimientos `shader_ir.hpp` + AOT real "Preparando shaders" (`shader_aot.{hpp,mm}`, `test_shader_aot.cpp`):** IR común en `macky::ir` con `HashIrProgram` determinista, `AotManifest` TSV atómico y `ShaderAotPreparer` compilando shaders/pipelines en paralelo hacia `MTLBinaryArchive` con callback de progreso y recuperación ante caché corrupta. Probado con `ctest` (12/12 en Metal real).

- [x] 2026-11-30: **D3D9 P0.4 (mipmaps, cube/volume en GPU Metal, estado completo de samplers y `dcl_cube`/`dcl_volume` en traductor):** [render_core.hpp](include/macky/render_core.hpp), [metal_backend.mm](src/render_core/metal_backend.mm), [d3d9_shader_translator.cpp](src/render_core/d3d9_shader_translator.cpp), [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [x86_shims_dx.cpp](src/x86_recomp/x86_shims_dx.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp), [test_shader_translator.cpp](tests/test_shader_translator.cpp). Verificado con `ctest` (11/11) + `MTL_DEBUG_LAYER=1` (`draws=1 gpu=1 cpu=0 fallbacks=0` con 2D mipmaps + cube map); pendiente prueba en `.app` empaquetada.
- [x] 2026-11-30: **DDraw presentación GPU sin copia (`ddraw_present.metal`, `ddraw_presenter.{hpp,mm}`, `test_ddraw_presenter`):** decodificación P8 + paleta viva (`SetPalette`), 16/24/32 bits con máscaras arbitrarias, color key exacto por rango, ruta `bytesNoCopy` en memoria unificada y escalado Nearest/Integer/Bilinear en Metal. Compilado a `macky_ddraw_present.metallib` en CMake y verificado con `ctest` (11/11) + ASan/UBSan + Metal Validation.

- [x] 2026-11-30: **D3D9 P0.1 + P0.3 (caps honestos + `Depth32Float_Stencil8` compartido + stencil de dos caras en Metal):** [x86_shims_dx.cpp](src/x86_recomp/x86_shims_dx.cpp), [render_core.hpp](include/macky/render_core.hpp), [metal_backend.mm](src/render_core/metal_backend.mm), [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp). Verificado con `ctest` (10/10, `gpu=2 cpu=0 fallbacks=0` en GPU Metal real); pendiente prueba en `.app` empaquetada (`sims2-mac`).
- [x] 2026-11-30: **DDraw COM + `x86_com` + `LoadLibrary` por nombre:** andamiaje COM unificado ([x86_com.hpp](src/x86_recomp/x86_com.hpp), [x86_com.cpp](src/x86_recomp/x86_com.cpp)), `LoadLibrary` devolviendo `NULL` + error `126` para DLLs inexistentes como `glide2x.dll` ([x86_shims_kernel.cpp](src/x86_recomp/x86_shims_kernel.cpp), registrado en [docs/sintomas.md](docs/sintomas.md)), puente COM completo de `ddraw.dll` ([x86_ddraw.hpp](src/x86_recomp/x86_ddraw.hpp), [x86_ddraw.cpp](src/x86_recomp/x86_ddraw.cpp)) y 42 llamadas COM con verificación de pila en [test_ddraw.cpp](tests/test_ddraw.cpp). Verificado con `ctest` (10/10); pendiente prueba en `.app` empaquetada (`sims1-mac`, `tarzan-mac`).

- [x] 2026-11-29: **D3D9 P0.5 + P0.2 + `test_d3d9_bridge`:** `render_states` migrado a `std::array<uint32_t, 256>` + bitset, `StateBlocks` reales (`ALL`/`PIXELSTATE`/`VERTEXSTATE`/`Begin`/`End`/`Capture`/`Apply`), reset de viewport en `SetRenderTarget(0)`, contador visible de fallbacks en `Present` ([x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp)). Probado con `ctest` (9/9 en verde); pendiente verificación en `.app` empaquetada (`sims2-mac`).
- [x] 2026-11-29: **DDraw base pura (`ddraw_types.hpp`, `ddraw_blit.{hpp,cpp}`, `test_ddraw_blit`):** estructuras Win32 32-bit con `static_assert(sizeof)`, blitter 2D puro P8/16/32 bpp (copy, color fill, stretch nearest, color key rango `low..high`, espejo, clipper, solapamiento seguro). Probado con `ctest` (9/9 en verde) + ASan/UBSan.
- [x] 2026-11-29: **Auditoría comparativa DX6/7, DX8, DX9, DX10, DX11 y DX12 vs Wine (`wined3d`/`vkd3d`), Vulkan (`DXVK`/`D7VK`/`vkd3d-proton`) y Apple `D3DMetal`** consolidada en [docs/directx-arquitectura.md](docs/directx-arquitectura.md).
- [x] 2026-11-29: Tablero local `KANBAN.md` creado en `macky-core`.
