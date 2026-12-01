# Estudio NX2Apple: qué reimplementar en `macky-core`

Estudio pedido por la regla de rendimiento del `AGENTS.md` de la raíz del org (`MackyGames/AGENTS.md`, bullet "NX2Apple es la guía para pipelines…"; ver también [la regla en macky-core](../AGENTS.md#regla-de-rendimiento-la-traducción-no-cuesta-de-más)). La meta es decidir, no resumir: cada punto dice qué hace NX2Apple, qué hacemos hoy, la brecha y qué haría yo. Prioridad: lo que sirve a *The Sims 2* (D3D9, x86 de 32 bits).

La base de conocimiento (`kb`) no cubre cachés de Metal ni recompilación; esto sale solo de las fuentes de abajo y del código de `macky-core`.

## Fuentes (solo lectura)

| Alias | Ruta | Qué es |
|---|---|---|
| `NXA` | `~/GitHub/personal-projects/NX2Apple` | Lanzador y empaquetado (SwiftUI, Qt, shell iOS) alrededor de nxnative. No contiene el motor: `AGENTS.md`, "Layout". Las copias `-main`, `-base`, `-pr1471`, `-1518` y `-1546` solo cambian parches de juegos, audio y texturas (`patches/0073`, `0074`); nada de pipelines ni CPU |
| `ENG` | `~/Library/Application Support/NX2Apple/engine/34a7b06a96d9…-5238bc98ae48/` | Motor nxnative (MIT, seedds) en la versión más nueva en disco (28 nov). La otra versión (`99224562…`, 20 nov) dice lo mismo en estos temas con menos detalle |
| `MNG` | `~/Library/Application Support/NX2Apple/upstreams/macnativegames/` | MacNativeGames (MIT): otro motor que el lanzador puede usar. Trae **un juego de Windows x86** (`windows_games/ra2`, Red Alert 2) |
| `X86R` | `MNG/windows_games/ra2/third_party/x86recomp/` | x86recomp (MIT, JTM-rootstorm, commit `1c90fe3` + cambios de MNG): recompilador estático x86/x64 → C++ con runtime Win32. Es el par más cercano a nuestro `x86_recomp` |
| nxkit | `~/Library/Application Support/NX2Apple/nxkit/0.16.11/` | Solo binarios (`nxb`, `nxkit-host`, `MANIFEST.json`). Según `NXA/BUILDING.md` ("nxkit (Beta)") es un constructor en Rust con runtime propio, solo Mac, macOS 26+, que se actualiza solo con releases firmados Ed25519. Sin código local: no se estudió más |

**Aclaración clave.** NX2Apple no traduce CPU: el Switch ya es ARM64. Su "recompilación" es un reescritor de binarios ARM64 (`ENG/AGENTS.md`, primer punto; `ENG/docs/reference/rewriter.md`). Para CPU x86 lo que nos sirve es `X86R`, que vive dentro del mismo ecosistema.

---

## 0. Resumen y orden recomendado

1. **Corregir el diseño del archive de `metal_backend.mm` (Sims 2, ya).** Hoy guardamos *segmentos* `MTLBinaryArchive`, se los pasamos **todos** a cada pipeline y borramos los más viejos pasados 64. NX2Apple y MNG demuestran que eso escala mal (cada archive que se le pasa a Metal se consulta) y borrar viola la regla "nunca se expulsa nada". Reemplazo: lista por usuario `pso_user.tsv` + paso de preparación paralelo antes del primer cuadro + archivos de archive **con índice `.keys`** y compactación por niveles. Detalle en [§1](#1-pipelines-y-shaders).
2. **Pipelines base de Metal 4 + especialización, con clave normalizada.** Compilar una vez el pipeline sin formatos de color ni blending (3–5 ms) y especializarlo en microsegundos. Normalizar la clave (blend apagado → factores en cero, RT sin formato → sin máscara). Evaluar *vertex pulling* para sacar el layout de vértices del pipeline.
3. **Robustez del archive.** Cada error que NX2Apple documentó es un crash o un tirón que nos va a pasar: validar el Mach-O antes de abrir, borrar archivos que Metal rechaza (cambio de versión mayor de macOS), no compilar mientras se serializa, limpiar las carpetas `gpuarchiver-*`, invalidar por bytes de librería y no por versión del traductor.
4. **CPU: tomar de x86recomp lo que nos falta.** Lista de funciones y tablas de salto por SHA-256 del `.exe` (complementa el mapa de cobertura), barreras `GuestSyncPoint` para el orden de memoria, x87 exacto como oráculo, y parches localizados por huella de función para las versiones del `.exe` de las expansiones de Sims 2. Más una "semilla de build" local para re-enlazar tras actualizar `macky-core` sin volver a leer el disco del juego.
5. **Diagnóstico medible.** Una línea de resumen cada 300 cuadros con esperas de pipeline, `[RED]` para lo no implementado, registro único de variables de entorno, y un banco de pruebas por ruta de juego con variantes, medianas y grabación de entrada.

Empaquetado (host como ejecutable del bundle, datos en bundles anidados, firma) va en [§3](#3-empaquetado-y-distribución); no bloquea a Sims 2 hoy.

### Corrección a la regla de `MackyGames/AGENTS.md`

El bullet de NX2Apple (sub-bullet 3) dice "un único archive de pipelines regenerado desde la lista". **No es lo que hace nxnative en el dispositivo.** Archive único solo hay en el que se hace *offline* con `metal-tt` + `metal-pack` y se empaqueta (`ENG/docs/development.md`, "The pipeline archive made offline"). En el Mac del usuario escribe **un archivo por vaciado** (`NNNNN-<n>.mtl4a`), cada uno con su índice `.keys`, y los compacta por niveles (`development.md`, "Pipeline bases and the pipeline archive", párrafos 3–4). MNG hace algo parecido con 8 pipelines por archivo (`MNG/docs/first-launch-shaders.md`, "管线存档"). Lo que sí es cierto: un objeto archive se escribe **una sola vez** (Metal no re-serializa), así que nunca se acumula sobre un archive abierto. Sugiero ajustar ese bullet cuando se implemente el punto 1.

---

## 1. Pipelines y shaders

### 1.1 Qué hace NX2Apple

**Listas de prewarm** (`ENG/docs/development.md`, "Prewarm lists"):
- `pso_user.tsv`, junto a las partidas. Solo crece: una línea por shader (`S`), pipeline de render (`R`, hex de la clave `pso_skey`), compute (`C`) o mesh (`M`). Se escribe cuando el juego pide algo que no estaba.
- `dm/games/<id>/pso_manifest.tsv`: la **semilla** en el repo, misma sintaxis, se precalienta antes que la del usuario. Solo claves de contenido, sin código: una lista grabada en un equipo sirve en cualquier otro.
- Al cargar se descartan duplicados y claves cuyo shader no existe en esta versión del juego (listas viejas tras una actualización); la línea `prewarm done` los cuenta.
- La fila se escribe **cuando el draw la pide**, no cuando termina de compilar (`ENG/docs/reference/shaders.md`, "A pipeline a hybrid draw stood in for listed only once built", `demand_record`). Así un cierre del juego a mitad de compilación no pierde la fila.
- La clave se **normaliza**: blend apagado borra los factores y un RT sin formato borra su máscara. Se aplica a claves vivas y a filas viejas al leerlas (`shaders.md`, "Pipeline keys omit unused colour state", `pso_key_norm`).
- Buzón comunitario: `scripts/merge_prewarm_seeds.py` fusiona listas enviadas por jugadores, revisa SHA-256 y claves, y hace commit por juego (`development.md`, "Prewarm lists"). MNG pide permiso al jugador una vez y envía filas por HTTPS (`MNG/README.md`, "Let's maintain the shader list together").

**Paso de preparación** (`development.md`, "The prepare step"):
- Con ventana, la primera entrega de comandos (`mtl_sub_begin`) espera a que **todas** las filas estén compiladas (`warm_prepare` en `dm/gfx/nvn/nvn_mtl.m`).
- Hilos = núcleos del equipo (`hw.activecpu`), QoS *user-initiated*. Una tarea = un shader, un compute o **todos los pipelines de un par de shaders** (comparten base, así ningún hilo compila la misma base dos veces).
- Corre **en cada arranque**, sin sello de "ya preparado": un sello saltaría el paso justo cuando el sistema borró la caché de Metal (actualización de macOS).
- La pantalla "Preparing shaders" sale solo si lleva más de 0,5 s **y** falta 0,3 s o más. Con caché caliente tarda menos de un segundo y no aparece.
- Escala 3–7× con los hilos, no lineal: el servicio compilador de Metal es compartido.

**Bases y archive** (`development.md`, "Pipeline bases and the pipeline archive"):
- Pipelines por `MTL4Compiler`. Una **base** deja sin especializar los adjuntos de color (formato, blending, máscara). Cada pipeline real sale de su base por especialización: unos µs contra 3–5 ms. Metal 4 no pide formato de profundidad/stencil, así que una base sirve para todos.
- Excepción: un pipeline que rasteriza **sin fragment** va por `MTLDevice` (Metal 4 exige fragment con rasterización).
- Cada vaciado tiene su propio compilador y serializador ("periodos", `ArchEpoch`). Un vaciado no espera a nadie: el periodo viejo se escribe cuando sus compilaciones vuelven (`shaders.md`, "A compile that does not return stalls every flush and draw"). Motivo medido: serializar mientras otro hilo compila **crashea Metal** (3 de 3 corridas en una prueba; 0 de 118 con periodos).
- El serializador debe capturar **solo binarios**; con descriptores también, no escribe nada y no da error.
- Cada archivo lleva un índice `<archivo>.keys` con la clave de cada pipeline. Al arrancar se leen todos los índices y la búsqueda le pregunta **solo al archivo que tiene el pipeline**; un fallo no le pregunta a ninguno.
- Compactación por niveles (menos de 8, 64, 512, hasta 2.000 por archivo): cuando un nivel pasa de 8 archivos, se recompilan sus bases **desde las funciones originales** (importar desde archives viejos crashea Metal, issue #342) y se escriben en archivos de 2.000.
- Barrido: si un arranque pidió todo lo que puede necesitar y un archivo no aportó nada, se mueve a obsoletos. La clave incluye los bytes de las librerías, así que un cambio de traductor o de macOS deja pipelines inalcanzables (`arch_sweep`).

**Pipelines suplentes ("hybrid")** (`development.md`, "Hybrid pipelines"): si falta un pipeline y no hay base, el draw usa el pipeline *pulling* de su par (lee los vértices por un bloque de layout por draw, sin descriptor de vértices) mientras el pipeline exacto se compila en segundo plano. Los dos calculan las mismas posiciones, sin parpadeo ni *z-fighting*. Sin suplente, compila y espera. En régimen estable el tiempo de GPU es igual con y sin suplentes (8,98 ms ambos en BotW).

**Archive hecho offline** (`development.md`, "The pipeline archive made offline"): `metal-tt` compila un script de pipelines por arquitectura de GPU (`applegpu_g18p`…), en grupos de 1.000 que se unen con `metal-pack`. La clave de caché son los **bytes de cada librería**, la GPU, la plataforma, el macOS mínimo y la versión de `metal-tt`, no la versión del traductor (`shaders.md`, "Offline pipeline archive rebuilt after a chain-only update"). Un pipeline que el compilador de Apple no puede codificar se aísla partiendo el grupo a la mitad y queda para el dispositivo (`shaders.md`, "A base the GPU compiler cannot encode…").

**Costo de memoria** (`ENG/docs/reference/memory.md`):
- Metal mapea cada archive entero y lo deja abierto toda la sesión. BotW: 910 MB en 16 archivos, footprint +850 MB (`development.md`, "Hybrid pipelines", último párrafo).
- En un disco externo, Foundation lee el archive entero a memoria en vez de mapearlo: 3,5 GB de `Malloc Large` en Ocarina. Arreglo: forzar mapeo durante la apertura ("A pipeline archive on an external drive is read into memory").
- Antes de abrir, verificar que todos los archives + 2 GiB de reserva caben en el hueco libre más grande del espacio de direcciones; si no, ir sin archives ("Pipeline archives exhaust a restricted task map", `arch_admit`). Importa en iPhone; en Mac sobra, pero el principio aplica a nuestro proceso con 4 GB reservados para el guest.
- Abrir un archive frío lo lee página a página (8 s para 4,4 GB). Arreglo: leer por adelantado con `MADV_WILLNEED` en trozos de 8 MB en paralelo (`shaders.md`, "A bundled pipeline archive read a page at a time when it opens").
- MNG midió el `MTLBinaryArchive` (API de Metal 3): al abrir un archivo Metal copia todos sus descriptores a un *flatbuffer* que crece casi con el cuadrado de los pipelines por archivo (32 → 1 MB, 1.024 → 777 MB) y no se libera. Por eso usa 8 por archivo en Mac (`MNG/docs/first-launch-shaders.md`, "管线存档", tabla de 1/8/32).

**Invalidación**:
- Metal abre un archive **solo en la versión mayor de macOS con que se hizo**. Un archivo rechazado se borra con su índice y se reconstruye (`shaders.md`, "Pipeline archive files left behind by a major system update", "…made for another major version").
- Crashea `MTL4ArchiveImpl::loadFromURL` con un archivo que no es archive: `arch_file_ok` revisa los *load commands* del Mach-O antes de abrir (`development.md`, "The pipeline archive made offline", penúltimo párrafo de `main.m`).
- MNG: si cambia la GPU, el macOS o el formato, borra todo `pipelines/` (`identity.json`). Si cambia el traductor, **no borra**: `FailOnBinaryArchiveMiss` falla solo en los pipelines cuyo shader cambió. Ocarina v27→v28: 18 de 18.661 shaders cambiaron y antes se reconstruían 19.700 pipelines (`first-launch-shaders.md`, mismo apartado).
- Cada serializador deja una carpeta `com.apple.gpuarchiver/gpuarchiver-*` que Metal nunca borra: MNG llegó a 65.536 carpetas y 25 GB en una noche. Hay que limpiarlas al arrancar bajo un `flock` (`shaders.md`, "Metal's build folders left by pipeline archive flushes"; `first-launch-shaders.md`, mismo apartado).

**Caché de sistema de Metal** (`MNG/docs/first-launch-shaders.md`, "Metal 的缓存"): Metal guarda las librerías compiladas por *bundle ID*. Un proceso sin bundle usa una caché compartida cuya clave depende **del largo de la ruta** del ejecutable: mover la app (por ejemplo a `/Applications`) deja la caché fría. Además, solo un proceso escribe a la vez en esa caché compartida. Conclusión práctica: el proceso que compila debe ser el ejecutable del bundle, no un binario lanzado con `execv`.

### 1.2 Qué hace `macky-core` hoy

- **Ruta del juego** (`src/render_core/metal_backend.mm`):
  - MSL traducido en disco por hash de bytecode (`namespace shader_cache`, ~L66).
  - Pipelines por `MTLDevice` (`newRenderPipelineStateWithDescriptor`, ~L3126) con `MTLBinaryArchive` en **segmentos**: uno nuevo por guardado, todos pasados a cada búsqueda (`ReadArchives`, ~L638) y borrado de los más viejos pasados `kMaxSegments = 64` (`SegmentPaths`, ~L614).
  - Sin lista de prewarm, sin paso de preparación y sin índice por archivo.
  - Clave `PipelineKey` en bytes (~L335): incluye layout de vértices, strides, blend, máscara, formatos y profundidad. Los factores de blend no se borran cuando el blend está apagado.
- **AOT** (`include/macky/shader_aot.hpp`, `src/render_core/shader_aot.mm`): `ShaderAotPreparer` compila shaders + pipelines a `MTL4Archive` (o `MTLBinaryArchive`), con huella dispositivo+SO y progreso. **No lo llama nadie** fuera de `tests/test_shader_aot.cpp`. Su `AotPipelineEntry` no lleva layout ni blend (comentario "Open:" en el header), así que no coincide con la clave del juego.
- `gpu_metal4.mm` (`GpuCompiler::OpenArchive`/`SerializeArchive`, ~L678) ya sabe usar `MTL4Compiler`, `lookupArchives` y funciones especializadas, pero el puente D3D9 no lo usa para pipelines.

### 1.3 Brechas y recomendación

| Tema | NX2Apple | Nosotros | Qué haría |
|---|---|---|---|
| Lista por usuario | `pso_user.tsv`, solo crece, fila al pedir | No existe | `pso_user.tsv` en `~/Library/Application Support/MackyGames/<Juego>/`, escrito con `WriteAtomic` o en modo *append* + `fsync`. La fila es la `PipelineKey` normalizada en hex + los hashes de VS/PS. Se escribe en el miss, antes de compilar |
| Semilla | `pso_manifest.tsv` en el repo | Planeado (`shaders/manifest.tsv`, `PLAN.md`) | Mismo formato que `pso_user.tsv`. En `sims2-mac/shaders/`. Se graba con prewarm apagado jugando el arranque, Neighborhood y un lote |
| Preparación | En cada arranque, paralelo, antes del primer cuadro, pantalla solo si tarda | No existe | Nuevo `PipelinePrewarmer` en `render_core` (lo usa `metal_backend.mm`, no el juego). Se dispara en el primer `Present`/`BeginScene` del puente D3D9, porque antes no se conocen formato de back buffer ni profundidad. Hilos = `hw.activecpu`, una tarea por par VS/PS |
| Archive | Archivo por vaciado + `.keys` + compactación | Segmentos sin índice, se pasan todos, se borran a los 64 | Quitar el borrado por antigüedad (viola la regla). Índice `.keys` por archivo; pasar a Metal **solo** el archivo que tiene la clave. Compactación por niveles cuando haya más de 8 archivos pequeños, recompilando desde las funciones originales |
| Bases | Color sin especializar + especialización | Pipeline completo por clave | Migrar la creación de pipelines del puente a `MTL4Compiler` vía `gpu_metal4.mm` (ya tiene la pieza). Base = funciones + layout + muestras; especializar formato, blend y máscara. Excepción: pipelines de solo profundidad siguen por `MTLDevice` |
| Clave | Normalizada | Sin normalizar | `NormalizePipelineKey()` antes de buscar y al leer filas viejas: blend apagado → `blend_rgb = blend_alpha = 0`; RT sin formato → su nibble de máscara en 0 |
| Layout de vértices | Fuera del pipeline (*pulling*), suplente sin espera | Dentro de la clave | Decisión abierta y medible: D3D9 con FVF y declaraciones multiplica pipelines. Primero contar en Sims 2 cuántas claves difieren solo en layout (`cache_stats`). Si es más del 30 %, hacer *vertex pulling* (x86recomp ya lo hace en D3D9, `X86R/ARCHITECTURE.md`, "Graphics", punto 2) |
| Invalidación | Por bytes de librería + versión mayor de SO; borrar rechazados | Nombre con `kTranslatorVersion`: un bump del traductor tira todo | La clave del índice incluye el hash del MSL de cada función, no la versión del traductor. Al abrir: validar Mach-O; si Metal rechaza el archivo, borrarlo con su `.keys` |
| Serialización | Periodos, nunca compilar mientras se escribe | Un `archive` por corrida, guardado desde el hilo de draw | Un compilador + serializador por periodo; escribir cuando sus compilaciones vuelven |
| Basura de Metal | Limpieza de `gpuarchiver-*` con `flock` | No se hace | Limpiar al arrancar, solo si se tiene el lock exclusivo |
| Memoria | Admisión, mapeo forzado, lectura anticipada | No medido | Registrar MB de archives abiertos en el resumen de cierre. Mapeo forzado solo si un día corremos desde disco externo |
| AOT al instalar | Offline por GPU con `metal-tt` | `ShaderAotPreparer` sin usar | **No usar `metal-tt`**: viene con Xcode y el jugador no lo tiene. "Preparando el juego" = el mismo `PipelinePrewarmer` sobre la semilla, con la pantalla de progreso. Unificar `AotPipelineEntry` con `PipelineKey` (o borrar `ShaderAotPreparer` cuando el prewarmer lo cubra) |

**Orden** (cada paso cierra con `ctest` y una medición en Sims 2):
1. Normalizar la clave y escribir `pso_user.tsv` en el miss. Solo agrega, no rompe nada.
2. `PipelinePrewarmer` que lee semilla + lista del usuario y compila en paralelo antes del primer cuadro, todavía sobre `MTLBinaryArchive`.
3. Índice `.keys`, quitar el borrado a los 64, validar y borrar archivos rechazados, limpiar `gpuarchiver-*`.
4. Migrar a bases de Metal 4 con periodos y compactación (esto es lo que está diseñando la otra sesión en `metal_backend.mm`).
5. Medir si vale *vertex pulling* y suplentes.

### 1.4 Qué no copiar

- **Pantalla sin pipeline suplente para efectos que no tienen par.** NX2Apple deja que esos draws esperen. Para nosotros es igual: nunca saltarse un draw (fidelidad, [directx-arquitectura.md §3.1](directx-arquitectura.md#3-hallazgos-críticos-en-el-código-actual)).
- **Predicción especulativa de pipelines** (`pso_pend_kick_next`, presupuesto de 2 conjeturas). Es complejidad para juegos con miles de shaders por escena. Sims 2 tiene pocos; con lista + preparación debería bastar. Revisar solo si la medición muestra tirones.
- **`metal-tt` offline por GPU** y el archive dentro del bundle: requiere Xcode y es derivado del juego. Va contra "al repo solo metadata".
- **Mapeo forzado por *swizzle* de un método privado de `NSData`.** Es un parche sobre un método privado; solo si un día soportamos correr desde disco externo.

---

## 2. Recompilación de CPU

### 2.1 Qué hace nxnative (Switch, ARM64 → ARM64)

- **Sin traducción de ISA.** El código del juego corre tal cual y se reescribe solo donde el kernel de Apple lo exige: uso de `x18`, SVC hacia el host, tablas de salto, bucles de espera (`ENG/AGENTS.md`, punto 1; `ENG/docs/development.md`, "How it works" y "Power", "Spin loops").
- **Parches por build.** Las direcciones fijas se atan al *build ID* del módulo (`patches.py` del perfil). Para builds no registrados hay **parches por huella de función**: tamaño + SHA-256 del cuerpo normalizado (relocaciones fuera, callees directos verificados). Exactamente una coincidencia o ningún cambio, con línea roja (`ENG/docs/reference/rewriter.md`, "Function-matched cuts for unregistered builds").
- **Separación motor/datos.** Motor genérico en `dm/`. Por juego, un perfil `dm/games/<id>/` con `game.tsv`, tablas de shaders, semillas de prewarm y parches, todo sin bytes del juego (`ENG/AGENTS.md`, punto "Each game's constants…"). Los derivados del juego viven en la carpeta del NSP del usuario, nunca en el repo ni en el home.
- **Semillas de build y refresco por lotes** (`NXA/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch`, `dm/tools/build_seed.py`; `NXA/frontend/Sources/NXCore/BuildSeedCache.swift`):
  - Tras construir un juego se guarda en `~/Library/Application Support/nxnative/build-seeds/<id>/` lo derivado: módulos reescritos, fuentes MSL empaquetadas, identidad del RomFS y `seed.json` con versión del traductor y `inputs_digest`.
  - Al actualizar el motor, el lanzador reconstruye **sin NSP ni claves**. Si el traductor no cambió, reempaca en unos 15 s. Si cambió, recompila desde el MSL guardado ("prefill").
  - Escritura atómica con *staging* y *rollback*, cuota de 32 GB y validación contra la identidad del RomFS.
  - "Fast-first batch refresh" (`NXA/CHANGELOG.md`, v1.5.0) lo aplica a todos los juegos construidos.

### 2.2 Qué hace x86recomp (x86 de Windows → C++ → ARM64)

`X86R/README.md` y `X86R/ARCHITECTURE.md`:
- **Estático puro.** Ghidra exporta `functions.tsv` y `jumptables.tsv`; `recomp_lift` (Zydis) emite C++ por función y bloque básico; se compila y enlaza con el runtime. "No hay intérprete, ni JIT, ni fallback": un salto indirecto a una dirección no traducida es **fatal** y nombra la VA para agregarla al *manifest* ("Goals and hard constraints", punto 2).
- **Qué va al repo.** Las listas de funciones y tablas de salto (solo direcciones), atadas al SHA-256 del `.exe` (`MNG/windows_games/ra2/config/symbols/sha256.txt`). `scripts/lift.sh` rechaza otro `.exe` y pide exportar el propio. El C++ traducido se genera en el Mac del jugador y es *gitignored* ("Distribution: users bring their own EXE").
- **Manifest por juego.** `replace <va> <nombre>` para reemplazar funciones por C++ escrito a mano (log de depuración, limitador de cuadros, UI), `resume`/`setjmp` para salidas no locales y entradas extra, cada línea con su porqué (`MNG/windows_games/ra2/config/game.manifest`).
- **Exactitud.**
  - x87 de 80 bits exacto sobre Berkeley SoftFloat, probado bit a bit contra un x87 real. Las secuencias x87 en línea recta corren en *doubles* del host con guardas ("x87 runs").
  - SSE con reglas de NaN de x86.
  - Pruebas oráculo: cada forma de instrucción del `.exe` corre traducida y nativa desde el mismo estado.
  - Flags en un solo `EFLAGS` de 32 bits para que el *store-to-load forwarding* funcione: −44 % de conflictos en Zen 5 ("Lifter", punto Flags).
- **Orden de memoria en ARM64** ("Memory ordering on weakly ordered hosts"):
  - `lock` y `xchg` → atómicos seq_cst (`casal`, `ldaddal`).
  - Cada llamada de sincronización Win32 (eventos, mutex, `WaitFor*`, `Interlocked*`, `CreateThread`, `Sleep`) abre un `GuestSyncPoint` con barrera seq_cst al entrar y al salir.
  - `EnterCriticalSection` corre el algoritmo de XP sobre la estructura del guest.
  - Sin barrera por instrucción.
- **Memoria perezosa para Lock de superficies**: `PROT_NONE` + fallo de página para no leer la GPU en cada `Lock` ("Lazy guest memory").
- **Multimódulo**: DLLs del juego traducidas en la misma corrida, cada una en su base preferida ("Multiple modules").
- **D3D9**: dispositivo HLE sobre `gfx::Device` con *uber-shader* de función fija, vertex pulling desde un storage buffer y bytecode SM1–3 a GLSL → SPIR-V → MSL. Está "in progress".

### 2.3 Qué hace `macky-core` hoy

- `X86HybridExecutor` (`include/macky/x86_hybrid.hpp`) **interpreta** x86 y carga un `.dylib` ARM64 hecho por `macky_recomp` (`tools/macky_recomp.cpp`). Ese `.dylib` traduce solo las funciones que el **mapa de cobertura** (`MACKY_COVERAGE`, `include/macky/x86_lifter.hpp`, `CoverageMap`) vio ejecutarse, y compila con `clang++ -O2` en el Mac del usuario.
- Lo no cubierto se interpreta (híbrido), como permite la [regla de CPU](../AGENTS.md#regla-de-rendimiento-la-traducción-no-cuesta-de-más).
- x87 en `double` (`HybridCpuState::st`).
- El orden de memoria (TSO) sigue "por confirmar" en [PLAN.md](../PLAN.md#reglas-que-aplican-a-las-dos).

### 2.4 Brechas y recomendación

1. **Lista estática además de la cobertura.** La cobertura solo ve lo que se jugó. Una exportación de Ghidra (funciones + tablas de salto) por SHA-256 de `Sims2.exe` y de cada `.exe` de expansión cubre lo no jugado. Es metadata numérica, igual de legal que el mapa de cobertura. `macky_recomp` aceptaría `--symbols <dir>` y uniría las dos fuentes. Va en `sims2-mac/config/symbols/<sha>/`.
2. **Barreras de sincronización.** Adoptar el modelo `GuestSyncPoint` en `src/x86_recomp/x86_shims_sync.cpp` y en `x86_shims_kernel*.cpp`: barrera seq_cst al entrar y salir de cada primitiva Win32 de sincronización, y `lock`/`xchg` como seq_cst en el lifter. Cierra el "por confirmar" de `PLAN.md` sin barreras por instrucción. Sims 2 tiene hilos (audio, carga), así que es prioridad.
3. **x87 exacto como oráculo, no como camino rápido.** Sims 2 es x87. Usar el modelo SoftFloat de x86recomp (MIT, se puede importar con su licencia) **solo en `tools/x86_difftest_fp.cpp`** para comparar nuestro x87 en `double`. Si la física o la IA divergen, ahí está la prueba (regla de fidelidad).
4. **Parches por huella de función.** Las expansiones de Sims 2 cambian el `.exe`. Las entradas del manifest (`replace`, parches) deberían localizarse por tamaño + hash del cuerpo normalizado, con "exactamente una coincidencia o nada", como `nso_match.py`. Va en `tools/` + `macky/x86_lifter.hpp`.
5. **Semilla de build local.** Guardar los fuentes C++ traducidos, los `.o` y los MSL en `~/Library/Application Support/MackyGames/<Juego>/seed/` con un `inputs_digest`. Al actualizar `macky-core`: si el lifter no cambió, solo re-enlazar; si cambió, re-traducir desde el `.exe` ya importado. El *work dir* de `macky_recomp` ya hace la mitad (`WriteIfChanged`). Falta el sello y el refresco por lotes desde `macky-store`.
6. **Modo estricto para desarrollo.** `MACKY_HYBRID_STRICT=1`: el primer bloque interpretado fuera de las secciones cifradas aborta con su VA, como el "fatal" de x86recomp. Sirve para medir cuánto falta para "estático puro" sin cambiar la regla de producción.

### 2.5 Qué no copiar

- **Lo fatal en producción.** Nuestra regla permite híbrido con caché en disco; x86recomp no tiene respaldo y muere. Solo como modo de desarrollo (punto 6).
- **Su D3D9 sobre SDL_GPU + GLSL + SPIRV-Cross.** Son dos saltos y está a medio hacer. El nuestro (bytecode → `macky::ir` → MSL, directo a Metal) ya va más lejos y respeta "una sola capa".
- **Reemplazar todo el juego por C++ a mano** ("Scaffold, not the destination"). Es un objetivo de *source port*; el nuestro es fidelidad al binario original.
- **La "recompilación" de nxnative.** No aplica: no traduce ISA.

---

## 3. Empaquetado y distribución

### 3.1 Qué hacen

- **App de Mac** (`ENG/docs/development.md`, "A Mac app"):
  - `Contents/MacOS/nxnative` es un lanzador en C que lanza `dmhost` como **proceso hijo con `posix_spawn`**. Motivo medido: con `exec` desde un script, TCC devolvía EPERM en discos externos.
  - Los datos grandes (RomFS, shaders, archive, DLC) van en **bundles de datos anidados** (`PlugIns/<n>.bundle`), firmados aparte. Firmar la app de Ocarina (38 GB) pasó de 7–8 min a ~1 s.
  - Clones APFS (`cp -c`). Se escribe `<app>.partial` y se reemplaza al final. Clave de reutilización por tamaño/tiempos.
  - Firma ad-hoc o Developer ID **sin hardened runtime**, porque el host mapea memoria ejecutable. Por eso no se notariza.
  - Partidas, `pso_user.tsv` y temporales en `~/Library/Application Support/nxnative/<id>/`. Log en `~/Library/Logs/nxnative/<id>.log` + `.prev.log`.
- **iPhone**: una app *shell* compartida que carga por `dlopen` un `DmGame.framework` firmado por juego (`glueVersion: 2`). Validado con una sonda en un iPhone con sideload (`NXA/notes/probe-dlopen.md`). Cada framework trae su propio host, así una actualización del motor no obliga a reconstruir todos (`NXA/CHANGELOG.md`, v1.2.0 y v1.5.0).
- **Shaders en el `.img`**: fuentes MSL como *trailer* `DMMSLTR1` dentro del `romfs.img` para que la shell pese decenas de MB (`NXA/CHANGELOG.md`, v1.5.0; `BuildSeedCache.swift`).
- **Motor firmado**: el lanzador instala el motor desde un `latest.json` firmado y nxkit solo si `SHA256SUMS.sig` verifica con su clave Ed25519 (`NXA/BUILDING.md`, "nxkit (Beta)"; `NXA/CHANGELOG.md`, v1.0.0).

### 3.2 Nosotros y recomendación

| Tema | Brecha | Qué haría |
|---|---|---|
| Caché de Metal por bundle | Si el juego corre en un proceso sin bundle o lanzado con `execv`, cae en la caché compartida que depende del largo de la ruta | El proceso que dibuja debe ser el `CFBundleExecutable` del `.app` del juego (o un hijo con `posix_spawn` dentro de `Contents/MacOS`, nunca `execv`). Anotarlo en `docs/sintomas.md` cuando se confirme en Sims 2 |
| `.dylib` local y firma | `macky_recomp` genera un `.dylib` en Application Support y lo cargamos con `dlopen` | A diferencia de NX2Apple, **sí podemos usar hardened runtime** (no hay JIT). Pero cargar un `.dylib` firmado ad-hoc en el Mac del usuario exige `com.apple.security.cs.disable-library-validation`. Decidirlo en `macky-store` antes de notarizar |
| Firma lenta de apps grandes | Aún no aplica (los datos del juego no van en el `.app`) | Si algún día el `.app` lleva datos, bundles de datos anidados |
| Shell compartida | `macky-store` es la biblioteca; cada juego es su `.app` | No copiar ahora. Para Mac, un `.app` por juego es más simple y no hay restricción de sideload |
| Actualizar el runtime | Sin plan de refresco de juegos ya preparados | Semilla de build (§2.4 punto 5) + "Preparando el juego" de nuevo, en lote desde `macky-store` |

**No copiar:** sin hardened runtime / sin notarizar (a nosotros no nos hace falta), el *swizzle* de `NSData` y la telemetría diaria de MNG ("Counting active players", activa por defecto: va contra la privacidad).

---

## 4. Herramientas de desarrollo, diagnóstico y medición

### 4.1 Qué tienen

- **Resumen periódico en el log**: cada 300 cuadros una línea `pipelines up to frame` (tiempo de pipeline en el hilo de envío, aciertos del archive, especializaciones, draws con suplente, **draws que esperaron y por qué**), una `power` (CPU en W y por cuadro, *wakeups*, térmica) y una `residency set` (`ENG/docs/development.md`, "Hybrid pipelines", "Power"). `DM_PSO_WAITLOG=1` registra cada espera de más de 20 ms con su par de shaders.
- **`[RED] `** como prefijo de toda línea de algo no implementado o mal (`ENG/AGENTS.md`, "Language").
- **Registro único de variables**: `docs/env_switches.tsv` con todas las `DM_*`, generado y verificado (`NXA/CHANGELOG.md`, v1.5.0).
- **Banco** `scripts/bench.py`: ruta fija de entradas, variantes (`--variant 'label:KEY=VALUE'`, otro host, otro archive), corridas repetidas, **medianas con rango**, p50/p95/p99, tiempo de GPU por cuadro, capturas en momentos fijos y lock de medición (`development.md`, "A benchmark on the Mac").
- **Arnés de regresión** `scripts/regress.py`: compara dos revisiones en todos los juegos locales. El reporte lleva solo números, hashes y líneas `[RED]` normalizadas, sin datos del juego, para poder pegarlo en un PR (`development.md`, "The regression harness").
- **Grabación de entrada** `DM_REC` y reproducción determinista `DM_KEYS` + `DM_DETCLOCK` (`development.md`, "Recording input").
- **Captura y reproducción de un cuadro** (`DM_NVN_CAPTURE`, `nvn_replay`), con diff de píxeles contra el cuadro en vivo (`development.md`, "Frame capture and replay").
- **GPU por pasada**: `DM_NVN_GPUPROF`, capturas de Metal con `DM_GPU_CAPTURE`, y el HUD de rendimiento de Apple con `DM_METAL_HUD` (`ENG/docs/settings.md`, "Performance HUD").
- **MNG**: recuadro en pantalla con la tecla 1 (FPS, tiempos, shaders compilados en el momento) y `TOTK_STATE_REPORTING` + `metal_perf_report.py` por estado del juego (`MNG/README.md`; `MNG/docs/metal-performance-diagnostics.md`).
- **Índice de síntomas** generado por script y verificado por test (`ENG/AGENTS.md`, "Where a new finding goes").

### 4.2 Nosotros y recomendación

Hoy: `devconsole` (`include/macky/dev_console.hpp`: panel AppKit con pasos, FPS y bloqueos), `tools/d3d9_bench.cpp` + [medicion.md](medicion.md), [sintomas.md](sintomas.md) y una línea de resumen de caché al cerrar (`metal_backend.mm`, `~Impl`). Hay 58 variables `MACKY_*` sin registro único.

Qué haría, en orden:
1. **Línea periódica de pipelines** en `metal_backend.mm`: cada 300 `Present`, aciertos y fallos del archive, compilaciones, ms de compilación en el hilo del juego y draws que esperaron. Con `MACKY_PSO_WAITLOG=1`, cada espera de más de 20 ms con su par VS/PS. Es la métrica de "cero tirones" de [PLAN.md](../PLAN.md#-cómo-se-mide). También en el `devconsole`.
2. **Prefijo `[RED] `** para todo fallback, draw descartado o API no implementada. Ataca el hallazgo 1 de [directx-arquitectura.md](directx-arquitectura.md#3-hallazgos-críticos-en-el-código-actual).
3. **`docs/variables-entorno.tsv`** con cada `MACKY_*` (nombre, tipo, qué hace), más un test que falle si el código usa una que no está.
4. **Banco por ruta de juego** en `sims2-mac`: grabación de entrada + guardado fijo + variantes + medianas de 5 corridas, como pide `medicion.md`. Es la forma de comparar con CrossOver/Sikarugir de manera repetible.
5. `MTL_HUD_ENABLED` como opción documentada (gratis, lo da Apple).

**No copiar todavía:** captura y reproducción de cuadros completos (enorme para lo que hoy necesitamos; la captura de Xcode cubre Sims 2) y el arnés multi-juego (útil cuando haya varios juegos D3D9 vivos).

---

## 5. Resumen de lo que no conviene copiar

| Qué | Por qué |
|---|---|
| "Un único archive regenerado" tal como está escrito en `MackyGames/AGENTS.md` | No es lo que hacen en el dispositivo. Lo correcto: escribir una vez por objeto, varios archivos indexados y compactados |
| `metal-tt`/`metal-pack` y archive dentro del `.app` | Requiere Xcode en el Mac del jugador y es derivado del juego |
| Predicción especulativa de pipelines | Complejidad para miles de shaders por escena; medir antes en Sims 2 |
| *Swizzle* de métodos privados (`NSData`) | Frágil; solo si soportamos disco externo |
| Fatal sin respaldo (x86recomp) en producción | Nuestra regla permite híbrido con caché en disco; solo como modo de desarrollo |
| D3D9 de x86recomp (SDL_GPU, GLSL, SPIRV-Cross) | Dos saltos y a medio hacer; el nuestro es más directo |
| Sin hardened runtime / sin notarización | Ellos lo necesitan por memoria ejecutable; nosotros no |
| Telemetría activa por defecto (MNG) | Privacidad |
| Código de reimplementaciones GPL | x86recomp y MNG lo leen solo como referencia de comportamiento; nosotros igual. x86recomp, nxnative y MNG son MIT: se puede importar con su licencia y aviso, pero se prefiere reimplementar citando la fuente |
