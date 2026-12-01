# Estudio MacBox: qué sirve a `macky-store` y a `macky-core`

Estudio de `referentes/MacBox/` (aykhanium/MacBox, commit `35064f55dad52093df3dfcaa92418281a40f4526`) para decidir cómo se instala, prepara y lanza un juego en nuestra app de biblioteca. Los hechos de referencia, sin nuestras recomendaciones, están curados en [`knowledge/macbox/`](../knowledge/macbox/) (`kb search "macbox"`). Cada afirmación cita archivo del clon; lo que sigue de "Recomendación" es criterio mío.

## 0. Resumen

- **Qué es MacBox:** un lanzador de línea de comandos en Python (~600 líneas en `scripts/`) para correr **un solo juego** (`game_scarlett_master.exe`, perfil `series-x`) con un motor externo, el proyecto **Halfwave** (Rust, `halfwave50/VIctory-macOS-halfwave50`, ver `engine.lock.json`). No es un lanzador general ni una tienda.
- **Qué motor usa:** el juego corre como código x86-64 de Windows bajo **CrossOver Wine 26.3 parcheado + Rosetta 2 + D3DMetal 4.0 beta 3** (Apple GPTK). Fuente: `README.md` "Requirements" y `THIRD_PARTY.md`. El README aclara que el lanzador en Python "no hace al motor nativo ARM64". Es lo contrario de nuestro enfoque.
- **Cómo lo obtiene:** solo el motor es un `git fetch --depth=1` de un commit fijado. Wine parcheado, LLVM-MinGW y DXC **los trae el usuario** (`--wine`, `--toolchain`, `--dxc`) y MacBox los copia; no los descarga ni los distribuye (`scripts/macbox.py`, `THIRD_PARTY.md`).
- **Otros repos citados (no clonados):** `https://github.com/halfwave50/VIctory-macOS-halfwave50` (motor, commit `0351832a…`), `https://github.com/Marvisak/VIctory`, `https://github.com/pragyaangaur/VIctory-macOS` (upstreams de Halfwave), `https://github.com/mstorsjo/llvm-mingw` (toolchain), `https://github.com/microsoft/DirectXShaderCompiler` (DXC), `https://www.codeweavers.com/crossover/source` (Wine). Commit histórico de MacBox con el motor XCL: `1c3082b56d1aa2199105dfe37ae50f520639d34c`.
- **Lo más valioso para nosotros no es el motor sino la disciplina:** pin verificable, import atómico, estado fuera del repo, cerrojo contra operaciones simultáneas, `doctor` que lista todos los problemas, bitácora por corrida con manifiesto JSON, y un reporte de validación que separa lo medido de lo no probado.

## 1. Setup y primera corrida

**Qué hace MacBox**

| Tema | Mecanismo | Evidencia |
|---|---|---|
| Pinning del motor | Commit de 40 hex + SHA-256 de `Cargo.lock` y de `play-main-mac.sh`; lock validado antes de usarse | `engine.lock.json`, `scripts/engine.py` (`_validate_lock`) |
| Obtención | Se baja a un directorio temporal, se verifica y recién entonces se renombra a `sources/halfwave-<commit>`; si falla, no queda nada instalado | `scripts/engine.py` (`ensure_engine`) |
| Verificación | HEAD == pin, `git status` limpio incluyendo no rastreados, hashes de dos archivos; **solo informa, nunca hace reset/clean** | `scripts/engine.py` (`verify_engine`) |
| Seguridad del fetch | `core.hooksPath=/dev/null`, `fsmonitor=false`, sin submódulos | `scripts/engine.py` (`_git`) |
| Firmas | **No hay.** Confía en el hash de commit y en SHA-256 | mismo archivo |
| Runtime | Lista fija de archivos por componente, sello `.victory-patches` == `wine_patch_sha256`, `CFBundleVersion` de D3DMetal == pin | `scripts/runtime.py` |
| Import | Copia con symlinks, reescribe dylibs (`otool -L`, `install_name_tool`, `codesign` ad hoc solo a las copias cambiadas), revalida, renombra atómicamente; si `runtime` ya existe, solo valida | `scripts/runtime.py` |
| Chequeos de entorno | **Solo `Darwin` + `arm64`.** macOS, Rosetta, Metal y espacio en disco están en el README pero **no se comprueban** | `scripts/macbox.py` (`main`) |
| Progreso | Ninguno: `print` del final y la ruta del log. Sin barra, sin pasos | `scripts/macbox.py` |
| Errores | Una línea `MacBox: <mensaje>`, salida 1; `doctor` junta todos los problemas | `scripts/macbox.py` |
| Pasos del usuario | `setup` → `build` (Cargo) → `run`. Tres comandos y requisitos manuales (Rust 1.98.1 + target) | `README.md` "Set up" |

**Nosotros hoy:** `macky-store/PLAN.md` define biblioteca, importador (verifica "la presencia de los activos requeridos") y lanzador con `NSWorkspace`. "Preparando el juego" existe como concepto (`docs/nx2apple-estudio.md` §1.3, `docs/medicion.md`); no hay manifiesto de versión de medios ni chequeos previos en el plan de la tienda.

**No aplica:** Wine, prefijo, Rosetta, D3DMetal, reubicación de dylibs, paso `build` con Cargo, dependencias que trae el usuario. Nuestro `.app` lleva `macky-core` dentro y el único artefacto local es el `.dylib` de `macky_recomp`.

**Brecha y recomendación**

1. **Verificar los medios contra un manifiesto de versión conocida**, igual que `engine.lock.json` pero del lado del jugador. `macky-store` calcula SHA-256 de los archivos clave del juego importado (el `.exe` y los datos que determinan direcciones y formatos) y los compara con una tabla por juego (`<juego>-mac/`, fuera de git si contiene hashes de datos propietarios; los hashes solos no son contenido protegido, a confirmar con Esteban). Si no coinciden, decir qué versión es y que no está soportada, antes de gastar minutos en "Preparando". Es la lección más directa de MacBox.
2. **Hacer la corrida atómica y reanudable:** "Preparando el juego" escribe en `<destino>.partial` y renombra al final, como `ensure_engine` y `import_runtime`. Un cierre a mitad no deja un estado a medias que el chequeo dé por bueno.
3. **Agregar los chequeos que MacBox deja sin hacer**, antes de empezar: macOS ≥ 26 (Metal 4 es base, `macky-core/AGENTS.md`), Apple Silicon, espacio libre estimado para el `.dylib` y los archivos de shaders (más margen), y que `~/Documents/Games` esté disponible. Una pantalla con todos los problemas a la vez (patrón `doctor`), cada uno con su acción.
4. **Progreso real:** pasos nombrados (verificando medios, generando código nativo, compilando shaders) con porcentaje; es lo que a MacBox le falta y lo que `PipelinePrewarmer` ya puede reportar (`docs/dxmt-metal4-estudio.md`, `PrewarmAsync(..., done)`).
5. **Firma:** nosotros firmamos el `.app` con Developer ID, que es una garantía mayor que el hash sin firma de MacBox. No copiar su modelo de confianza; ver la nota del `.dylib` generado localmente en `docs/nx2apple-estudio.md` §3.2.

## 2. Dónde se guarda todo

**Qué hace MacBox**

- Todo en `~/Library/Application Support/MacBox` (o `MACBOX_HOME` / `--home`): `sources/halfwave-<commit>/`, `runtime/`, `cache/`, `data/` (partidas), `wineprefix/`, `logs/`, `config.json`, carpetas de pruebas aparte. El juego queda donde el usuario lo tenga; solo se guarda su ruta. Fuente: `scripts/macbox.py`, `README.md` "Set up".
- **Se niega a escribir estado dentro del repo** (`main`: "Keep MacBox state outside the repository").
- `config.json` se escribe con archivo temporal + `replace`; las operaciones que mutan toman `flock` exclusivo y fallan con mensaje claro si hay otra en curso (`exclusive`).
- **Migración:** `setup --state-from` copia `cache`, `data`, `wineprefix` de una instalación vieja, rechaza si ya existe estado, si hay Wine/juego corriendo o si hay symlinks que apuntan fuera; el README manda conservar la instalación original (`copy_state`). `docs/validation.md` compara SHA-256 de todo lo copiado.
- **Desinstalación:** no existe. No hay comando, ni garbage collection: cada pin deja su carpeta `sources/halfwave-<commit>`.
- **iCloud:** no aparece en el repo. Las partidas viven en Application Support, que no se sincroniza.
- **Actualización del motor sin romper partidas:** cambiar el pin crea otra carpeta de motor y reutiliza `cache/`, `data/` y `wineprefix/` del mismo estado. No hay versión de esquema ni invalidación de caché entre pins, y `import_runtime` no reemplaza un runtime existente: si cambia el pin de Wine, `validate_runtime` falla y no hay camino de actualización.

**Nosotros hoy:** `ConfigureGameSaveRoot` (`include/macky/win32_vfs.hpp`, `src/win32_shims/win32_vfs.cpp:1105`) ya separa partidas en `~/Documents/Games/<Juego>/` y cachés en `~/Library/Application Support/MackyGames/<Juego>/`, y aplica "Keep Downloaded" una sola vez por Mac con marcador fuera de iCloud, sin pelear con el usuario si lo desmarca. **En esto vamos por delante de MacBox**: su dato más importante (las partidas) queda en una carpeta no sincronizada y sin plan de desinstalación.

**Brecha y recomendación**

6. **Versión de esquema del estado:** un archivo `state-version` en `app_support_dir` (no en iCloud) para migrar o invalidar cachés cuando cambie `macky-core`. MacBox no lo tiene y es su hueco más claro. Se acopla con la clave del archivo de pipelines (`metal_pipelines_v<N>`, `docs/dxmt-metal4-estudio.md`).
7. **Desinstalación y limpieza en `macky-store`:** "Quitar juego" borra el `.app` y la caché de `Application Support`, y **pregunta aparte** por las partidas en `~/Documents/Games/<Juego>/` (por defecto se conservan). Una acción "Liberar espacio" borra solo las cachés regenerables, porque "Preparando el juego" las reconstruye. Con los `.app` por juego esto es seguro; MacBox deja esa tarea al usuario.
8. **Cerrojo por juego:** `flock` sobre un archivo en `app_support_dir` para que no corran dos "Preparando" ni una limpieza mientras se juega. Corta, barata y cubre el caso de doble clic en `macky-store`.
9. **Importar partidas ajenas** (de una instalación en Windows o de otra Mac) con el patrón de `copy_state`: copiar a temporal, validar, renombrar, **nunca reemplazar** partidas existentes. Encaja con "Gestor de Partidas y Mods" de `macky-store/PLAN.md`. Hecho propio de nosotros: la copia de seguridad debe ser un `.zip` en una carpeta elegida por el usuario, no una segunda copia dentro de Documents.

## 3. Lanzamiento, perfiles, diagnóstico y actualizaciones

**Qué hace MacBox**

- **Perfil único y fijo** (`series-x`, 1920×1080, escala 0.5, log `info`, `VICTORY_KEYS` vacío) aplicado con `setdefault`: lo que el usuario ya definió gana, incluso un valor vacío (`configured_environment`). No hay perfiles por juego.
- **Entorno aislado:** quita variables heredadas de compilación (`CC`, `RUSTFLAGS`, `CARGO_TARGET_*`…) y fija `WINEPREFIX`, `WINEDEBUG=-all`, `ROSETTA_ADVERTISE_AVX=1`, `WINEDLLOVERRIDES`, `DYLD_FALLBACK_LIBRARY_PATH` (`scripts/runtime.py`, `environment`). Los argumentos se pasan como argv, sin shell.
- **Diagnóstico:** cada corrida escribe `logs/<UTC>-<pid>-<etiqueta>.log` y un `.json` con commit, comando, entorno filtrado y código de salida; la ruta se imprime **antes** de arrancar (`run_logged`). Los logs no se suben nunca (`docs/validation.md`).
- **Control del proceso:** sesión propia, `SIGTERM` al grupo y `SIGKILL` a los 15 s; termina aunque un `wineserver` herede la salida.
- **`run --dry-run`** imprime comando y entorno sin lanzar; `engine -- <args>` reenvía al motor.
- **Actualizaciones:** solo al cambiar `engine.lock.json`, como cambio explícito con validación propia (`CONTRIBUTING.md`).

**Nosotros hoy:** variables de entorno de `macky-core` (`MACKY_GPU_LEGACY`, `MTL_DEBUG_LAYER` en `macky-core/AGENTS.md`), medición en `docs/medicion.md`; no hay formato de bitácora común por juego en `macky-store`.

**No aplica:** `WINEPREFIX`, `WINEDLLOVERRIDES`, `ROSETTA_ADVERTISE_AVX`, rutas `Z:\`, escenificar `dxcompiler.dll`/`libunwind.dll`, `build` previo a `run`.

**Brecha y recomendación**

10. **Bitácora por corrida con manifiesto**, como `run_logged`: `~/Library/Logs/MackyGames/<Juego>/<UTC>-<pid>.log` + `.json` con versión de `macky-core`, hash de medios verificado, `MACKY_*` activas y código de salida. Un botón "Copiar diagnóstico" en `macky-store` los empaqueta **con las rutas personales sustituidas** (`$HOME`). Nada se sube solo; NX2Apple rechazó la telemetría por defecto y MacBox tampoco la tiene (`docs/nx2apple-estudio.md` §5).
11. **Perfil por juego en un `config.json` junto al estado**, con la misma regla de `setdefault`: lo que el jugador ya fijó no se pisa. Solo si el juego tiene opciones reales (resolución, escala); no inventar perfiles que no tienen nada que decidir.
12. **Actualizar `macky-core` en un juego ya preparado:** al cambiar la versión de esquema (punto 6), `macky-store` ofrece "Actualizar" que repite "Preparando el juego" con la misma pantalla, **dejando las partidas intactas**. Primero la comprobación (`doctor`), después el cambio atómico. Un `--dry-run` equivalente (imprimir qué rutas y qué caché se tocarían) sirve para pruebas y para el soporte.

## 4. UX del lanzador para alguien no técnico

MacBox no está pensado para eso, y no lo disimula: pide Rust, un Wine ya parchado y tres comandos en Terminal. El `README.md` lo declara "Experimental software". Lo que sí es aprovechable:

| Qué hace bien | Cómo aplicarlo en `macky-store` |
|---|---|
| `doctor` lista **todo** lo que falta a la vez y termina con una línea "Ready" | Pantalla "Revisar juego" con una lista de comprobaciones, cada una con su acción (relinkear medios, liberar espacio, actualizar macOS) |
| Error en una línea con prefijo fijo, sin traza | Mensaje humano de una frase + qué hacer + "Copiar diagnóstico". Sin código de salida en pantalla |
| `Play MacBox.command` espera Enter si falló, para que la ventana no desaparezca | En una app no hay terminal: si el juego se cierra con error, `macky-store` muestra un aviso con el log, no vuelve en silencio a la biblioteca |
| Reporte de validación honesto: separa lo medido, lo omitido y lo no probado (`docs/validation.md`) | Misma disciplina en el estado "Jugable" del catálogo: no prometer FPS que no se midieron (`docs/medicion.md`) |
| No promete lo que no sabe ("no establece rendimiento ni compatibilidad") | Etiquetas de estado por juego (Jugable / Con fallos / En pruebas) con la fecha y la Mac de la última verificación |

Lo que **no** es modelo: el flujo de tres comandos con compilación local, la pantalla vacía durante minutos sin progreso, y la ausencia de desinstalación.

## 5. Resumen de recomendaciones

| # | Para | Recomendación | Prioridad |
|---|---|---|---|
| 1 | `macky-store` | Verificar SHA-256 de los medios contra un manifiesto por juego antes de preparar | Alta |
| 2 | `macky-store` | "Preparando el juego" atómico (`.partial` + renombrar) y reanudable | Alta |
| 3-4 | `macky-store` | Chequeos previos (macOS ≥ 26, espacio, Documents) en una sola pantalla, con progreso por pasos | Alta |
| 6 | `macky-core` | `state-version` en `app_support_dir`, atada a la clave de caché | Media |
| 7-8 | `macky-store` | "Quitar juego" que pregunta por las partidas, "Liberar espacio", `flock` por juego | Media |
| 9 | `macky-store` | Importar y respaldar partidas con copia a temporal + validación, nunca reemplazar | Media |
| 10 | `macky-core`/`macky-store` | Bitácora por corrida (`.log` + `.json`) y "Copiar diagnóstico" sin rutas personales | Media |
| 11-12 | `macky-core`/`macky-store` | Perfil por juego con `setdefault`; actualización del core con la misma pantalla | Baja |

## 6. Qué NO copiar y licencias

- **Código de MacBox:** el lanzador nuevo es **GPL-3.0-or-later** (`LICENSE`, `THIRD_PARTY.md`); la versión histórica, **GPL-2.0-only**. No se copia código, solo se estudian mecanismos y se citan. Los patrones de arriba (pin, `.partial`, `flock`, bitácora) son ideas generales, reimplementadas desde cero.
- **Halfwave:** declara GPL-3.0-or-later, **pero excluye `bcpack-tables.bin`** de su licencia (`THIRD_PARTY.md`, "BCPack table exception"). No se vendorea ni se usa; MacBox deja claro que traer el proyecto no aclara ese derecho.
- **D3DMetal 4.0 beta 3:** propietario de Apple (GPTK), de términos aparte, **lo trae el usuario y no se redistribuye**. Nosotros no lo usamos y `docs/directx-arquitectura.md` ya lo marca como bloqueado por licencia. CrossOver y sus parches: fuente de CodeWeavers, tampoco se incluyen.
- **El modelo "el usuario trae el runtime":** existe en MacBox por su situación de licencias. No lo adoptamos: nuestro `.app` es autónomo y el jugador solo aporta sus medios.
- **Sin confianza por firma:** MacBox verifica con hashes, no con firmas; no copiar eso como garantía. Nosotros firmamos con Developer ID.
- **Reglas de repo que sí coinciden con las nuestras:** ningún activo de juego en git, ni credenciales ni bitácoras personales; `.gitignore` de MacBox bloquea contenedores de juego, `*.exe`, `*.dll`, `*.dylib` (`.gitignore`, `AGENTS.md`).

## 7. Límites de este estudio

Solo se leyó el repositorio (no se ejecutó nada ni se clonó Halfwave). La comparación de rendimiento y compatibilidad de MacBox viene de su `docs/validation.md`, medida en un M5 Max con macOS 27.2, y no se extrapola a otras Macs. Qué hace Halfwave por dentro no se estudió; no es parte de la pregunta.
