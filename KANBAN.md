# macky-core — Kanban Board

Tablero local de tareas de `macky-core` (columnas: **Backlog → In progress → Done**).
Arquitectura de referencia: [docs/directx-arquitectura.md](docs/directx-arquitectura.md).

## Backlog

### D3D9 — P0 (fidelidad visual para `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac`, `pop-trilogy-mac`)
*(Todos los P0 completados.)*

### D3D9 — P1 / P2 y cimientos comunes DX7–DX12 (`render_core/gpu/`)
- [ ] **Desacoplar `gpu/` de enums D3D9 + `Presenter` sin readback:** separar presentación directa a `CAMetalLayer` (quita la copia GPU→CPU de `PresentFrame`), handles de estado y clave de PSO con formatos/MRT/MSAA.
- [ ] **Ring de constantes y buffers dinámicos sin copias:** `LOCK_DISCARD` / `NOOVERWRITE` por slices en `MTLStorageModeShared` y subida solo del rango sucio.
- [ ] **AOT real "Preparando shaders" desde el manifiesto** (`MTLBinaryArchive` al instalar, sin compilación en el primer `Draw`).
- [ ] **D3D9 P1:** FFP completo (luces, material, especular, fog, texgen, clip planes), MRT + RTs flotantes, point sprites, queries reales (`MTLVisibilityResultBuffer`/`MTLSharedEvent`), gamma ramp y `test_d3d9_gpu_vs_ref`.
- [ ] **Partir traductor de shaders en `frontend → IR → emisor MSL`** (base para sumar DXBC SM4/SM5 cuando un juego lo pida).

### DirectDraw / DX6–7 (`sims1-mac`, `tarzan-mac`)
- [ ] **D3D6/7 sobre `GpuDrawDesc`** (bloqueado hasta cerrar Fase 0 de `tarzan-mac` y `sims1-mac`).

### DX8 / DX10 / DX11 / DX12 (condicionados a Fase 0 de juegos)
- [ ] **DX8 (`d3d8` sobre `x86_d3d9_bridge`):** segunda tabla de vtables sin D3DX (cuando un juego en Fase 0 pida `d3d8.dll`).
- [ ] **DX10 / DX11 / DX12 (`dxgi`, `d3d11`+fachada `d3d10`, `d3d12` + MSC para DXIL):** bloqueado hasta Fase 0 de `aomretold-mac` (junto con `x86_recomp` x64). Base de backend fijada en **Metal 4 (macOS 26)**.

## In progress

*(Vacío — P0 de D3D9 y stack 2D completo de DirectDraw terminados. Siguiente: desacoplar `gpu/` sobre Metal 4 + `Presenter` sin readback + ring de constantes/dinámicos, o D3D9 P1 según trazas reales de `sims2-mac`.)*

## Done

- [x] 2026-11-30: **D3D9 P0.4 (mipmaps, cube/volume en GPU Metal, estado completo de samplers y `dcl_cube`/`dcl_volume` en traductor):** [render_core.hpp](include/macky/render_core.hpp), [metal_backend.mm](src/render_core/metal_backend.mm), [d3d9_shader_translator.cpp](src/render_core/d3d9_shader_translator.cpp), [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [x86_shims_dx.cpp](src/x86_recomp/x86_shims_dx.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp), [test_shader_translator.cpp](tests/test_shader_translator.cpp). Verificado con `ctest` (11/11) + `MTL_DEBUG_LAYER=1` (`draws=1 gpu=1 cpu=0 fallbacks=0` con 2D mipmaps + cube map); pendiente prueba en `.app` empaquetada.
- [x] 2026-11-30: **DDraw presentación GPU sin copia (`ddraw_present.metal`, `ddraw_presenter.{hpp,mm}`, `test_ddraw_presenter`):** decodificación P8 + paleta viva (`SetPalette`), 16/24/32 bits con máscaras arbitrarias, color key exacto por rango, ruta `bytesNoCopy` en memoria unificada y escalado Nearest/Integer/Bilinear en Metal. Compilado a `macky_ddraw_present.metallib` en CMake y verificado con `ctest` (11/11) + ASan/UBSan + Metal Validation.

- [x] 2026-11-30: **D3D9 P0.1 + P0.3 (caps honestos + `Depth32Float_Stencil8` compartido + stencil de dos caras en Metal):** [x86_shims_dx.cpp](src/x86_recomp/x86_shims_dx.cpp), [render_core.hpp](include/macky/render_core.hpp), [metal_backend.mm](src/render_core/metal_backend.mm), [x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp). Verificado con `ctest` (10/10, `gpu=2 cpu=0 fallbacks=0` en GPU Metal real); pendiente prueba en `.app` empaquetada (`sims2-mac`).
- [x] 2026-11-30: **DDraw COM + `x86_com` + `LoadLibrary` por nombre:** andamiaje COM unificado ([x86_com.hpp](src/x86_recomp/x86_com.hpp), [x86_com.cpp](src/x86_recomp/x86_com.cpp)), `LoadLibrary` devolviendo `NULL` + error `126` para DLLs inexistentes como `glide2x.dll` ([x86_shims_kernel.cpp](src/x86_recomp/x86_shims_kernel.cpp), registrado en [docs/sintomas.md](docs/sintomas.md)), puente COM completo de `ddraw.dll` ([x86_ddraw.hpp](src/x86_recomp/x86_ddraw.hpp), [x86_ddraw.cpp](src/x86_recomp/x86_ddraw.cpp)) y 42 llamadas COM con verificación de pila en [test_ddraw.cpp](tests/test_ddraw.cpp). Verificado con `ctest` (10/10); pendiente prueba en `.app` empaquetada (`sims1-mac`, `tarzan-mac`).

- [x] 2026-11-29: **D3D9 P0.5 + P0.2 + `test_d3d9_bridge`:** `render_states` migrado a `std::array<uint32_t, 256>` + bitset, `StateBlocks` reales (`ALL`/`PIXELSTATE`/`VERTEXSTATE`/`Begin`/`End`/`Capture`/`Apply`), reset de viewport en `SetRenderTarget(0)`, contador visible de fallbacks en `Present` ([x86_d3d9_bridge.cpp](src/x86_recomp/x86_d3d9_bridge.cpp), [test_d3d9_bridge.cpp](tests/test_d3d9_bridge.cpp)). Probado con `ctest` (9/9 en verde); pendiente verificación en `.app` empaquetada (`sims2-mac`).
- [x] 2026-11-29: **DDraw base pura (`ddraw_types.hpp`, `ddraw_blit.{hpp,cpp}`, `test_ddraw_blit`):** estructuras Win32 32-bit con `static_assert(sizeof)`, blitter 2D puro P8/16/32 bpp (copy, color fill, stretch nearest, color key rango `low..high`, espejo, clipper, solapamiento seguro). Probado con `ctest` (9/9 en verde) + ASan/UBSan.
- [x] 2026-11-29: **Auditoría comparativa DX6/7, DX8, DX9, DX10, DX11 y DX12 vs Wine (`wined3d`/`vkd3d`), Vulkan (`DXVK`/`D7VK`/`vkd3d-proton`) y Apple `D3DMetal`** consolidada en [docs/directx-arquitectura.md](docs/directx-arquitectura.md).
- [x] 2026-11-29: Tablero local `KANBAN.md` creado en `macky-core`.
