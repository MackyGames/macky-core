# Estudio VIvid: qué sirve a `macky-core` y a `gta6-mac`

VIvid corre el build de Xbox Series de un juego (GTA VI) en Apple Silicon sin Wine: el código x86-64 del juego en un proceso propio, unas 1.000 funciones de Windows/Xbox reimplementadas en Rust, D3D12.X directo a Metal y shaders GFX10 → DXIL → Metal Shader Converter (MSC). Es lo más parecido que hemos estudiado a "juego de Xbox sobre Metal 4 sin capas", y por eso importa a `gta6-mac`. Este documento decide qué tomamos (siempre reimplementado, nunca copiado) y qué no.

Los hechos, con fuente exacta (URL fija al commit y líneas), están en la KB: `knowledge/vivid/cpu-and-windows-hle.md`, `knowledge/vivid/gpu-pipelines-and-memory.md` y `knowledge/vivid/assets-launcher-and-process.md` (`kb search "vivid"`). Aquí solo están las decisiones.

## Fuente y límites

| Alias | Qué es |
|---|---|
| `VIV` | `gta6-mac/referentes/VIvid/` (Deya012/VIvid, antes gta6-native-macos-metal-rust; commit `5957122b9de041a0927707b840c85ecb964f6afd`, 2026-12-02, GPL-3.0). Solo lectura: no se compiló ni se ejecutó nada. Se leyeron `README.md`, `AGENTS.md`, `docs/*.md` (los largos por secciones), `registry.rs`, el launcher Swift y `tester-report.sh`. |

Tres advertencias antes de leer el resto:

1. **La recompilación a arm64 no está en el árbol.** El README dice "recompilado por adelantado a arm64", pero `docs/native-host.md` (línea 3) dice que hoy el código del juego corre como x86-64 bajo Rosetta, y la hoja de ruta describe el recompilador como una rama de un colaborador (PR 115, 85 commits atrás) que "levanta a C" las ~440.000 funciones en segundos, compila en ~80 minutos y llega a la intro a 30 fps. Eso es afirmación del proyecto, no verificada. El launcher tiene `Arm64.confirmed = false`: todas las corridas usan Rosetta. **Para CPU, VIvid es referente de diseño de interfaces, no de implementación.**
2. **El juego no es jugable.** Por su propia estimación: ~1 a 3 fps en el mundo, mundo oscuro y con piezas faltantes, 55 % de avance. Ninguna medida suya prueba rendimiento "mejor que Wine".
3. **Lo que dice el README sobre sí mismo está marcado como afirmado** en la KB.

## 0. Resumen: lo más útil, en orden

| # | Qué | Destino | Prioridad |
|---|---|---|---|
| 1 | Política de assets con lista blanca y guardas (tipo, 512 KiB, sin binarios ni hex largos, guarda en runtime, tests que se saltan sin env, `filter-repo` si algo se cuela) | `tools/` + hook en cada repo de juego (`gta6-mac` primero) | Alta |
| 2 | Clave de caché con identidad del conversor (ruta, tamaño, mtime de `libmetalirconverter`) y carpeta por versión del traductor con poda | caché de shaders de `render_core` y "Preparando el juego" | Alta |
| 3 | Memoria de cierres del compilador de Metal por (DXIL de la etapa + `kern.osversion`) y presupuesto por cuadro que se gasta | "Preparando el juego" y `shader_aot.mm` | Alta |
| 4 | Identificador de bundle propio por arquitectura/juego para que las cachés de Metal no se vacíen entre procesos | CMake de cada `.app` | Media (verificar primero) |
| 5 | Pipelines fuera del hilo de render con presupuesto por cuadro, "put off" contado y prewarm de baja prioridad con tope de hilos | puente D3D12/DXGI y respaldo del prewarm | Media |
| 6 | Reporte local de testers: log depurado de ruta/usuario/nombre de Mac, `.gz`, plantilla de issue, sin subir nada; `run-summary` y modo `--compare` | `tools/macky log` + exportación de diagnóstico de la caché compartida | Media |
| 7 | Presupuesto de memoria GPU: registrar `recommendedMaxWorkingSetSize` siempre; presupuesto sugerido = ese valor menos la memoria del título (mínimo 1.536 MiB) | D3D12/DXGI de `render_core` | Media |
| 8 | Contrato de recompilador (dirección invitada = dirección host, registros Windows desde un archivo de registros, `gs:` → registro base del TEB, tabla PC host → RIP invitado) | contraste con `X64HybridExecutor`; nada nuevo si ya lo hacemos | Baja (revisar) |
| 9 | Regla de evidencia en los avances ("un número sube solo con medición, prueba que falla antes y pasa después, o capturas pareadas") y `lockf` para una corrida de juego a la vez | `AGENTS.md` del org / `tools/macky` | Baja |

## 1. Ejecución de CPU

**Qué hace VIvid.** Un proceso x86-64 mapea el PE en su base preferida, enlaza imports a Rust y corre bajo Rosetta. Cada hilo lleva dos bases GS: la del host (TSD de pthread) y la del TEB del título, que el puente intercambia en cada cruce con la llamada machdep `thread_fast_set_cthread_self` (~190 ns cada una, ~370 ns por cruce). Los cruces con floats se escriben `extern "win64"` aparte. Las excepciones son señales (no puerto Mach) que construyen un `CONTEXT` de Windows y recorren `.pdata`. No hay TSO, flags ni SIMD que contar: eso es del recompilador, que no está.

**Qué tomamos.**
- *Nada de la ruta Rosetta.* Nuestra regla del org prohíbe Rosetta y JIT pura.
- *El contrato del recompilador* (KB, sección "The recompiler contract"): sirve de lista de control contra nuestro `X64HybridExecutor` y el lifter x86: ¿la dirección invitada es la host? ¿los imports se llaman con los registros de Windows leídos de un archivo de registros? ¿`gs:[off]` se baja a `[teb_base + off]` con los mismos desplazamientos (0x30, 0x58, 0x60, 0x68, 0x1480)? ¿hay tabla PC host → RIP invitado para entregar excepciones? Lo último es justo el bloqueo de AoM que ya tenemos anotado; VIvid solo lo describe, no lo resuelve.
- *El hallazgo de AVX:* una tienda enmascarada (`vpmaskmovd`) que empieza en memoria escribible y termina en una página protegida cuelga Rosetta. No nos afecta (no usamos Rosetta), pero confirma que un lifter debe bajar las tiendas enmascaradas lane por lane si el juego las usa para escribir sobre páginas con guarda. Ver si `macky_recomp` lo hace.

**Diferencia con nosotros.** Nosotros traducimos estáticamente con respaldo híbrido y ya tenemos lifter; VIvid tiene un host sólido (cargador, TEB, SEH sobre `.pdata`, hilos, memoria física de Xbox) y la CPU pendiente. Aprendemos de su host, no de su CPU.

## 2. HLE de Windows y Xbox

**Qué hace VIvid.** El registro es una tabla de módulos con los nombres de DLL que sirven (con `*` para prefijos de API sets) y sus exportaciones, declaradas con un macro de una línea; un test falla ante nombres duplicados. Cada import se resuelve en orden: nuestra implementación (siempre gana), la función del host si una política permite esa DLL, una DLL que el juego trae al lado, y por último un stub generado que nombra el import al llamarlo (`trap` aborta en el depurador, `zero` registra una vez y devuelve 0). Al enlazar cada imagen se registra en nivel warn la lista de imports sin resolver. `victory census` y `run --list-imports` clasifican sin ejecutar nada. Las rutas de almacenamiento del título son unidades virtuales mapeadas a una carpeta. Los errores del host se convierten a códigos Win32 con la tabla `_dosmaperr` al revés (un errno colapsado en `ERROR_READ_FAULT` escondió la causa de 179 fallos).

**Qué tomamos** (todo es reimplementable):
- *Política `trap`/`zero` para imports sin implementar* y el aviso al enlazar, si `macky` no los tiene: pasa de "se cuelga en un stub mudo" a "dice qué falta antes de llamarlo". Cabe en `src/win32_shims`.
- *Tabla de errno → código Win32 única y compartida* por archivos, dstorage y UCRT, en vez de convertir en cada sitio.
- *Etiquetar cada suposición como "Guess:"* en el doc junto al código. Encaja con nuestra regla principal ("no se inventa"): una suposición marcada es pendiente, no invento.

**Comparación con `tools/macky brechas`.** `brechas <exe>` lista imports contra los shims reales y no ve COM ni `GetProcAddress`. VIvid añade lo que a nosotros nos falta: clasificar cada import como `native (hle|host|title)` o `STUB`, contar los pendientes por DLL y avisar en el log del enlace. No hay cobertura dinámica de `GetProcAddress` en su doc tampoco.

**Qué no tomamos.** La superficie de Xbox (`xgameruntime`, `QueryApiImpl`, DirectStorage con memoria física) es específica de Series X; solo entra en `gta6-mac` si el juego objetivo es de Xbox.

## 3. Gráficos

**Qué hace VIvid.** D3D12.X → Metal con la memoria del título envuelta por `newBufferWithBytesNoCopy` (cero copias, un delta GPU = título + delta por región, residencia con `MTLResidencySet`, prima cada pool una vez al arrancar). Root signature → buffer de argumentos de nivel superior (ranura 2), montones de descriptores como `MTLBuffer` de 24 bytes por entrada (ranuras 0 y 1), fences → `MTLSharedEvent`. Shaders GFX10 → SSA → estructuración (se quita EXEC) → DXIL SM 6.6 → MSC; se eligió MSC y no emitir MSL/AIR porque MSC ya trae la semántica de D3D12. Wave64 sobre GPUs de 32 lanes: una onda de consola son dos ondas del host intercambiando por memoria de grupo.

**Cachés y preparación (lo más aprovechable).**
- *Tres capas en disco:* traducciones (clave = bytes del contenedor + opciones + clave de compilación del traductor), librerías convertidas (clave = DXIL + layout de raíz + entrada + formato + el conversor mismo por ruta/tamaño/mtime) y estados de pipeline en `MTLBinaryArchive` escritos una sola vez, nunca reescritos (Metal perdió pipelines al añadir a un archivo ya escrito: 2 de 16 se conservaron). Límites: 64 archivos pequeños y 2 GiB. **Confirma** la regla de NX2Apple ya en la KB y añade la clave con identidad del conversor, que el manual de MSC no define.
- *La clave de compilación* usa solo las entradas del lock que dependen del traductor (la primera versión usaba todo el lock y cada dependencia del workspace enfriaba la caché, issue 334) y los interruptores de entorno del traductor. La carpeta se nombra con el inicio de la clave: un traductor distinto no lee nada viejo y las carpetas viejas se borran enteras. Poda: se conservan las 3 últimas, nunca una usada en la última hora.
- *Cierres del compilador de Metal:* algunas pipelines matan el servicio de compilación (`XPC_ERROR_CONNECTION_INTERRUPTED`) y Metal reintenta ~0,7 s (macOS 27) o ~30 s (macOS 15) por pipeline. VIvid lo recuerda por (DXIL de la etapa, `kern.osversion`), rechaza esa pipeline de inmediato en corridas futuras y vuelve a probar solo tras una actualización de macOS. Un cierre además gasta el presupuesto restante del cuadro (nueve cierres gastaron 7,3 s de un cuadro). **No lo tenemos**: es lo que más rápido nos ahorra una espera a ciegas en "Preparando el juego".
- *Fuera del hilo de render:* toda pipeline se convierte y compila en hilos propios (tantos como núcleos, la pedida por último primero, `shouldMaximizeConcurrentCompilation`); el cuadro espera solo mientras le queda presupuesto (10 s de traducción, luego 20 ms por pipeline, luego nada); pasado eso se descarta el dibujo ese cuadro y se cuenta (`put_off`). El prewarm usa hilos de baja prioridad (núcleos de rendimiento menos dos). Medido por ellos en un M5 Pro frío: ~21.600 shaders, ~640 s de CPU. Tope de hilos porque un pool de todos los núcleos menos dos dejó sin CPU al propio juego en un M5 Max.
- *Warm-up antes de jugar* (`victory translate --cache`): retraduce los contenedores que corridas anteriores guardaron (322 MB para 21.596), en todos los núcleos; 67,9 s en un M5 Pro tras cambiar el traductor. No cubre librerías Metal ni estados de pipeline: hace falta una corrida. Es el mismo diseño que nuestro "Preparando el juego", sin lista de pipelines por usuario ni semillas firmadas.

**Diferencia con nosotros.** NX2Apple (nuestra guía) construye en paralelo, antes del primer cuadro, todo lo que una lista por usuario nombra. VIvid no tiene esa lista: reconoce la pipeline cuando el juego la pide y compensa con presupuesto por cuadro. Para pipelines que no están en la lista, su presupuesto por cuadro es un respaldo razonable; para las que sí, ya las tenemos listas antes del primer cuadro y no hace falta.

**Memoria en Macs de 16 GB.** Falla por falta de GPU en el mundo incluso con el perfil menor: ~13.000 copias de textura en la primera carga (+7,6 GB) en un M4 de 16 GB, y en un M4 Pro de 24 GB 8,5 GB de copias sobre 1,7 GB de memoria distinta del título. Sus palancas, todas apagadas por defecto: presupuesto en bytes de copias (el valor sugerido sale de `recommendedMaxWorkingSetSize` menos la memoria del título, piso 1.536 MiB), soltar los niveles superiores de mip (-75 % o -94 % de la textura; borroso de cerca) y tope de lado de textura en los presets del launcher. Dato útil: `recommendedMaxWorkingSetSize` de un M2 Pro de 16 GB fue 12.124 MiB, así que un margen fijo del 10 % no avisa donde importa. Nuestro Mac de pruebas tiene más (19,07 GB según `hardware.md`), pero un usuario con 16 GB sí cae en esto: **registrar siempre el valor** en la línea de arranque de GPU es gratis.

**Qué no tomamos.** El traductor GFX10 (es de RDNA2 y solo importa si el juego es de Xbox/PS5), la estructuración de EXEC, las pipelines "adivinadas" (`VICTORY_GUESS_GRAPHICS`, sobre formatos de registro no documentados) ni el emulador de wave64. DXIL → MSC sí lo tenemos ya en el puente D3D12; lo de VIvid solo confirma las mismas trampas (ver abajo).

**Trampas de MSC/D3DMetal que confirman o amplían la KB.**
- MSC anterior a 3.0 trata las texturas 1D/2D como arreglos; con 1.1 y 2.1 las escrituras de cómputo a una vista 2D simple se pierden **sin error**. VIvid rechaza un conversor menor a 3.0 detectando una exportación que la 3.0 añadió. Un conversor empaquetado con otra herramienta (Unreal 5.6, GPTK) no sirve. No contrastado con el manual 4.0 de la KB.
- D3DMetal ignora el sesgo de muestreo en cómputo, deja en cero los atómicos de imagen de 64 bits aunque anuncie soporte y guarda la profundidad de 24 bits como float32. Su caché de shaders usa el hash del contenedor DXIL: con hash cero en todos, dos shaders del mismo tamaño compartían entrada.

## 4. Assets, legal, launcher, reportes y multiagente

**Política de assets (lo más reutilizable de todo VIvid).** Regla 1: nada del juego en el repo. No permitido: assets, el ejecutable o partes, derivados (código decompilado, volcados de shaders, capturas). Permitido: código propio, hashes BLAKE3 del ejecutable y CodeView GUID, offsets por build bajo nombres propios, firmas de bytes para ubicar funciones, constantes pequeñas de interoperabilidad, datos de prueba sintéticos. Se hace cumplir en cuatro niveles: `.gitignore`, una **lista blanca** en el hook de pre-commit (tipo permitido, < 512 KiB, sin binarios ni hex/base64 largos), una guarda en runtime (todo escritor de datos derivados falla si el destino está dentro del repo) y tests que leen rutas por variable de entorno y se saltan si faltan, y afirman propiedades, no instantáneas. Si algo se cuela: `git filter-repo`, push forzado y todos re-clonan. **Es lo que más nos conviene copiar** (reimplementado en un script de `tools/`): nuestra regla del org dice "solo metadata", pero no veo un hook que la haga cumplir.
- **Excepción que no seguimos:** VIvid versiona ~78 KB de tablas del formato BCPack (sin ellas no se descodifica la textura) por decisión del dueño, y dice que su licencia no las cubre. Nosotros no: las tablas serían bytes derivados del juego o de Microsoft. Si `gta6-mac` las necesita, que se generen localmente.
- **Legal:** README declara "sin código, assets, llaves ni archivos de SDK de Microsoft o Apple, nunca"; análisis limpio de documentación y observación; el usuario trae su copia; el convertidor de Apple lo instala el usuario y se carga por `dlopen` sin vendorizar nada; GPL-3.0 y créditos de procedencia con autor y commit. Es la misma postura que ya tenemos; no cambia nada.

**Launcher macOS (Swift).** App SwiftUI con solo Command Line Tools; maneja los mismos scripts que la terminal; verifica requisitos con su arreglo (Rosetta, MSC ≥ 3.0, rustup/cargo, binario); estado "Cargando → En el mundo" leído del log (cuadros, fps, memoria Metal); **Stop** manda SIGINT al grupo de procesos, luego SIGTERM a 10 s y SIGKILL a 20 s, y respeta `lockf`; presets como conjuntos de variables de entorno con estado de validación honesto ("no medido todavía"); "Advanced" muestra las variables y copia la corrida como comando de terminal. Toda la lógica sin ventana vive en una librería probada. **Qué tomamos:** el modelo "launcher = capa fina sobre scripts, sin lógica propia" y la señal "En el mundo" leída del log, para la app de `macky-store`; el cierre escalonado por grupo de procesos para parar un juego. **No tomamos** el flujo de compilar con cargo desde la app (nosotros distribuimos binarios firmados).

**Reportes de testers.** `tester-report.sh` copia el log, reemplaza carpeta de usuario, nombre de usuario y nombres de la Mac por marcadores (literal, con límites de palabra), lo comprime, imprime la ruta, el SHA-256 y un cuerpo para el issue (Mac, commit y si hay cambios locales, hasta dónde llegó, perfil, conversor, variables `VICTORY_*`, resumen de corrida). No sube nada; exige que la carpeta de reportes esté fuera del repo; avisa que otras rutas personales no se depuran. **Encaja con nuestra exportación de diagnóstico** de la caché compartida: reimplementar el depurado local y el resumen (fps por 64 cuadros, paradas de shaders, rechazos, trabajo descartado, errores de GPU, cómo terminó) y el modo `--compare` antes/después.

**Flujo multiagente (`docs/multi-agent.md`).** Una rama por agente en su fork (`vibe/<slug>-<id>`), nunca empujar a la de otro, `--force-with-lease` solo en la propia; reclamar con `/claim` y PR en borrador a las 24 h; `lockf` para una corrida de juego a la vez y `-j6` bajo `nice`; quien fusiona segundo rebasa; sin líneas de atribución de IA. Nosotros ya usamos worktrees y ramas por sesión y la regla "nada en main". **Qué tomamos:** `lockf -k` + `timeout` para serializar corridas de juego cuando hay varias sesiones sobre un solo Mac (el repo ya lo sufre con `sims2-mac` y `aomretold-mac`). **No tomamos** el reclamo por comentario `/claim` (no tenemos issues públicos) ni la prohibición de atribución (nuestra instrucción de commits la pide).

## 5. Medidas publicadas

| Dato | Fuente | Nota |
|---|---|---|
| ~1 a 3 fps en el mundo (M4 16 GB) | `README.md` L79 | afirmado; objetivo 10 y luego 30 |
| fps de ~15 a ~7 en 4 min | `docs/ROADMAP.md` L28 | más antiguo; ~26.000 copias de textura a cuadro 4096 |
| ~2 fps, prologo 30 min sin falta de memoria (16 GB) | `apps/launcher-macos/README.md` L47 | única validación de los presets |
| 21.617 shaders, 636 rechazados | `README.md` L70 | afirmado |
| ~21.600 shaders, ~640 s de CPU frío, M5 Pro | `docs/native-host.md` L457 | medido por ellos, no reproducido |
| warm-up de 21.596 contenedores en 67,9 s | `docs/native-host.md` L458 | M5 Pro, todos los núcleos |
| 3.600–4.600 traducciones lentas en frío, 0–1 en caliente | `docs/native-host.md` L454 | ~20 grupos de corridas propias |
| 12+ GB → ~9,4 GB con residencia por codificador (18 GB) | `docs/native-host.md` L2020 | |
| Hang de GPU a +92..+112 s en la cinemática | `docs/hang-notes.md` L1-40 | causa abierta; "MMU interrupt" en un caso |

Ninguna medida compara contra Wine/D3DMetal: no hay evidencia aquí de que su ruta sea más rápida.

## 6. Contra lo que ya hacemos

| Tema | macky-core hoy | VIvid |
|---|---|---|
| CPU | Estática a ARM64 con respaldo híbrido; nunca Rosetta ni JIT pura | Rosetta hoy; arm64 en una rama |
| HLE | `macky brechas` por imports contra shims | Registro con orden de resolución, `trap/zero`, censo, aviso al enlazar |
| Gráficos | DirectX → Metal 4, una capa, `MTLBinaryArchive` en el camino legado | D3D12.X → Metal con cero copias; MSC; archivos escritos una vez |
| Preparación | "Preparando el juego" con lista por usuario y semillas firmadas | Prewarm en hilos + warm-up por contenedores guardados; sin lista ni semillas |
| Datos del juego | Solo metadata | Solo metadata, salvo ~78 KB de tablas BCPack |
| Distribución | Sin bytes del juego | Sin bytes del juego; el usuario compila con cargo |
| Reportes | Exportación de diagnóstico con consentimiento y caché compartida | Script local sin subida |

## 7. Qué no pude verificar

- Que la rama de recompilación a arm64 exista, compile o ande a 30 fps (solo la describe `ROADMAP.md`).
- Todas las cifras de fps, tiempos y memoria: son de sus docs, no reproducidas.
- Si el conversor menor a 3.0 pierde de verdad las escrituras; no se contrastó con el manual 4.0 de la KB.
- Que `macky_recomp` baje las tiendas enmascaradas AVX lane por lane, y que nuestro puente D3D12 ya registre `recommendedMaxWorkingSetSize` en la línea de arranque (hay referencias en `metal_backend.mm` y `dxgi_device.cpp`, no leí si se imprime).
- Si nuestros `.app` comparten identificador de bundle entre arm64 y x86_64 (no revisé los CMake de los juegos).
- Código Rust, solo se leyó `registry.rs`; la implementación de los 1.000 hooks, el traductor GFX10 y los shaders no se leyeron.

## 8. Gráficos y shaders, leído en el código (2026-12-06)

La primera pasada (secciones 1–7) salió sobre todo de la documentación de VIvid. Esta lee el código y compara cada idea con el nuestro, con archivo y línea. Corrige dos cosas de arriba: **VIvid no usa la API de Metal 4** (colas de Metal 3 más `MTLResidencySet`; nosotros sí usamos Metal 4) y lo de "nuestro puente registra `recommendedMaxWorkingSetSize`" quedó respondido: **no lo registra**. Las tareas que salen de aquí están consolidadas en [KANBAN.md](../KANBAN.md), sección "Gráficos y shaders de VIvid".

### Traducción de shaders (VIvid, commit 5957122b, leído en el código)

KB: `knowledge/vivid/shader-translation.md`. Lo que ya estaba en `gpu-pipelines-and-memory.md`
(clave de la caché de librerías con la identidad del conversor, prewarm, memoria de cierres del
compilador, 3.0 como piso) no se repite.

#### La cadena exacta

Contenedor DXBC de Xbox → parte `DXIL` con `XDAT`/`xbop` y el código GFX10 comprimido con zlib
(`lib.rs` L1-7; se traduce el GFX10, no el bitcode, porque el bitcode llama intrínsecos de consola)
→ IR SSA uno a uno (cada instrucción conserva su opcode; SCC, M0 y EXEC explícitos; `ir.rs` L1-18)
→ estructuración: máscaras a booleanos por lane, lo no probado queda como `if` por instrucción
(`structure.rs` L1-25) → rastreo de recursos hasta el parámetro raíz (`resource.rs`) → E/S
(`io.rs`) → *lowering* con escalera de reintentos (`emit/mod.rs` L1288-1298, L1455-1490) →
escritor propio de bitcode LLVM 3.7 (`bitcode.rs`) → contenedor SM 6.6 con `HASH` MD5
(`container.rs`) → caché de traducción → `RootLayout` sin tablas → MSC (`msc.rs`, un `IRCompiler`
por conversión) → caché de metallib → pipeline. En macOS el DXIL no pasa por validador
(`validator.rs` es solo Windows).

**Por qué DXIL y no MSL:** MSC ya trae la semántica D3D12 (heaps, enlace, ondas, malla); MSL
pediría el compilador `metal` en ejecución y AIR no está documentado. Plan: "A primero, B después y
angosto" (MSL/AIR solo para tablas de páginas y atómicos de 64 bits). Para nosotros: en D3D9
emitir MSL directo es correcto (SM1–3 no tiene heaps ni ondas); en D3D12 el DXIL ya viene del juego.

**Ojo con la palabra "halves":** en VIvid son las dos ondas de 32 lanes de una onda de 64, no
`half` de 16 bits. La precisión de 16 bits va aparte (`half_views.rs`, `narrow16`, rechazo de
firmas de precisión mínima).

#### Tabla

| idea | VIvid (archivo) | nosotros (archivo:línea) | estado | destino | prioridad |
|---|---|---|---|---|---|
| Un `IRCompiler` por conversión (el manual dice que no es reentrante) | `crates/victory-metal/src/msc.rs` L580-620 | un solo `compiler_` y un `memory_` sin mutex: `dxil_translator_msc.cpp:145`, `:202-203`, `:283-287`; hoy el invitado usa un hilo (`x64_d3d12_bridge.cpp:1358`) | falta | D3D12 | alta (antes de traducir en segundo plano) |
| Flags de compatibilidad `SamplerLODBias` + `TextureMinLODClamp` (sin ellos MSC ignora el bias y el clamp de la entrada de descriptor) | `msc.rs` L86-95, L616 | no se llama `IRCompilerSetCompatibilityFlags`: `dxil_translator_msc.cpp:145-146` | falta | D3D12 | alta (entra en la clave de caché; decidir antes de que la caché crezca) |
| `BoundsCheck` cuando D3D12 promete leer 0 fuera de rango | `crates/victory-gpu/src/native/list.rs` L560-567 | no | falta | D3D12 | media (medir costo; el manual dice que cada flag cuesta) |
| NaN/Inf: MSC 4.0 activa la optimización por defecto; `DisableNanInfOptimization` la quita por shader | VIvid no lo pone; manual p. 7 | no se pone; nuestro MSL de D3D9 usa `MTLMathModeSafe` (`metal_backend.mm:357`) | falta decidir | D3D12 | baja (solo con un síntoma de NaN en AoM) |
| Texto del error (`IRErrorGetPayload`) en el log y en el motivo | `msc.rs` L630-645 | solo el código: `dxil_translator_msc.cpp:69-75` | falta | D3D12 | alta (barata; da el motivo que hoy solo da el CLI) |
| Versión del conversor: piso 3.0 | por export (`msc.rs` L253-276) | enlazado con headers 4.0.3, `IR_VERSION_*` en la clave (`dxil_translator_msc.cpp:175-176`); la identidad del dylib cargado ya está en `KANBAN.md:11` | distinto | D3D12 | baja (`static_assert(IR_VERSION_MAJOR >= 3)`) |
| Dual-source como conversión aparte con su propia entrada de caché | `msc.rs` L384-388, L589-600 | no | falta | D3D12 | baja (solo si AoM usa blend de doble fuente) |
| Firma raíz sin tablas (tablas como desplazamientos en constantes; heaps indexados directo) | `crates/victory-backend/src/backend.rs` L44-70, `emit/mod.rs` L9-24 | pasamos la firma del juego con tablas (`dxil_translator_msc.cpp:182-203`) | no aplica (ellos escriben el DXIL; nosotros no) | D3D12 | — |
| Índice de heap acotado y vista nula para datos malos | `emit/mod.rs` L97-113 | no podemos tocar el DXIL del juego; equivalente: heap con entradas nulas de sobra (lo ve el agente de pipelines/texturas) | distinto | D3D12 | baja |
| Identidad del traductor calculada al compilar (hash de fuentes, sin tests) en vez de versión a mano | `crates/victory-shader/build.rs` L1-45, `lib.rs` L56-86 | `kTranslatorVersion = 8` a mano: `include/macky/d3d9_shader_translator.hpp:118`, usado en `metal_backend.mm:120,145` | distinto | D3D9 | media (un olvido de subir la versión sirve MSL viejo) |
| Interruptores de entorno que cambian la traducción, dentro de la clave | `emit/mod.rs` L408-431; `shader_cache.rs` L213-251 | el traductor D3D9 no lee `getenv` (solo `shader_aot.mm:186`, `MACKY_GPU_LEGACY`, fuera de la traducción) | ya (no hace falta) | D3D9 | — |
| Caché negativa: el rechazo se guarda con su motivo | `shader_cache.rs` L187-192 | D3D9 solo guarda éxitos (`metal_backend.mm:979-983`); D3D12 igual (`dxil_translator_msc.cpp:208-212`) | falta | ambos | baja (D3D9 traduce rápido; en D3D12 pesa más) |
| Archivo de caché con checksum del contenido | `disk.rs` L34-69 (BLAKE3) | D3D12: magia + formato + tamaño, sin checksum (`dxil_translator_msc.cpp:253-266`); D3D9: recompila el MSL y lo descarta si no compila (`metal_backend.mm:3329-3339`) | parcial | D3D12 | baja |
| Qué ve el juego si un shader se rechaza | el PSO se crea; el draw se descarta y se cuenta por cuadro (`glue.rs` L3683-3689) | D3D9: `ValidateDevice` falla y el draw da `INVALIDCALL` para que Sims 2 use su respaldo, y el backend cae al rasterizador de referencia (`metal_backend.mm:3321-3326`); D3D12: `E_NOTIMPL` al crear el PSO (`x64_d3d12_bridge.cpp:1325-1327`) | distinto | D3D12 | alta (un motor D3D12 suele tratar un PSO fallido como fatal) |
| Límite de iteraciones por bucle | 2^14 por entrada (`lower.rs` L953-962) | D3D9 acota `rep`/`loop` a 255 (`shader_ir_msl.cpp:586-600`) | ya | D3D9 | — |
| 0 × Inf = 0 en el multiplicador (select por factor cero) | `lower.rs` L6376-6389 | se acotan los Inf que producen `rcp`/`rsq`/`log`/`pow` (`shader_ir_msl.cpp:20-54`, `shader_ir_interp.cpp:39-53`); `mul`/`mad`/`dp` son producto llano (`shader_ir_msl.cpp:459-464`); `docs/vulkan-proton-referentes.md:81` dice "nada que hacer" | distinto | D3D9 | baja (modo estricto opcional solo si aparece un NaN con Inf de constantes o texturas) |
| Desnormales, -0 en max/min, mediana con NaN decididos en bits | `lower.rs` L6322-6346, L6634-6648 | no modelado (SM1–3 no lo pide) | no aplica | — | — |
| Barrido de corpus con huella por shader (ok/refused/panic/timeout) y comparación nuevos/regresiones/salida cambiada/motivo cambiado | `examples/sweep.rs` L1-5, `tools/corpus/compare.sh` L1-13, `native-host.md` L702-722 | tabla dorada de 55 shaders sintéticos (`tests/test_shader_ir.cpp:1-9, 544-577`); ya guardamos el bytecode visto al jugar en `<caché>/bytecode/<hash>.bin` (`metal_backend.mm:950-969`), pero no hay herramienta que lo barra | falta | ambos | alta |
| Ejecutor de prueba del código emitido | ejecutor DXIL solo para pruebas (`bitcode/execute.rs` L1-4) | intérprete del IR en CPU que además sirve en producción y diferencial contra GPU con 0 píxeles distintos (`shader_ir_interp.cpp:1-3`) | ya (distinto, más fuerte) | D3D9 | — |
| Pruebas de rechazo que deben seguir rechazando | `gfx_refusal_tests.rs` L1-5 | casos `fail_*` de la tabla dorada (`tests/test_shader_ir.cpp:557-562`) | ya | D3D9 | — |
| If-conversion, bucles sincronizados, prueba de fases LDS y atómicos elegidos por EXEC completo | `docs/shadow-*.md`, `emit/lower/predicate.rs`, `synchronized.rs` | no aplica: AoM llega en DXIL de onda 32 y MSC resuelve el control de flujo; D3D9 no tiene ondas ni LDS | no aplica | — | — |

#### Tareas propuestas para KANBAN

1. **D3D12, `IRCompiler` por hilo** (alta): un compilador por llamada o por hilo en
   `MscTranslator`, y `std::mutex` sobre `memory_` y `root_sigs_` (`dxil_translator_msc.cpp:145, 283-287`).
   Hecho cuando una prueba traduce el mismo lote desde 4 hilos sin carreras (TSan) y con los mismos bytes.
2. **D3D12, flags de compatibilidad** (alta): `IRCompatibilityFlagSamplerLODBias |
   IRCompatibilityFlagTextureMinLODClamp` siempre; los flags van en la clave y suben `kCacheFormat` a 2.
   `BoundsCheck` queda detrás de una medición en AoM. Hecho cuando `ctest` pasa y la clave cambia.
3. **D3D12, motivo legible** (alta, 1 h): `Describe()` agrega el texto de `IRErrorGetPayload` y el
   log agrupa por ese texto (lo que hoy da solo la penúltima línea del CLI).
4. **D3D12, rechazo sin romper al juego** (alta, decisión de Esteban): cuando MSC rechaza un shader,
   devolver `S_OK` con un PSO marcado "rechazado", descartar sus draws/dispatches y contarlos por
   motivo, en vez de `E_NOTIMPL` (`x64_d3d12_bridge.cpp:1325-1327`). Yo elegiría esto: un PSO que
   falla corta la carga en la mayoría de motores D3D12; un draw que falta se ve y se cuenta.
5. **Ambos, barrido de corpus** (alta): `tools/macky barrer-shaders <carpeta>` que traduzca cada
   `.bin` de `<caché>/bytecode/` (D3D9) o cada DXIL del `.bar` de AoM con su firma raíz capturada
   (D3D12) y escriba `nombre \t ok|rechazado|cuelgue|tiempo \t huella|motivo \t ms`, más
   `comparar` con los cuatro grupos (nuevos, REGRESIONES, salida cambiada, otro motivo). Los
   barridos viven fuera del repo (son datos del juego).
6. **D3D9, versión del traductor automática** (media): CMake calcula un hash de
   `d3d9_shader_translator.cpp`, `shader_ir*.cpp` y sus headers y lo usa en la clave en lugar de
   `kTranslatorVersion`; la tabla dorada sigue avisando cuándo cambia el MSL.
7. **Ambos, caché negativa** (baja): guardar el rechazo con su motivo bajo la misma clave.
8. **D3D12, NaN/Inf de MSC 4.0** (baja, solo con síntoma): probar `DisableNanInfOptimization`
   en los shaders de AoM que den NaN.

Ya están en KANBAN y no se duplican: identidad del conversor en la clave (`KANBAN.md:11`) y memoria
de cierres del compilador (`KANBAN.md:12`).

#### Correcciones a la KB existente (`knowledge/vivid/gpu-pipelines-and-memory.md`)

- L44 ("operaciones que cruzan mitades en código divergente se rechazan"): incompleto. En el código
  hay una escalera de reintentos (lanes hasta el final con EXEC apagado, lockstep para grupos de una
  onda, if-conversion, bucles sincronizados y pruebas de fases LDS para varias ondas); en el corpus
  de sombras recuperó 31 de 38 de esos rechazos.
- L48 ("EXEC se quita con la estructuración"): vale para la vía rápida; en lockstep y en los
  respaldos EXEC queda como predicado de cada instrucción vectorial.
- L50 (piso 3.0): el manual 4.0 lo confirma (p. 6-7: antes de 3.0 toda textura 1D/2D se asignaba
  como arreglo; existe `IRCompatibilityFlagForceTextureArray`). La pérdida silenciosa de escrituras
  es una prueba de VIvid, no una frase del manual.
- L56 (636 de 21 617 rechazados, README) y los informes de sombras (23 de 19 104 tras la ronda 3)
  miden corpus distintos; no se contradicen, pero no se deben mezclar.
- `knowledge/INDEX.md` necesita una fila para `vivid/shader-translation.md` (no la toqué: fuera de mi alcance).

### Backend Metal y recursos (lectura del código de VIvid 5957122b)

Fuente: `crates/victory-metal/src/{metal,gfx,present}.rs`, `crates/victory-gpu/src/native/{glue,host}.rs`, `crates/victory-gpu/src/list.rs`, `docs/{metal-backend,native-host,hang-notes,host-lock-*}.md`. KB: `knowledge/vivid/metal-backend-and-resources.md`.

**Lo que corre hoy en VIvid, no lo diseñado:** no usa la API `MTL4*`. Son colas `MTLCommandQueue`, `MTLCommandBuffer` con encoders de Metal 3, `setBytes` en la ranura 2 y `MTLResidencySet` (macOS 15). Mientras la residencia va por encoder, se apoya en el rastreo de peligros de Metal 3; donde los sets le esconden recursos, serializa la cola con un `MTLEvent` entre command buffers y un `MTLFence` entre encoders. `ResourceBarrier` no hace nada en macOS. Las pools del título se envuelven perezosamente (una por pool, la primera vez que la GPU la usa), sin cebado. Nuestra base es más nueva que la suya: Metal 4 real con `MTL4CommandQueue`, allocators, `MTL4ArgumentTable` y barreras explícitas.

| idea | VIvid (archivo) | nosotros (archivo:línea) | estado | destino | prioridad |
|---|---|---|---|---|---|
| Registrar `recommendedMaxWorkingSetSize` al crear el device (junto a la memoria declarada y el presupuesto) | `victory-gpu/src/native/glue.rs` L231-262, `victory-metal/src/metal.rs` L598-603 | `gpu_metal4.mm:1453` lo lee para DXGI (`dxgi_device.cpp:57-59`); `metal_backend.mm:5331-5338` lo lee para `GetAvailableTextureMem`, recortado a 32 bits. Ninguna de las dos rutas lo imprime: `metal_backend.mm:2386-2390` solo imprime la ruta y el nombre del device, y `gpu_metal4.mm:1112-1180` no imprime nada | **falta** (solo se lee) | ambos | Alta |
| Línea periódica de memoria: `currentAllocatedSize`, huella del proceso, bytes del set | `metal-backend.md` L460-466, `hang-notes.md` L141-153 | no hay; `docs/medicion.md` usa Instruments | falta | ambos | Media |
| Una cola Metal por cola D3D12, con `MTLSharedEvent` para Signal/Wait | `metal-backend.md` L657-661 | `x64_d3d12_bridge.cpp:1408-1416`: una sola `MTL4CommandQueue` ejecuta todas las colas en orden de envío; un Wait que solo la CPU alcanzaría queda en `Pending` | distinto (sirve mientras AoM use una cola o espere en orden) | D3D12 | Baja |
| Las esperas por un valor en memoria se quedan en la CPU y el resto del trabajo sigue | `metal-backend.md` L653-656 | no aplica a D3D12 de PC (no existe `Wait32BitValueX`) | no aplica | — | — |
| Barreras: no traduce `ResourceBarrier`; serializa por evento y fence | `list.rs` L624-660, `gfx.rs` L2004-2025 | `d3d12_device.cpp:402-424` + `gpu_metal4.mm:743-748`: barrera de cola conservadora al abrir cada encoder, y barrera intra-blit explícita | distinto (equivalente en efecto, ya conservador) | ambos | — |
| Residencia: set por heap solo si el Mac tiene ≥ 32 GiB; si no, `useResource` acotado por los accesos DXIL | `metal.rs` L443-466, `metal-backend.md` L425-440 | `gpu_metal4.mm:1135-1146`, `metal_backend.mm:1104-1116`: un set de larga vida en la cola con todo adentro | distinto. Nuestra escala (Sims 2, AoM) es mucho menor que 17 GB, así que no aplica hoy; vigilar con AoM en 16 GB | ambos | Baja |
| Una sola alta o baja por asignación en cada `commit` del set (evita el pánico IOGPUGroupMemory) | `metal-backend.md` L407-416, `gfx.rs` L161 | `gpu_metal4.mm:1336-1349`: la liberación diferida exige un `Submit` (que hace `commit`) entre `AddResident` y `RemoveResident` | **ya lo hacemos** (por construcción, sin prueba) | ambos | Baja (añadir prueba) |
| No soltar lo que solo nombra un set o un argument buffer antes de que la GPU termine (marca de trabajo) | `hang-notes.md` L43-84 | `gpu_metal4.mm:1065-1086` (`deferred` por timeline), comentario en `metal_backend.mm:372-377` | ya lo hacemos | ambos | — |
| Pools del título por `newBufferWithBytesNoCopy`, sin espejos | `metal.rs` L825-848, `native/host.rs` L2421-2430 | `ddraw_presenter.mm:307` (DDraw sí lo hace). `x64_d3d12_bridge.cpp:1340-1356` y `:1508-1531`: `Map` da un **espejo** en el heap del guest; UPLOAD se copia **entero antes de cada `ExecuteCommandLists`** y READBACK después de cada espera (el propio código lo anota como pendiente) | **falta**, y rompe la regla de cero copias | D3D12 | Alta |
| Deallocator de no-copy que solo marca un atómico (corre en un hilo GCD) | `metal.rs` L850-885 | `ddraw_presenter.mm:307` usa `deallocator:nil` (el guest es dueño) | ya lo hacemos (sin deallocator) | ambos | — |
| Pasada que no se puede codificar: se descarta sola y el command buffer conserva sus señales de fence | `gfx.rs` L2026-2050 | `d3d12_device.cpp:691-695` descarta el draw; las señales van por `signalEvent` de la cola (`gpu_metal4.mm:1423`) | ya lo hacemos | D3D12 | — |
| Fallo de GPU en un command buffer: registrar y pagar en la CPU lo que debía | `gfx.rs` L2224-2275 | `metal_backend.mm:1131-1136` registra errores con `MTL4CommitOptions addFeedbackHandler` (D3D9). `gpu_metal4.mm:1414-1416` hace `commit:count:1` **sin opciones**: en la ruta D3D12 un fallo de GPU no se ve | **falta** en D3D12 | D3D12 | Alta |
| Command buffers perdidos (sin respuesta): darlos por perdidos a los 5/30 s y seguir | `gfx.rs` L3070-3125 | `gpu_metal4.mm:1088-1100` (`BeginFrame`) y `:1441-1449` (`Wait`) esperan para siempre y repiten el aviso cada 5 s | distinto (no hay recuperación) | ambos | Baja |
| Partir envíos largos en command buffers de N pasadas (tiempo límite de macOS) | `native-host.md` L2121-2127 | un command buffer por frame o lista | falta (no se ha visto el tiempo límite con nuestras cargas) | D3D12 | Baja |
| Entrada de heap de 24 B por tipo (VA / `gpuResourceID` / metadatos) escrita sin el header del runtime | `metal-backend.md` L377-395 | `d3d12_device.cpp:177-209`: el heap es un arreglo de CPU; "descriptor tables are open in this slice"; `x64_d3d12_bridge.cpp:1157-1163`: `CreateShaderResourceView` y los demás son pendientes que devuelven 0 | falta (lo cubre el agente de pipelines) | D3D12 | Media |
| Root constants en línea en el argument buffer de nivel superior (ranura 2, `setBytes`) | `metal-backend.md` L514-526 | `d3d12_device.cpp:718-722`: cada constante raíz va a un bloque del anillo, ligado por `MTL4ArgumentTable` | distinto (válido en Metal 4: no hay `setBytes`) | D3D12 | — |
| Un solo lock del host; leer y hacer hash de memoria del título fuera del lock; el timer no toma el lock si no hay nada pendiente | `glue.rs` L1-30, L271-297; `host-lock-second-pass.md` L90-106 | El guest x64 es de un solo hilo (`x64_d3d12_bridge.cpp:1358-1360`); D3D9 con sus propios mutex | no aplica a D3D12; D3D9 sin medir | D3D9 | Baja |
| `nextDrawable` en un hilo propio; con la ventana oculta, presentar sin dibujar | `present.rs` L44-56, L304-345, L376-440 | `gpu_metal4.mm:1585`, `metal_backend.mm:2581`, `ddraw_presenter.mm:545`: `nextDrawable` en el hilo del juego (Apple: bloquea hasta 1 s si no hay drawable) | **falta** | ambos | Media |
| Vsync y ritmo de frames | `present.rs`: el vsync por defecto de la capa; sin ritmo de frames | igual: nadie pone `displaySyncEnabled` | igual | ambos | — |
| HDR PQ (BGR10A2 + BT.2100 PQ + EDR) detrás de una variable | `present.rs` L74-94 | no hay | falta (no lo pide ningún juego) | — | Baja |
| Etiquetas en command buffers y encoders; estado de ejecución por encoder solo cuando se pide (cambia cómo corre la GPU) | `metal.rs` L36-41 | solo hay etiquetas de cola, evento y set (`gpu_metal4.mm:1125`, `:1135`) | falta | ambos | Baja |
| Tiempo por pasada con contadores de timestamp | `pass_time.rs` L1-5 | `docs/medicion.md:151-178` con `xctrace` Metal System Trace | distinto (lo nuestro basta) | ambos | — |
| Saltar despachos, draws y copias de tamaño 0 (la validación de Metal los rechaza) | `native-host.md` L2152-2160 | `d3d12_device.cpp:730,738` salta draws vacíos; `CopyBufferRegion` (`:755-759`) no revisa `bytes == 0` | parcial | D3D12 | Baja |
| Lo no implementado: se descarta el trabajo, se cuenta por motivo, se avisa una vez y una línea periódica lo resume | `glue.rs` L2036-2054 | `x64_d3d12_bridge.cpp:235-240` (`Pending`: avisa una vez, cuenta en `PendingCalls()` y devuelve `E_NOTIMPL` u otro HRESULT); en `:455-468` todo método sin cuerpo es `Pending`. Pero `d3d12_device.cpp:694` imprime **cada** draw saltado, y no hay línea periódica ni resumen al salir | parcial | D3D12 | Media |

#### Respuesta a los dos pendientes

1. **¿Registramos `recommendedMaxWorkingSetSize` al arrancar la GPU?** No. Solo se lee para informar memoria al juego: `gpu_metal4.mm:1453` lo usa para `DXGI_ADAPTER_DESC1` (`dxgi_device.cpp:58-59`; además pone el mismo valor en `DedicatedVideoMemory` y en `SharedSystemMemory`, así que un juego que los sume ve el doble), y `metal_backend.mm:5336` lo usa para D3D9, recortado a 32 bits. Ninguna línea de arranque lo imprime (`metal_backend.mm:2386-2390`, `gpu_metal4.mm:1112-1180`).
2. **¿Qué hace nuestro puente D3D12 con lo no implementado?** `Pending()` (`x64_d3d12_bridge.cpp:235-240`) imprime `[x64 d3d12] pendiente: <método> -> 0x<hr>` **una vez** por texto, lo cuenta en `PendingCalls()` y devuelve el HRESULT que elija la llamada. Un método sin cuerpo devuelve `E_NOTIMPL` (`:455-468`); las vistas (`CreateShaderResourceView` y compañía) devuelven 0 y no hacen nada (`:1157-1163`); las barreras sobre recursos no puenteados se saltan (`:1694`). En el frontend, un draw que no se puede preparar se descarta y suma a `skipped_draws_`, pero imprime una línea **por draw** (`d3d12_device.cpp:691-695`), y nada resume los contadores durante la partida. VIvid hace lo mismo en esencia (descartar sin perder las señales) y además avisa una vez por motivo y saca una línea periódica con los conteos.

#### Tareas concretas para el KANBAN

1. **gpu: línea de memoria al arrancar** (Alta, ambos). En `GpuDevice::Create` y en `MetalBackend::InitializeHeadless`, imprimir `recommendedMaxWorkingSetSize`, `hw.memsize` y `currentAllocatedSize` en la línea de arranque. Para D3D9 se imprime el valor real; el recorte a 32 bits es solo para el juego. Prueba: que la línea salga en `d3d9_bench`.
2. **gpu_metal4: errores de GPU visibles** (Alta, D3D12). Pasar un `MTL4CommitOptions` con `addFeedbackHandler` en `GpuDevice::Submit` (`gpu_metal4.mm:1416`), igual que `metal_backend.mm:1131`, y poner etiqueta al command buffer (serial y frame). Verificar con `MTL_DEBUG_LAYER=1` y `MACKY_GPU_LEGACY=1`.
3. **Puente x64 D3D12: `Map` sin copias** (Alta, D3D12/AoM). Cambiar el espejo de UPLOAD y READBACK (`x64_d3d12_bridge.cpp:1340-1356`, `:1508-1531`) por un `MTLBuffer` `newBufferWithBytesNoCopy` sobre un bloque del guest alineado a 16 KiB, o sea, el segmento del guest respaldado por el propio buffer. Así desaparecen `FlushUploads` y `RefreshReadbacks`. Mantener la regla de la marca de trabajo: el bloque del guest no se libera mientras la timeline no pase el último envío que lo usó.
4. **D3D12: lo no implementado se resume en vez de inundar el log** (Media, D3D12). `d3d12_device.cpp:694` debe avisar una vez por motivo y contar, no imprimir cada draw. Además, una línea cada N frames, y otra al salir, con `SkippedDraws()` y los totales de `PendingCalls()`.
5. **Presentación: `nextDrawable` fuera del hilo del juego y ventana oculta** (Media, ambos). Pedir el drawable en un hilo propio o, como mínimo, saltar la presentación cuando `NSWindow.occlusionState` no es visible (`gpu_metal4.mm:1585`, `metal_backend.mm:2581`, `ddraw_presenter.mm:545`). Probar minimizando Sims 2.
6. **Prueba de la regla "una alta o una baja por commit"** del set de residencia (Baja, ambos). Crear y destruir un buffer sin `Submit` en medio y comprobar que no se hacen las dos operaciones en el mismo `commit`.
7. **Esperas que no terminan** (Baja, ambos). En `BeginFrame` y en `Wait` (`gpu_metal4.mm:1092`, `:1446`), pasados ~30 s, registrar una sola vez "command buffer perdido", dar el valor por alcanzado y seguir. Antes hay que comprobar si `signalEvent` de una `MTL4CommandQueue` se dispara cuando el command buffer anterior falló.
8. **`CopyBufferRegion` con 0 bytes es un no-op** (Baja, D3D12), igual que los draws vacíos.

#### Qué no leí

`gfx.rs` entero (7.765 líneas: leí la creación de command buffers, `submit_passes`, la recuperación, la residencia y los fences, no la codificación de cada pasada ni el gate de `ExecuteIndirect`), `native/host.rs` salvo `pool_buffer`, `victory-gpu/src/host.rs` y `resource.rs` (son la ruta Windows/D3D12, que no corre en macOS), `victory-backend` salvo lo que cita `metal-backend.md`, `residency.rs`/`dense.rs` por dentro, y `native/textures.rs` (es del agente de texturas). No comprobé si nuestro guest x64 mapea la VA igual al puntero del host (necesario para la tarea 3).

### Pipelines, cachés y texturas (lectura del código de VIvid y de la parte gráfica de MetalHorizon)

Fuentes: VIvid `5957122b` (GPL-3.0) y MetalHorizon `e21b54be` (GPL-3.0), solo lectura, nada compilado ni ejecutado. Los hechos con URL fija están en `knowledge/vivid/gpu-pipelines-and-memory.md` (ampliado: sección "What the code shows"), `knowledge/vivid/textures-and-formats.md` (nuevo) y `knowledge/metalhorizon/rosetta-drm-hitch-and-performance.md` (sección nueva "Shader caches and GPU settings on the native route"). Rutas de "nosotros" relativas a `macky-core/` salvo que digan otra cosa.

#### Qué hace VIvid, en corto

- **Dos hosts, dos cachés.** En el host Metal nativo: traducciones GFX10 → DXIL en una caché por contenido (BLAKE3 de id del conversor + versión manual + bytes), bibliotecas MSC en `disk.rs` (clave = DXIL + entrada + layout raíz + **identidad del conversor: ruta, tamaño y mtime del `.dylib`**, más una etiqueta literal que se cambia a mano), y pipelines en muchos `MTLBinaryArchive` pequeños, escritos una sola vez, nombrados por hash del nombre de GPU **+ arquitectura de CPU**. En el host Wine/D3D12: `ID3D12PipelineLibrary` + "early list".
- **Sin índice `.keys`.** Cada búsqueda pasa todos los archivos cargados (hasta 64 pequeños y 2 GiB) con `FailOnBinaryArchiveMiss`. Lo compensan con topes y escrituras espaciadas (60 s, duplicando hasta 32 veces).
- **Listas con tope, no que solo crecen:** primeros binds 16.384 (prewarm), early list 8.192 con la corrida actual primero.
- **"Guessed pipelines" no es predicción:** es inferir el estado gráfico sin el registro de la consola. El precalentamiento real es: prewarm de traducciones al crearse cada shader (hilos = núcleos de rendimiento − 2, prioridad baja), compilación de pipelines en hilos `pipeline-compile` (LIFO: el último pedido primero) y, offline, `translate --cache` (solo traducciones) y `--pipelines` (todo el shader pack del juego, solo en el host Wine).
- **Presupuesto por cuadro:** 10 s desde el primer pipeline nuevo del cuadro; después 20 ms por pipeline hasta que uno se aplaza ("put off"), luego cero; un cierre del compilador gasta el resto del cuadro.
- **Memoria de cierres:** archivo vacío `crash-<hash("compiler crash", kern.osversion, DXIL de las etapas)>`; una actualización de macOS lo olvida. Pipeline > 60 s: rechazado esa corrida y no archivado.
- **Texturas:** detile en CPU (tablas de addrlib, MIT; ecuaciones XOR generadas por script) a staging lineal y subida; detección de cambios por hash de la memoria del título con un hilo escáner y sondas con presupuesto de 2 ms; BCPack se descomprime a BCn en la capa DirectStorage al cargar; copias idénticas comparten textura; presupuesto LRU opcional; quitar mips altos opcional.
- **MetalHorizon:** generación de cuadros por captura de ventana + `VTLowLatencyFrameInterpolation` (no toca el motor); MetalFX es el de D3DMetal (`D3DM_ENABLE_METALFX`); la caché de vkd3d-proton exige que la carpeta exista o recompila todo; caché de Mesa a 4 GB; DXVK reporta 3/8 de la memoria como VRAM.

#### Pendientes verificados

1. **Identificador de bundle y caché de Metal entre arquitecturas.** `sims2-mac/resources/Info.plist` declara `CFBundleIdentifier = com.mackygames.sims2` y `sims2-mac/CMakeLists.txt:27-38` lo usa como `MACOSX_BUNDLE_INFO_PLIST`; no fija `CMAKE_OSX_ARCHITECTURES`, así que el `.app` es de una sola arquitectura (arm64, sin Rosetta por regla del org). **El problema de VIvid (arm64 y x86-64 con el mismo id vaciándose la caché) no nos aplica al `.app`.** Sí aplica a lo que corre fuera de un bundle (pruebas, `d3d9_bench`, `macky_recomp`, binario lanzado sin `.app`): sin id comparten la carpeta de caché de Metal con cualquier otro proceso sin bundle. `aomretold-mac` aún no tiene `CMakeLists.txt` ni `Info.plist`. Nuestro sello de archive (`src/render_core/metal_backend.mm:682-686`) guarda versión de macOS + nombre de GPU, sin arquitectura: correcto mientras solo haya arm64.
2. **Afirmación de la KB (clave con identidad del conversor y memoria de cierres).** **El código la respalda**: identidad = `"{path} {len} {mtime}"` (`crates/victory-metal/src/msc.rs:329-331`), parte de la clave (`msc.rs:386-399`); memoria de cierres en `crates/victory-metal/src/disk.rs:71-88`, con clave de DXIL de etapas (`gfx.rs:1912-1923`, `metal.rs:701`). Matiz corregido en la KB: la caché genérica `victory-pipeline/src/cache.rs` usa id + versión numérica manual, no ruta/mtime; lo de ruta/tamaño/mtime es solo la de MSC.

#### Tabla

| idea | referente (archivo) | nosotros (archivo:línea) | estado | destino | prioridad |
|---|---|---|---|---|---|
| Archives escritos una sola vez, nunca se agrega a uno ya escrito | VIvid `crates/victory-metal/src/archive.rs:10-14` | `src/render_core/metal_backend.mm:655-660` (D3D9) sí; `src/render_core/shader_aot.mm:740-760,866,888` abre el archive existente, agrega y reescribe (justo lo que pierde pipelines) | ya en D3D9; **distinto** en `shader_aot` (sin uso, `docs/nx2apple-estudio.md:91`) | borrar o reescribir `shader_aot` antes de usarlo | Media |
| Índice `.keys` por archive y búsqueda solo en el archivo que lo tiene | VIvid no lo tiene (busca en todos, `archive.rs:1-8`) | `metal_backend.mm:647-653,4120-4135` (D3D9) sí; `src/render_core/gpu/gpu_metal4.mm:644-653` (D3D12) recorre todos los archives | D3D9 mejor que VIvid; **falta** en D3D12 | D3D12 (AoM) | Alta |
| Lista por usuario que solo crece + semilla en el bundle | VIvid: listas con tope 16.384/8.192 (`prewarm.rs:17-20`, `library.rs:118,490-496`) | `src/render_core/pso_list.cpp:158-165,228-256`; semilla copiada al `.app` en `sims2-mac/CMakeLists.txt:68-73` | ya (D3D9); VIvid distinto y peor para nuestra regla | **falta** para D3D12 | Alta |
| Paso de preparación paralelo antes del primer cuadro | VIvid: `translate --cache` y `--pipelines` offline (`apps/victory/src/warm.rs:1-13`, `prebuild.rs:1-13`) | `metal_backend.mm:3596-3633` (`Prepare`, hilos = `hardware_concurrency`, QoS user-initiated) | ya (D3D9); **falta** D3D12 | D3D12 | Alta |
| Prioridad del prewarm: primero lo que la corrida anterior usó en sus primeros cuadros | VIvid `crates/victory-gpu/src/prewarm.rs:1-20` | `Prepare` construye toda la lista en orden de archivo (`metal_backend.mm:3625-3626`) | distinto (bloqueamos hasta tener todo) | ambos, solo si la lista crece mucho | Baja |
| Pipeline que falta en juego: compilar fuera del hilo de render con presupuesto por cuadro y "put off" contado | VIvid `metal.rs:624-676`, `glue.rs:1724-1748`, `prewarm.rs:62-64` | D3D9 compila síncrono en el draw (`metal_backend.mm:4136-4145`); D3D12 compila al primer draw de cada topología (`frontends/d3d12/d3d12_device.cpp:256-265`) | **falta** | ambos (D3D12 primero: lo crea en `CreateGraphicsPipelineState`, se puede compilar en fondo desde ahí) | Media |
| Cola de compilación LIFO (lo último pedido primero) | VIvid `metal.rs:624-626` | no hay cola | falta | junto con la fila anterior | Baja |
| Memoria de cierres del compilador por (DXIL/MSL de etapas + build de macOS) | VIvid `disk.rs:71-88`, `gfx.rs:1912-1923`; NX2Apple `prebuild_failed.tsv` | nada (`grep crash` solo da comentarios) | **falta** | ambos; D3D12 más expuesto (MSC) | Media |
| Tope de 60 s por compilación, rechazada y no archivada | VIvid `archive.rs:783-840` | nada | falta | ambos | Baja |
| Clave de MSC con identidad del conversor en tiempo de ejecución | VIvid `msc.rs:329-331,386-399` | `frontends/d3d12/dxil_translator_msc.cpp:169-178`: `IR_VERSION_*` del header de compilación + target de despliegue | distinto (suficiente si el `.dylib` va dentro del `.app`, `CMakeLists.txt:199-201`; falla si se actualiza `/usr/local/lib` sin recompilar) | D3D12 | Baja |
| Rechazar MSC < 3.0 por un símbolo que 3.0 agregó | VIvid (`gpu-pipelines-and-memory.md`, regla de `IRCompilerSetFunctionConstantResourceSpace`) | enlazado, sin chequeo de versión mínima | falta | D3D12 | Baja |
| Escrituras de archive espaciadas (60 s, duplicando) | VIvid `archive.rs:42-51` | cada 10 s o 32 pendientes (`metal_backend.mm:5123-5126`) + compactación por niveles (`metal_backend.mm:661-663`) | distinto; la compactación lo cubre | — | — |
| Borrar carpetas `com.apple.gpuarchiver` viejas | NX2Apple | `metal_backend.mm:3570-3596` | ya (VIvid no lo hace) | — | — |
| Lookup con lista de archives vacía = miss sin llamar a Metal | VIvid `archive.rs:456-463` | D3D9 no adjunta nada si el índice no lo tiene (`metal_backend.mm:4126-4141`) | ya | — | — |
| Formatos BC4/BC5/BC6H/BC7, RG11B10, RGB9E5 y enteros en D3D12 | VIvid tabla en `docs/guessed-pipelines.md:984-1014` | `include/macky/gpu/gpu_types.hpp:27-34` y `gpu/gpu_metal4.mm:105-130`: solo BC1-3, sin BC4-7 | **falta** | D3D12 (AoM casi seguro usa BC7/BC5) | Alta |
| BC6H: DXGI 95 (UF16) → `BC6H_RGBUfloat`, 96 (SF16) → `BC6H_RGBFloat` | VIvid `docs/guessed-pipelines.md:1008` | no existe aún | falta (trampa a evitar al agregarlo) | D3D12 | Alta (junto con la fila anterior) |
| A4R4G4B4 a `ABGR4Unorm` | VIvid rota 4 bits cada texel en la subida (`textures.rs:621-630`) | swizzle de la textura, sin costo en CPU (`metal_backend.mm:2707-2714`) | ya, y mejor | — | — |
| Formatos que faltan: aviso con nombre + prueba de tamaño por formato | VIvid `docs/guessed-pipelines.md:984-986` | `dxgi_device.cpp:148,185` devuelven `DXGI_ERROR_INVALID_CALL` | distinto | D3D12: loguear el DXGI_FORMAT que falta, una vez | Media |
| Copias de reserva con tope | VIvid presupuesto LRU opcional (`docs/guessed-pipelines.md:412-432`) | tope fijo de 8 MB (`metal_backend.mm:527`) | ya (más simple) | D3D9 | — |
| Presupuesto de VRAM reportado al juego | VIvid: `recommendedMaxWorkingSetSize` − memoria del título (mín. 1.536 MiB); MetalHorizon: 3/8 de la RAM (`metalhorizon-common.sh:92-94`) | `frontends/dxgi/dxgi_device.cpp:57-59` reporta todo `recommendedMaxWorkingSetSize` como dedicada **y** compartida | distinto | D3D12 (AoM en Macs de 16 GB) | Media |
| Detile de texturas de consola, BCPack, XOR de addrlib | VIvid `crates/victory-formats/src/{texture,texture_xor,bcpack}.rs` | no aplica: D3D9/D3D12 de PC entregan datos lineales y BCn | no aplica | solo `gta6-mac` si apunta al build de Xbox | — |
| Detección de cambios por hash de memoria con presupuesto | VIvid `textures.rs:847-856,1133-1179` | D3D9 sube por `LockRect`/zona sucia explícita (`metal_backend.mm:2985-3018`) | no aplica (sabemos cuándo escribe el juego) | — | — |
| Generación de cuadros con interpolación de Apple | MetalHorizon `FrameGeneration/*` (captura + `VTLowLatencyFrameInterpolation`) | no hay | falta; opcional | ambos, como interruptor del lanzador; nunca para medir "ganarle a CrossOver" | Baja |
| Carpeta de caché de pipelines creada antes de arrancar | MetalHorizon `metalhorizon-common.sh:80-84` | `metal_backend.mm:751,827` crea `pso_archive` al leer o escribir | ya | — | — |

#### Tareas para KANBAN

1. **D3D12: lista de pipelines y "Preparando el juego" (AoM).** Reusar `PsoList` con una clave D3D12 (hash del DXIL de cada etapa + root signature + estado normalizado), anotarla en `CreateGraphicsPipelineState`, preparar en paralelo antes del primer cuadro y escribir archives con índice `.keys` en vez de recorrer todos (`gpu/gpu_metal4.mm:644-653`).
2. **D3D12: formatos BC4/BC5/BC6H/BC7 (+ sRGB), RG11B10, RGB9E5 y enteros de 8/16/32** en `gpu_types.hpp`/`gpu_metal4.mm`/`dxgi::ToGpuFormat`, con prueba de tamaño por elemento y una prueba GPU de BC6H con signo y sin signo; loguear una vez el `DXGI_FORMAT` no soportado.
3. **Memoria de cierres del compilador** (ambos backends): archivo `crash-<hash(build de macOS, MSL/metallib de las etapas)>` en la caché; el `Prepare` y el draw lo saltan; tope de 60 s por compilación.
4. **Pipeline que falta en juego, fuera del hilo de render**: cola LIFO, espera con presupuesto por cuadro y draw saltado con contador "put off" (D3D12 primero; D3D9 después de medir si hay tirones con la semilla).
5. **`shader_aot.mm`**: borrarlo o rehacer su camino legacy para escribir una sola vez (hoy abre, agrega y reescribe el mismo archive). Confirmar con Esteban antes de borrar.
6. **DXGI en Macs de 16 GB**: no reportar todo `recommendedMaxWorkingSetSize` como VRAM dedicada y compartida a la vez; probar "recomendado − memoria del proceso" o una fracción, midiendo en AoM.
7. **Herramientas sin bundle**: dar un `Info.plist` embebido (`-sectcreate __TEXT __info_plist`) con identificador propio a `d3d9_bench` y a los binarios de prueba que compilan pipelines, para que no compartan la carpeta de caché de Metal con otros procesos sin bundle.

#### Qué no se leyó

`docs/dxmt-metal4-estudio.md` y `docs/nx2apple-estudio.md` solo por búsqueda puntual; `texture_tests.rs` solo nombres de pruebas; de `textures.rs` (5.316 líneas) la cabecera, constantes de sondas, mips y `to_host`; `metal.rs`/`gfx.rs` de VIvid solo los tramos citados; `FrameOverlay.swift`, `FrameGenerationSection.swift` y los scripts `metalhorizon-steam.sh`/`-tool.sh` por encima.
