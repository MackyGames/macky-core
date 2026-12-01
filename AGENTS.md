# macky-core

Primero lee las reglas generales del org en [`../AGENTS.md`](../AGENTS.md). Este archivo solo tiene lo propio de `macky-core`.

@../AGENTS.md

## Qué es

Runtime C++17 del que dependen los ports: traducción de CPU x86/x64 a ARM64 (recompilación estática con respaldo híbrido), shims de Win32 (`kernel32`, `user32`, `advapi32`, `dsound`, `dinput`, `winmm`) y DirectX (DDraw, D3D8, D3D9, DXGI/D3D12) sobre Metal. Headers C++17 puros en `include/macky/`, implementación en Objective-C++/ARC donde toca Metal o AppKit.

| Carpeta | Qué hay |
|---|---|
| `src/x86_recomp`, `include/macky/x86_*.hpp` | Intérprete, lifter y modo híbrido x86 de 32 bits |
| `src/x64_recomp`, `include/macky/x64_recomp/` | Ejecutor híbrido x64 y shims UCRT/kernel32 de 64 bits |
| `src/render_core`, `include/macky/gpu/` | Bridge D3D9, traductor de shaders SM1–3, DDraw, DXGI/D3D12 y backend Metal |
| `src/win32_shims` | Shims de Win32, VFS y `ConfigureGameSaveRoot` (`win32_vfs.hpp`) |
| `src/steam_bridge` | Conector Steam nativo sobre `steamclient.dylib` |
| `tools/` | `macky_recomp` (genera el `.dylib` nativo), `d3d9_bench`, `analyze_pe`, pruebas diferenciales |

## Por dónde empezar aquí

| Tarea | Lee primero |
|---|---|
| Qué falta o qué sigue | [KANBAN.md](KANBAN.md) |
| Arquitectura, traducción de CPU y fases | [PLAN.md](PLAN.md) |
| Diseño de DirectX sobre Metal | [docs/directx-arquitectura.md](docs/directx-arquitectura.md) y [docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md) |
| Medir rendimiento | [docs/medicion.md](docs/medicion.md) |
| Un síntoma que ya pudo salir en otro juego | [docs/sintomas.md](docs/sintomas.md) |
| Código de un referente (Wine, vkd3d, vkd3d-proton, DXVK, DXMT, MoltenVK, Proton, NotProton, cnc-ddraw, DDrawCompat, x86recomp, MacBox, nativeps5) | `referentes/<nombre>/`, clones de solo lectura fuera de git. `tools/referentes.sh` los clona o actualiza (agrega un repo nuevo a su lista). Se estudian mecanismos y se citan; nunca se compila ni se copia código de ahí |
| Conocimiento curado (DirectX, Metal, referentes, NX2Apple) | La KB de MackyGames en [knowledge/](knowledge/): `kb search "<tema>"` desde esta carpeta, igual en Claude Code y en Antigravity. Sin `kb`, lee su `INDEX.md` |

## Reglas de este repo

- **Metal 4 es la base** (macOS 26, solo Apple Silicon). `MACKY_GPU_LEGACY=1` vuelve al camino Metal 3 solo para comparar; borrarlo se confirma con Esteban ([docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md)).
- **Verificación antes de commitear:** `ctest --test-dir build --output-on-failure` en verde. Si tocaste GPU, córrelo también con `MTL_DEBUG_LAYER=1` (cero errores de validación) y con `MACKY_GPU_LEGACY=1`.
- **Lo usan varios juegos a la vez.** Las sesiones de `sims2-mac`, `aomretold-mac` y otros commitean aquí en paralelo: aplica la regla de [varias sesiones sobre el mismo repo](../AGENTS.md#cómo-trabajamos-sesiones-y-agentes) con especial cuidado.
- **Avisa a los juegos.** Cuando aterrice algo que un juego pidió, deja el hash y el resultado de `ctest` para que ese juego recompile.
- **`docs/sintomas.md` vive aquí pero es de todo el org:** cualquier repo agrega filas.
