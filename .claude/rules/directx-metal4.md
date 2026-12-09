# Decisiones cerradas de DirectX y Metal 4 (`macky-core`)

Resumen de las decisiones arquitectónicas acordadas (detalle completo en `docs/directx-arquitectura.md` y `docs/dxmt-metal4-estudio.md`).

## Reglas de plataforma y arquitectura
- **Metal 4 (macOS 26+) es la base** para `render_core/gpu/` y la ruta por defecto de `metal_backend.mm`. `MACKY_GPU_LEGACY=1` conserva Metal 3 solo para comparar; no borrar el camino legacy sin confirmación de Esteban.
- **Una sola capa directa a Metal:** sin Wine, sin Rosetta 2, sin MoltenVK y sin `D3DMetal` (propietario, no redistribuible y atado a Wine/Rosetta). De Apple solo se usa **Metal Shader Converter** (nativo ARM64) para DXIL (D3D12) en la fase AOT.
- **Headers C++17 puros + implementación Objective-C++/ARC** (no `metal-cpp`). `include/macky/gpu/` nunca expone enums de Direct3D ni tipos de Objective-C/Metal.
- **`d3d9_device.cpp` está congelado como demo** (`hello_d3d9_triangle`): no invertir trabajo en él. El D3D9 real de los juegos vive en `x86_d3d9_bridge.cpp` + `metal_backend.mm` + `d3d9_shader_translator.cpp`.

## Reglas técnicas obligatorias en GPU / shaders
- **Compilación MSL con `MTLMathModeSafe` siempre activo** (evita z-fighting por contracción FMA en superficies casi coplanares, equivalente a `defuseFma` de DXMT).
- **Invalida el caché cuando cambie la salida del traductor:** cualquier cambio en el MSL emitido por `d3d9_shader_translator.cpp` debe subir `kTranslatorVersion`, y cualquier cambio en `macky::ir` debe subir `kIrVersion`.
- **Trampas conocidas de Metal 4 (ya resueltas, no reintroducir):**
  - `CAMetalLayer.residencySet` es `nil` hasta asignar `layer.device`: asignar `device` antes de registrar el `residencySet` en la `MTL4CommandQueue`.
  - `newArchiveWithURL:` puede lanzar `EXC_BAD_ACCESS` en archivos corruptos/truncados: validar tamaño + checksum antes de abrir un `MTL4Archive`.
- **Caps honestos:** nunca anunciar en `D3DCAPS9` / `CheckDeviceFormat` una capacidad que no exista en GPU, pero verificar siempre el impacto en `Sims2EP9.exe` (p. ej. `VertexProcessingCaps = 0x13B` y `MaxActiveLights = 8` son obligatorios para HW T&L y nivel High en `Graphics Rules.sgr`).
- **Tests con `-UNDEBUG`:** todo nuevo ejecutable de prueba en `CMakeLists.txt` debe compilar con `-UNDEBUG` para que `assert()` no desaparezca en Release.

## Política de referentes
- **Clones locales en `referentes/`** (gestionados por `tools/referentes.sh`): se estudian mecanismos y se citan; nunca se compila ni se copia código LGPL/GPL (Wine, wined3d, vkd3d, DXMT > v0.80) dentro del binario estático.
- **Referentes con licencia permisiva (zlib / MIT / Apache-2.0)** útiles para contrastar D3D9 → Metal y FFP: `athei/mtld3d` (zlib), `dfdgsdfg/dxmt9` (MIT), `doitsujin/dxvk` (zlib), `icculus/mojoshader` (zlib). Las pruebas `dlls/d3d9/tests/` de Wine sirven solo como oráculo externo (`.exe` aparte).
