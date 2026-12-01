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

## Telemetría de rendimiento y semillas firmadas (para todos los juegos)

Ciclo que cierra el "Preparando el juego" sin reinstalar: los que prueban mandan lo que aprendieron, las semillas firmadas vuelven a todos. Detalle, privacidad, límites y comandos exactos de Cloudflare: [infra/telemetria-worker/README.md](infra/telemetria-worker/README.md).

- **Módulo genérico** `macky/telemetry.hpp` (+ `seed_update.hpp`, `ed25519.hpp`; código en `src/telemetry/`). Un juego lo activa con un `telemetry::Options` (`game_id` = nombre de su repo, `exe_path`, `state_dir`, `shader_cache_dir`, `coverage_dir`, `endpoint_url`, `seed_base_url`, `seed_public_key_hex`) y dos llamadas: `Install(options)` y `MarkCleanExit()` en la salida normal. Hace consentimiento una vez (NSAlert "telemetría de rendimiento", Sí/No, `telemetria.cfg`), ítem *Ayuda > Compartir datos de rendimiento* con marca, delta de pipelines P2 y de cobertura, cola de reintento en disco y envío al salir (≤ 3 s, la salida nunca espera más). Sin `endpoint_url` no pregunta ni envía. La subida exige consentimiento; la descarga de semillas firmadas no.
- **Worker único** `infra/telemetria-worker/` (multi-juego: `GAMES` en `wrangler.toml` se regenera de cada `data/exe_sha256.txt`). Bucket R2 `macky-telemetria`. Nada desplegado hasta que Esteban autorice los comandos del README.
- **Importar:** `tools/importar_datos_amigos --desde-r2 --juego <repo> [--apply]` (misma validación que los zips; S3 de R2 o wrangler; estado fuera del repo). Deja los datos en `<repo>/data/`. `tools/importar_telemetria_diaria.sh` lo hace a diario en una rama con `ctest` y fast-forward local; mismo script en GitHub Actions (`MACKY_MODO=pr`, ejemplo en `infra/telemetria-worker/github-actions-import.yml.example`).
- **Semillas:** `macky_semilla keygen|clave-publica|publicar` arma `version.json` + `.sig` (Ed25519) + `pso_manifest.tsv` + `exec.bin.gz` + `edges.txt.gz` desde `<repo>/data/`. La clave privada vive fuera del repo (0600) y la pública va en el juego. Misma firma y formato desde el Worker (hoy) o GitHub Releases de `macky-games` (mañana): cambia solo la URL base.
- **Reglas:** nunca se guardan IP, rutas ni identificadores personales; nada de claves, tokens ni R2 en el repo; los datos que llegan al repo son solo metadata (hashes, offsets, aristas), como pide la regla de base del org.
