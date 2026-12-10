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
| `src/formats`, `include/macky/formats/` | Lectores de formatos de archivo reutilizables (`macky::formats`): `DbpfArchive` (EA `.package`), `Bar` (BAR v6 del motor BANG), `ParseDxbc` / `ParseHlslc` (contenedor DXBC/DXIL y `.hlslc`). Pruebas con datos sintéticos; CLI de depuración `macky_formatos` |
| `src/boot_screen`, `include/macky/boot_screen.hpp` | Pantalla genérica "Preparando el juego": el juego pasa título, colores y un callback opcional para dibujar su logo; los textos vienen ya traducidos (`macky::L`). **Personalización total:** `Style::render` (`ScreenRenderer`, recibe `RenderTarget` BGRA + `State`) sustituye todo el dibujo genérico (fondo, distribución, fuentes, barra); vacío = dibujo genérico |
| `src/game_host`, `include/macky/game_launch.hpp`, `game_guest.hpp`, `game_input.hpp`, `x86_game_host.hpp`, `close_flow.hpp`, `sdl_cursor.hpp`, `prepare_screen.hpp`, `boot_screen_d3d9.hpp` | What every game's `main()` repeated, taken from Sims 2: `launch.cfg`, per-exe names, SDL input to `WM_*`, close flow, test-script hooks, services, the "Preparing the game" screen and the boot screen over D3D9. Guide: [docs/game-recipe.md](docs/game-recipe.md) |
| `src/shader_prep`, `include/macky/shader_prep.hpp` | "Preparando el juego" común (`macky::prep`): trabajos en paralelo, manifiesto de metadatos, caché negativa, memoria de caídas del compilador con tope de 60 s, identidad del traductor y del convertidor; caminos D3D9 (MSL) y DXIL. Guía: [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md) |
| `tools/` | `macky_formatos` (`bar list`, `bar extract`, `dxbc info`, `dbpf list`), `macky_recomp` (genera el `.dylib` nativo), `macky_sonda_audio` (un pitido por canal de un 5.1), `macky_sonda_pantalla` (pantalla completa nativa: `Direct` o `Composited`, [docs/modo-juego.md](docs/modo-juego.md)), `d3d9_bench`, `analyze_pe`, pruebas diferenciales |

## Por dónde empezar aquí

| Tarea | Lee primero |
|---|---|
| Qué falta o qué sigue | El Project [macky-core](https://github.com/orgs/MackyGames/projects/2) (repo `MackyGames/macky-core`): cada tarea es un sub-issue de una épica; reglas en *El tablero es GitHub Projects* del `AGENTS.md` raíz |
| Start the port of a new game (skeleton of `main()`, Sims 2 practices) | [docs/game-recipe.md](docs/game-recipe.md) |
| Arquitectura, traducción de CPU y fases | [PLAN.md](PLAN.md) |
| Portar un juego nuevo: qué hay y qué falta de su versión de DirectX | `knowledge/directx-versions/` (`ddraw-d3d7`, `d3d8`, `d3d9`, `d3d10-11`, `dxgi-d3d12`); `kb search "d3d9 gaps"` |
| Preparar shaders y caché de pipelines de un juego | [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md) |
| Diseño de DirectX sobre Metal | [docs/directx-arquitectura.md](docs/directx-arquitectura.md) y [docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md) |
| Preparar un clon, analizar un `.exe`, resumir un log, leer una función o correr pruebas con poca salida | [tools/README.md](tools/README.md): `tools/preparar.sh` y `tools/macky` |
| Medir rendimiento | [docs/medicion.md](docs/medicion.md) |
| Un síntoma que ya pudo salir en otro juego | [docs/sintomas.md](docs/sintomas.md) |
| Delegar a un experto | [agents/README.md](agents/README.md): 18 agentes, uno por carpeta (`agents/<nombre>/SKILL.md`). **Fuente única** para Claude Code (subagentes, por `.claude/agents` → `agents/` y `~/.claude/agents/macky`) y Antigravity (skills, por `.agents/skills.json` y `~/.gemini/config/skills.json`) |
| Código de un referente (Wine, vkd3d, vkd3d-proton, DXVK, DXMT, MoltenVK, Proton, NotProton, cnc-ddraw, DDrawCompat, x86recomp, MacBox, nativeps5, MetalHorizon, daisy) | `referentes/<nombre>/`, clones de solo lectura fuera de git. `tools/referentes.sh` los clona o actualiza (agrega un repo nuevo a su lista). Se estudian mecanismos y se citan; nunca se compila ni se copia código de ahí |
| Estudio de daisy (x86 → arm64 por adelantado, `.app` con todo adentro) | [docs/daisy-estudio.md](docs/daisy-estudio.md) |
| Referentes de GTA VI (VIvid, BareMetalVI, MetalVI, Mandy-MacOS, VIctory-macOS) | `../gta6-mac/referentes/<nombre>/`, mismas reglas; estudio de VIvid en [docs/vivid-estudio.md](docs/vivid-estudio.md) |
| Conocimiento curado (DirectX, Metal, referentes, NX2Apple) | La KB de MackyGames en [knowledge/](knowledge/): `kb search "<tema>"` desde esta carpeta, igual en Claude Code y en Antigravity. Sin `kb`, lee su `INDEX.md` |

## Reglas de este repo

- **Metal 4 es la base** (macOS 26, solo Apple Silicon). `MACKY_GPU_LEGACY=1` vuelve al camino Metal 3 solo para comparar; borrarlo se confirma con Esteban ([docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md)).
- **Verificación antes de commitear:** `ctest --test-dir build --output-on-failure` en verde. Si tocaste GPU, córrelo también con `MTL_DEBUG_LAYER=1` (cero errores de validación) y con `MACKY_GPU_LEGACY=1`.
- **Lo usan varios juegos a la vez.** Las sesiones de `sims2-mac`, `aomretold-mac` y otros commitean aquí en paralelo: aplica la regla de [varias sesiones sobre el mismo repo](../AGENTS.md#cómo-trabajamos-sesiones-y-agentes) con especial cuidado.
- **Avisa a los juegos.** Cuando aterrice algo que un juego pidió, deja el hash y el resultado de `ctest` para que ese juego recompile.
- **Antes de leer un log entero o correr pruebas a mano, usa `tools/macky log` y `tools/macky probar`.** Herramientas nuevas van en `tools/`, no en otro repo; las externas, fijadas en `tools/externas.lock`.
- **Lo reutilizable va aquí, no en el juego.** Lectores de formatos, preparación de shaders, pantallas de estado y herramientas los usan varios juegos: se escriben en macky-core y el juego deja solo lo propio (qué archivos lee, su logo, sus textos). Lo específico de una versión de DirectX va a `knowledge/directx-versions/`.
- **`docs/sintomas.md` vive aquí pero es de todo el org:** cualquier repo agrega filas.
- **El traductor de CPU es una base que cada juego adapta, en x86 y en x64.** `macky_recomp` (x86: estático, cobertura o la unión; x64: `.pdata` y lo que el juego aporte) no se impone igual a todos: cada juego prueba con su guion, elige el modo que le funciona, corrige los errores que reporta y manda a core solo lo que mejora el traductor para todos (con prueba y fila en `docs/sintomas.md`). Sims 2 sigue con su módulo de cobertura (decisión de Esteban, 2026-12-09).

## Caché compartida y semillas firmadas (para todos los juegos)

Ciclo que cierra el "Preparando el juego" sin reinstalar: los que prueban mandan lo que aprendieron, las semillas firmadas vuelven a todos. Detalle, privacidad, límites y comandos exactos de Cloudflare: [infra/cache-worker/README.md](infra/cache-worker/README.md).

- **Módulo genérico** `macky/shared_cache.hpp` (+ `seed_update.hpp`, `ed25519.hpp`; código en `src/shared_cache/`). Un juego lo activa con un `shared_cache::Options` (`game_id` = nombre de su repo, `exe_path`, `state_dir`, `shader_cache_dir`, `coverage_dir`, `endpoint_url`, `seed_base_url`, `seed_public_key_hex`) y dos llamadas: `Install(options)` y `MarkCleanExit()` en la salida normal. Hace consentimiento una vez (NSAlert "caché compartida", Sí/No, `cache_compartida.cfg`), ítem *Ayuda > Compartir caché de compilación* con marca, delta de pipelines P2 y de cobertura, cola de reintento en disco y envío al salir (≤ 3 s, la salida nunca espera más). Sin `endpoint_url` no pregunta ni envía. La subida exige consentimiento; la descarga de semillas firmadas no.
- **Worker único** `infra/cache-worker/` (multi-juego: `GAMES` en `wrangler.toml` se regenera de cada `data/exe_sha256.txt`). Bucket R2 `macky-cache`. Nada desplegado hasta que Esteban autorice los comandos del README.
- **Import:** `tools/importar_datos_amigos --desde-r2 --juego <repo> [--apply]` (same validation as the zips; R2's S3 API or wrangler; state kept outside the repo). It leaves the data in `<repo>/data/`. `tools/importar_cache_diaria.sh` does it on a `chore/cache-import-<date>` branch with `ctest` and opens a PR (it never touches `main`). The global daily run is `.github/workflows/cache-import.yml` (same script, `MACKY_MODO=ci`, one job per game in `GAMES`): it opens the PR in each game, merges it when its checks pass (the only auto-merge, Esteban's decision), clears the bucket and publishes the signed seed as a release `seed-<sha12>` per exe. Each line of `data/exe_sha256.txt`: `<sha256> [<edition> [<exe name>]]  # comment`.
- **Semillas:** `macky_semilla keygen|clave-publica|publicar` arma `version.json` + `.sig` (Ed25519) + `pso_manifest.tsv` + `exec.bin.gz` + `edges.txt.gz` desde `<repo>/data/`. La clave privada vive fuera del repo (0600) y la pública va en el juego. Misma firma y formato desde el Worker (hoy) o GitHub Releases de `macky-games` (mañana): cambia solo la URL base.
- **Reglas:** nunca se guardan IP, rutas ni identificadores personales; nada de claves, tokens ni R2 en el repo; los datos que llegan al repo son solo metadata (hashes, offsets, aristas), como pide la regla de base del org.

## Audio: DirectSound sobre CoreAudio (para todos los juegos)

`src/win32_shims/dsound_coreaudio.cpp`. Todos los búferes del juego se mezclan en 8 canales (FL FR C LFE Ls Rs Lb Rb; un búfer multicanal pone cada canal en su parlante según `dwChannelMask`) y salen por un `AudioQueue` de 44,1 kHz. Con reloj externo (el puente x86) la mezcla pasa por un FIFO que vacía el callback.

- **Dispositivo de 6 u 8 canales:** recibe los canales directos.
- **Dispositivo de 1 o 2 canales:** mezcla plana ITU (`Downmix`) mientras el juego solo mande FL/FR, idéntica bit a bit a la de antes. Si aparece algo fuera de FL/FR (centro, LFE, surround, fuentes 3D), los 8 canales pasan por el `AUSpatialMixer` de Apple como *ambience bed*, rendido en el callback con el tipo de salida del dispositivo (parlantes del Mac, audífonos, externos; sigue los cambios de dispositivo y del jack). Queda encendido 10 s después del último cuadro surround. Si el AU falla, vuelve a la plana sin cortar.
- **Interruptores:** `MACKY_AUDIO_ESPACIAL=0|1|auto` (`auto` por defecto; `1` pasa también el estéreo por el AU), `MACKY_AUDIO_ESPACIAL_SALIDA=speakers|headphones|external`. Al activarse deja una línea `[audio] espacial:` en stderr. `build/macky_sonda_audio` toca un pitido por canal de un 5.1 para oírlo. Detalle en [docs/sintomas.md](docs/sintomas.md) (sección de sonido).

## Huella de red del invitado x64 (iphlpapi)

`src/x64_recomp/x64_shims_iphlpapi.cpp` (`GetAdaptersInfo`, `GetAdaptersAddresses`, `GetIpForwardTable`, `SendARP`, `ws2_32!inet_addr`) arma las tarjetas con las **reales del Mac** (Wi-Fi, Ethernet, Thunderbolt Bridge): MAC, IP, máscara, puerta de enlace. El juego recibe la MAC real en `Address` (decisión de Esteban); **todo lo demás es privado**:

- **Logs:** una sola línea con tipos de tarjeta y valores enmascarados (MAC solo el OUI, IP como `a.b.x.x`). Ni MAC, ni IP, ni GUID completos van a stderr, a la consola de desarrollo, a `diag_export`, a `shared_cache` ni a la cobertura (prueba `TestIpHelper` lo verifica con valores sintéticos conocidos).
- **GUID de `AdapterName` / `NetworkGuid`:** `SHA-256(sal ‖ MAC)` truncado a 16 bytes (no reversible a la MAC). La sal son 16 bytes aleatorios, se crean una vez y viven en `~/Library/Application Support/MackyGames/net_id.salt` (0600, hex). Es estado local del usuario: no se sube, no entra al repo ni al bundle. Estable entre corridas; borrar el archivo cambia los GUID.
- **Sin tráfico:** `SendARP` responde con las direcciones del propio Mac o con la caché ARP del sistema; nunca envía paquetes.

## "Preparando el juego": primera corrida sin dolor (para todos los juegos)

Módulo `macky/prepare.hpp` (`src/prepare/prepare.cpp`, test `ctest -R prepare`). Cumple la "Regla de rendimiento" de `../AGENTS.md`: el juego identifica el exe por SHA-256, usa la cobertura del bundle unida a la local y recompila el módulo ARM64 con `macky_recomp` (helper dentro del bundle) en `~/Library/Application Support/MackyGames/<Juego>/`. Al repo y al bundle solo va metadata; **nunca un `.dylib`**.

- **Flujo:** `Preparer::Evaluate()` (rápido: promueve un build terminado en segundo plano, calcula el SHA-256, decide) -> si `plan.must_wait`, `Start()` + pantalla de progreso con `Poll()` + `Finish()`; si hay un módulo viejo válido, `Start()` en segundo plano y se activa **en el próximo arranque, nunca en caliente**.
- **Decisión (`Decide`, pura):** sin módulo / otro exe / otra ABI (`ModuleAbiVersion`) -> el juego espera (o el usuario elige "Jugar ya (más lento)": intérprete, el build sigue y se promueve después). Otra cobertura del bundle o `recompilar.flag` de las semillas -> arranca con el viejo y reconstruye detrás. La cobertura local crece en cada partida y por sí sola **no** dispara recompilar (sería recompilar en cada arranque); se une a la siguiente construcción. Sin cobertura en ningún lado -> intérprete (el juego graba cobertura al jugar). Un módulo sin `.meta` (hecho a mano) se adopta si su ABI y su hash de imagen coinciden.
- **Archivos:** módulo en `<state>/<nombre>.dylib` + `<nombre>.dylib.meta` (exe, huella de la cobertura del bundle, ABI); builds a `<módulo>.pending` + `.pending.meta`; `ActivatePending` renombra primero el módulo y luego el `.meta` (un corte entre ambos solo pide un build más; al revés bendeciría un módulo viejo). `.pending` sin `.meta`, o de otro exe/ABI, se descarta. `<state>/prepare/coverage` (unión) y `<state>/prepare/work` (objetos: un chunk sin cambios no se recompila).
- **Proceso hijo:** `macky_recomp --progress ...` con `nice 10`, un grupo de procesos propio (cancelar mata también a clang), `--jobs` = núcleos. Progreso por líneas `MACKY_PROGRESS <analyze|compile|link> n N` y callback `ProgressFn`. Si el juego se cierra mientras compila en segundo plano, el hijo termina solo, pero sin el `.meta` (lo escribe el hilo lector): el siguiente arranque descarta ese `.pending` y reconstruye reusando los objetos.
- **Compilador:** `DetectToolchain` usa `xcode-select -p` + `<dir>/usr/bin/clang++` + SDK (nunca ejecuta el shim `/usr/bin/clang++`, que abre el instalador de Apple) y pasa esa ruta al helper en `CXX`. Sin Command Line Tools: intérprete (o el módulo viejo), la pantalla explica por qué hacen falta y `RequestToolchainInstall()` lanza `xcode-select --install` (lo aprueba el usuario).
- **Pipelines:** el paso de `MetalBackend::PreparePipelines` corre dentro de `CreateDevice`, antes del primer cuadro y antes de que exista un dispositivo con el que dibujar. `macky::SetPipelinePrepareProgress(fn)` (en `d3d9.hpp`) entrega `n/N`; sims2-mac lo muestra en el título de la ventana. Desviación honesta: no hay barra de pipelines en la pantalla de arranque.
- **Empaquetado:** `macky_bundle_recomp(<target> COVERAGE_DIR <dir>)` (CMake) copia `macky_recomp` a `Contents/Helpers/` (lo firma ad-hoc ahí) y `COVERAGE_DIR` a `Resources/coverage/<sha256>/`. El generador no necesita prelude ni headers aparte: van dentro del C++ que emite el helper.
- Claves de texto nuevas: `macky.prepare.*` en `locale/*.strings` (marcadas por revisar en `locale/REVIEW.md`).

## Idiomas de la interfaz propia (para todos los juegos)

La interfaz de MackyGames (consola de desarrollo, caché compartida, exportación de diagnóstico, menús, selector de idioma, pantallas de estado de cada juego) se traduce con `macky/locale.hpp` (código en `src/locale/`). **No toca lo que el juego dibuja ni los `MessageBox` que el juego pasa a `host_dialog`**: esos textos son de EA.

- **Idioma:** variable `MACKY_LANG` (solo pruebas, no se guarda) > elección guardada en `~/Library/Application Support/MackyGames/<Juego>/idioma.cfg` (`language=<BCP 47>`) > el **primer** idioma de las preferencias de macOS mapeado a los del juego (`es-CO` → `es`, `zh-Hant-TW` → `zh-Hant`, `pt-PT` → `pt-PT`, `no` → `nb`; `MatchSupported`) > si no hay coincidencia, un selector nativo **una sola vez** que lista solo los idiomas del juego, cada uno en su nombre ("Español", "Deutsch", "日本語"), y guarda la respuesta. Reversible en *Ayuda > Idioma…* (aplica al próximo arranque; borrar `idioma.cfg` vuelve a seguir a macOS). El juego se configura con el mismo código (cada repo lo mapea a lo que su juego lee; ver el `AGENTS.md` del juego), así app y juego quedan en el mismo idioma.
- **API:** `macky::L("clave")` y `macky::L("clave", {a, b})` (posicionales `{0}`, `{1}`; `Arg::Fixed(x, n)` para decimales). El juego llama `macky::locale::Init({game_id, state_dir, supported})` **después de `SDL_Init`** (el selector necesita `NSApp`) y antes de instalar menús o diálogos, y `macky::locale::InstallMenu()` para el ítem *Idioma…*. Antes de `Init`, `L()` devuelve la clave.
- **Tablas:** `<código>.strings`, UTF-8, una por idioma, líneas `clave = valor` (`#` comentario; escapes `\n \t \\`). Las de macky-core están en `locale/` (claves con prefijo `macky.`) y se copian al `.app` en `Resources/locale/macky/` con `macky_bundle_locale(<app> GAME_DIR <carpeta del juego>)` (CMake); las del juego van en `Resources/locale/` (prefijo propio, p. ej. `sims2.`). Si falta una clave en el idioma actual cae al inglés y se registra una vez (`MissingKeys()`, línea `[locale] ... missing key`); si falta también en inglés devuelve la clave.
- **Agregar un texto:** (1) usa `macky::L("macky.<área>.<nombre>")` en el código, nunca una cadena fija; (2) agrega la clave a `locale/en.strings` y a **todos** los demás `<código>.strings` (un texto mal traducido es mejor que uno faltante: queda "por revisar"); (3) `ctest -R locale`. La prueba falla si una tabla no tiene las mismas claves que `en`, si los `{n}` no coinciden, si queda una llave suelta o si el código usa una clave que `en.strings` no tiene (`ValidateTables`, `MissingUsedKeys`; los juegos las llaman para sus propias tablas). Los textos largos con frases (consentimiento, avisos) usan `{0}`, `{1}` para que cada idioma ponga los datos donde le toque.
- **Agregar un idioma:** (1) añádelo a `Catalog()` en `locale.cpp` con su nombre propio; (2) crea `locale/<código>.strings` en macky-core y en el juego que lo soporte, copiando `en.strings` y traduciendo; (3) agrégalo en el mapeo del juego (en sims2-mac, `src/language.cpp`); (4) añade la fila a `locale/REVIEW.md` con estado `por revisar`. Los nombres de menú estándar (Ayuda, Visualización…) usan la palabra que macOS pone en ese idioma.
- **Revisión:** `locale/REVIEW.md` lista quién revisó qué; hoy todas las tablas están **por revisar** (las generó Claude, ninguna la ha leído un nativo).
- **Lenguaje del invitado (Win32):** `macky::SetGuestLcid(lcid)` (`win32_system.hpp`) hace que `GetUserDefaultLCID`, `GetSystemDefaultLCID`, `GetUserDefaultUILanguage`, `GetSystemDefaultUILanguage` y `GetThreadLocale` devuelvan el LCID del idioma elegido (por defecto `0x0409`, igual que antes). `GetLocaleInfo*`, `GetACP` y los nombres de locale siguen en en-US.
