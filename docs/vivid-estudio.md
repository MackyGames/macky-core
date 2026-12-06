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
