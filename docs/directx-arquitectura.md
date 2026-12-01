# Arquitectura DirectX (DX6–DX12) en `macky-core`

Documento consolidado tras auditar `macky-core` frente a Wine (`wined3d` / `vkd3d`), Vulkan (`DXVK` / `D7VK` / `vkd3d-proton`) y Apple `D3DMetal`, bajo las reglas del ecosistema: **sin Wine, sin Rosetta 2, sin MoltenVK, una sola capa directa a Metal, memoria unificada y shaders AOT al instalar**.

---

## 1. Mapa por versión de DirectX: qué adoptamos y qué evitamos

| Versión | Referencia Wine / Vulkan | Estrategia en `macky-core` (Metal nativo ARM64) | Juegos que la piden |
|---|---|---|---|
| **DDraw / DX6–7** | Wine `ddraw` (thunks por versión + `cpu_blitter` + paleta P8 en shader); D7VK delega 2D a otra DLL | **`ddraw_metal`**: superficies en memoria guest leídas por Metal sin copia (`bytesNoCopy`), blitter 2D exacto en CPU/NEON, GPU solo compone el frame final con paleta P8 y *color key* exacto sobre `R16Uint`. D3D6/7 llena `GpuDrawDesc` directo (condicionado a Fase 0). | `sims1-mac`, `tarzan-mac` |
| **DX8** | DXVK `d3d8` sobre bridge interno de `d3d9`; `crosire/d3d8to9` usa D3DX para shaders | **Personalidad D3D8 sobre `x86_d3d9_bridge`:** segunda tabla de vtables sobre el mismo `Bridge` (sin D3DX ni capa extra; crosire solo como referencia). **Solo se implementa cuando un juego en Fase 0 lo pida.** | Por confirmar (`pop-trilogy-mac` SoT) |
| **DX9** | Wine `wined3d` (bits sucios + GLSL/SPIR-V); DXVK `d3d9` (dirty flags, `dxso`→SPIR-V, hilo CS) | **Ya existe en `x86_d3d9_bridge.cpp` + `metal_backend.mm` + `d3d9_shader_translator.cpp`.** Cerrar brechas P0/P1 (fallbacks silenciosos, caps inflados, state blocks vacíos, stencil/depth compartido, mipmaps/cube/volume, FFP) y optimizar P2. | `sims2-mac`, `nfsu2-mac`, `zootycoon2-mac`, `pop-trilogy-mac` |
| **DX10** | Wine y DXVK implementan `d3d10core` como fachada delgada sobre `d3d11`, compartiendo `dxgi` y traductor DXBC | **Fachada sobre `d3d11` + `dxgi` compartido.** Estado inmutable mapea casi 1:1 a Metal. Traductor propio `DXBC → IR → MSL` (con DXVK+SPIRV-Cross solo como oráculo en `tests/`). | Ninguno aún (esperar Fase 0) |
| **DX11** | DXVK `d3d11` (hilo CS, `Map(DISCARD)` por ring, DXBC SM5→SPIR-V); Apple `D3DMetal` (x86_64/Wine/no redistribuible) | **Núcleo `frontends/d3d11` + `implicit/`** sobre `gpu/`. Contextos diferidos vía `cmd_stream`, recursos inicialmente *tracked* en Metal, DXBC SM5 en el mismo traductor IR→MSL. | `aomretold-mac` (solo si Fase 0 descarta DX12) |
| **DX12** | `vkd3d-proton` (heap de descriptores plano, barreras fusionadas, `dxil-spirv`); Apple `D3DMetal` (bloqueado por licencia + Rosetta) | **`frontends/d3d12` directo a `gpu/` (salta `implicit/`):** mapeo casi 1:1 a Metal 4 (`MTL4CommandAllocator`, `MTL4CommandBuffer`, `MTLHeap`, `MTLSharedEvent`, `MTLResidencySet`, heap bindless de `IRDescriptorTableEntry`). Shaders DXIL → AIR con **Metal Shader Converter** (nativo ARM64) en "Preparando shaders". | `aomretold-mac` (prioridad sobre DX11; primero requiere `x86_recomp` x64) |

---

## 2. Arquitectura unificada en `render_core`

```text
render_core/
  frontends/        ddraw/ | d3d8/ | d3d9/ | d3d11/ (+ fachada d3d10/) | d3d12/ | dxgi/
  implicit/         state_tracker, pass_tracker, rename (ring DISCARD), fixedfunc/  [NO usado por D3D12]
  shader/           ir/ ← sm1_3/ | dxbc/ → msl/   |   dxil/ (Metal Shader Converter)   |   aot/
  gpu/              Metal puro sin enums D3D: device, heaps, ring, descriptors, state/PSO, cmd_stream, presenter
```

### Reglas clave de diseño
1. **`gpu/` no conoce Direct3D:** los enums de D3D9 salen de `MetalBackend::Draw` hacia `frontends/d3d9`; `gpu/` trabaja con handles de estado, formatos de attachment, stencil, MRT y MSAA.
2. **Una sola ruta real para D3D9:** `src/render_core/d3d9_device.cpp` es solo demo (`hello_d3d9_triangle`); todo juego real usa `x86_d3d9_bridge.cpp`. No invertir en `d3d9_device.cpp`.
3. **Un solo `cmd_stream` (grabar/reproducir):** sirve para D3D9, contextos diferidos de D3D11 y *bundles* de D3D12.
4. **Cero copias en presentación y buffers dinámicos:** eliminar el readback CPU→GPU de `PresentFrame` (dejar `NotifyPresentFrame` solo para volcados/tests) y usar un ring en `MTLStorageModeShared` para constantes y `LOCK_DISCARD`.
5. **AOT real en "Preparando shaders":** compilar todos los shaders y pipelines del manifiesto al instalar hacia `MTLBinaryArchive`, no en el primer `Draw`.

---

## 3. Hallazgos críticos en el código actual

1. **Draws perdidos en silencio (`x86_d3d9_bridge.cpp`):** fuera de cuadros de captura, todo draw que cae a respaldo (stencil, wireframe, point lists, >4 stages, cube/volume, shaders no traducidos) se descarta sin log.
2. **Caps inflados (`x86_shims_dx.cpp`):** `D3DCAPS9` y `CheckDeviceFormat` anuncian stencil, 4 MRT, luces, clip planes, cube/volume y RTs flotantes aún no implementados.
3. **State blocks vacíos (`x86_d3d9_bridge.cpp`):** `Capture`, `Apply` y `Begin/EndStateBlock` son no-ops; en `sims2-mac` (D3DX9 estático) esto puede filtrar estado entre materiales.
4. **`LoadLibraryA/W` miente para DLLs inexistentes (`x86_shims_kernel.cpp`):** devuelve handle falso para cualquier nombre, lo que bloquea a `tarzan-mac` al cargar `glide2x.dll` (debe devolver `NULL` + `ERROR_MOD_NOT_FOUND = 126`).
5. **Sin tests del puente D3D9:** `ctest` hoy no cubre `x86_d3d9_bridge.cpp` ni `MetalBackend::Draw`.

---

## 4. Decisiones cerradas y abiertas

- **macOS mínimo (cerrada):** fijado en **macOS 26** para todo MackyGames; `gpu/` se escribe una sola vez sobre **Metal 4**. Según feedback de usuarios se evaluará si se agrega respaldo Metal 3.
- **Demo `d3d9_device.cpp` (cerrada):** se mantiene congelada solo como ejemplo/prueba rápida (`hello_d3d9_triangle`), sin invertir trabajo en ella.
- **Licencia de redistribución de Metal Shader Converter (abierta):** verificar el texto exacto del `LICENSE` del paquete de Apple antes de empaquetar `libmetalirconverter.dylib` en un `.app` (aplica cuando un juego DX12 entre en implementación).

- **Pipelines, prewarm y empaquetado según NX2Apple:** ver [nx2apple-estudio.md](nx2apple-estudio.md).
