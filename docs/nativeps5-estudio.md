# Estudio nativeps5: qué tomar para la CPU de `macky-core`

nativeps5 traduce por adelantado el código x86-64 de juegos de PS5 a un programa arm64 de macOS, sin JIT ni intérprete. Es el par más cercano a lo que hacemos (x86-64 → ARM64 en Apple Silicon, Metal 4, juegos que el usuario trae). Este documento sirve para decidir: cada punto dice qué hacen, qué hacemos hoy, la brecha y qué haría yo. Prioridad: lo que desbloquea a *AoM Retold* (x64) y lo que acelera a *The Sims 2* (x86, 4,5–5,6 FPS hoy, [KANBAN.md](../KANBAN.md), "In progress").

Los hechos de referencia, con su fuente exacta, están en la KB: `knowledge/nativeps5/cpu-translation-and-runtime.md` y `knowledge/nativeps5/game-data-gpu-and-components.md` (`kb search "tier-1"`, `kb search "tso"`). La KB global no cubre traducción binaria; todo sale de la fuente de abajo y del código de `macky-core`.

## Fuente

| Alias | Qué es |
|---|---|
| `NPS5` | `referentes/nativeps5/` (computerguy526/nativeps5, commit `1c99ed5`, GPL-2.0-only). Repo paraguas: docs, perfiles por juego, scripts, parches de Mesa. **El traductor no está aquí**: vive en el componente `nativeps5-recomp`, que no se clonó. Lo que digo del traductor sale de los docs del paraguas, que citan sus archivos (`pkg/disasm/cfg.go`, `carry_liveness.go`, `pkg/lifter/arm64_lifter_tso.go`, `nps5_tier1.c`) |

Archivos más útiles: `docs/reference/architecture.md` (secciones 1–2), `docs/playbook.md` (filas 44, 45, 86, 87, 127–131, 145), `docs/learnings.md`, `CHANGELOG.md` (v1.4.1, v1.4.2, v1.1), `games/README.md`, `README.md`, `NOTICE`, `components.lock`.

## 0. Resumen: las cinco recomendaciones, en orden

1. **AoM: entregar excepciones al invitado en `X64HybridExecutor`** (bloqueo actual en `0x143778d44`). nativeps5 no lo resuelve: exige un volcado ya descifrado y no documenta código automodificable. Es trabajo nuestro, pero es lo único que destraba AoM. Detalle en [§1.6](#16-excepciones-código-cifrado-y-automodificable).
2. **Traducción perezosa persistente ("tier-1") en lugar de interpretar** lo que el estático no vio, para Sims 2 y AoM. Es su mecanismo central y encaja palabra por palabra con nuestra regla híbrida de [PLAN.md](../PLAN.md#2-híbrida-solo-si-la-estática-falla-y-no-hay-solución). Hoy el intérprete se come ~72 % del hilo principal de Sims 2. [§1.2](#12-código-no-visto-sin-intérprete-tier-1).
3. **Sims 2: medir por cubetas antes de optimizar el lifter.** En nativeps5 el código del juego era 0,8–7,4 % de la CPU y el 70 % eran esperas y `yield`. Nuestro dylib bajó a la mitad los traspasos al intérprete sin subir los FPS: el cuello puede no estar en la CPU traducida. [§1.8](#18-dónde-se-va-la-cpu).
4. **Lifter x86: flags como locales + liveness de flags + sacar los caminos fríos.** Hoy cada instrucción aritmética escribe `cf/zf/sf/of/af/pf` en `X86State`, y clang no puede borrar esas escrituras porque la memoria del juego puede apuntar a `s`. Proteger cada cambio con prueba diferencial y una corrida larga del juego. [§1.4](#14-flags-simd-y-calidad-del-código).
5. **AoM: memoria x64 como `host = guest + sesgo` y un lifter x64 sembrado desde `.pdata`.** `X64GuestMemory` busca el segmento en cada acceso; un lifter x64 necesita que traducir una dirección sea una suma. nativeps5 tradujo 681 043 funciones en 427 s. [§1.5](#15-memoria-invitadohost).

Fuera de las cinco, pero ya decidido para cuando haya hilos reales: **TSO por software con lista de relajación por función** ([§1.3](#13-orden-de-memoria-tso)).

---

## 1. CPU: traducción x86-64 → arm64

### 1.1 Descubrimiento de código y saltos indirectos

**nativeps5.** Grafo de control estático sobre el ELF completo (`pkg/disasm/cfg.go`). Hallazgos que costaron caro:
- Tablas de salto cuyo registro base lo carga **el llamador** (un despachador de intérprete *threaded* sin `LEA` en su propio CFG): se resuelven anotando la base de cola y **re-decodificando cuando ya se conocen los llamadores**. El descubrimiento depende del orden. Ese arreglo sumó 975 funciones y quitó un `FATAL unresolved jump` (playbook, fila 86).
- Funciones empaquetadas sin alinear: `-packed-layout` y semilla después de cada `UD2` (`NPS5_SEED_AFTER_UD2`). MMX u otras formas raras solo con `-allow-unsupported` en el perfil del juego (CHANGELOG v1.4.1).

**macky-core hoy.** `X86StaticLifter::BuildCfg` (`include/macky/x86_lifter.hpp`) parte de raíces de cobertura (`MACKY_COVERAGE`) y `extra_roots`. `macky_recomp` (`tools/macky_recomp.cpp`) solo traduce lo que el juego **ejecutó** (llamadas e `icall` vistas); desde `93546de` también casos de `switch` y entradas de vtable vistas. Un `jmp` indirecto sin destino conocido cae al intérprete (`X86BlockEnd::IndirectJump`). En x64 no hay lifter: `X64HybridExecutor` (`src/x64_recomp/x64_hybrid.cpp`) interpreta todo.

**Brecha y recomendación.** Seguimos atados a lo que se jugó. Tomar dos cosas: (a) recuperar tablas de salto estáticamente, con re-decodificación tras conocer llamadores, en `BuildCfg`; (b) la lista estática de funciones por SHA-256 del `.exe` que ya propuso [nx2apple-estudio.md §2.4](nx2apple-estudio.md#24-brechas-y-recomendación), punto 1. Para AoM, `.pdata` da 217 816 funciones gratis: es la semilla natural del lifter x64.

### 1.2 Código no visto sin intérprete (tier-1)

**nativeps5.** No hay intérprete. Si en ejecución aparece una función que el estático no vio, el programa **lanza el mismo traductor offline**, compila esa función, la guarda en disco ("tier-1") y sigue. Un fallo se compiló en 4,1 s. Cada fallo queda en `tier1_misses.jsonl` con un campo `detail`. Lecciones (playbook filas 86–87, CHANGELOG v1.4.2):
- Si el traductor no está, el juego muere (`translator_spawn_failed`). Ahora el build copia el traductor dentro de su carpeta de salida (`<out>/tier1_bin/`).
- El programa guarda rutas absolutas al traductor y su caché: mover la carpeta rompe el primer fallo (problema abierto).

**macky-core hoy.** Lo no traducido lo corre el intérprete de `X86HybridExecutor` (`src/x86_recomp/x86_hybrid.cpp`), cada vez. Para aprender lo que falta hay que volver a jugar con `MACKY_COVERAGE` y correr `macky_recomp` a mano. `WriteStaticCacheIfDecrypted` (`x86_hybrid.cpp`, ~línea 1307) guarda el `.text` descifrado, pero nada lo vuelve a traducir solo. Según el KANBAN, tras ~45 G pasos el hilo 1001 pasa ~72 % en `RunLoop` y ~22 % en `IsGuestRangeMapped`, los dos del intérprete.

**Brecha y recomendación (punto 2 del resumen).** Implementar tier-1 sin cambiar la regla de producción:
1. El intérprete cuenta entradas a funciones sin código nativo. Al pasar un umbral, encola la VA.
2. Un hilo de fondo levanta esa función con `X86StaticLifter`, compila un dylib pequeño (los chunks y `WriteIfChanged` de `macky_recomp` ya existen), lo carga con `dlopen` y registra sus entradas. Mientras tanto, sigue el intérprete.
3. Cada fallo va a `tier1_misses.tsv` en la carpeta de caché del usuario (VA, motivo, hash de los bytes). El próximo `macky_recomp` lo une al dylib principal. Así la segunda sesión ya no interpreta.
4. Rutas relativas a la carpeta de caché, no absolutas. El lifter vive dentro del runtime (no un binario externo que se pueda borrar).
5. Para AoM, la clave es el **hash de los bytes descifrados**, y el disparador natural es `NtFlushInstructionCache` (el anti-tamper lo llama justo antes de saltar al código descifrado).

El intérprete se queda como red de seguridad mientras compila. No copiar lo fatal de nativeps5.

### 1.3 Orden de memoria (TSO)

**nativeps5.** Accesos que preservan TSO por defecto (`LDAPR`/`LDAPUR`/`STLUR`), salvo que el análisis pruebe que el acceso es privado del hilo. No mencionan el modo TSO por hardware del chip: lo hacen por software. Cuesta +18 % de instrucciones y +9,7 % de CPU. Una versión más rápida que trataba toda la pila como privada dio 13,6 millones de resultados prohibidos en un *litmus test* (prueba que busca ordenamientos imposibles en x86); el 91,5 % de los accesos a pila están en marcos cuya dirección se escapa. `LOCK`/`XCHG`/`CMPXCHG` van a atómicos LSE (`casal`, `ldaddal`, `swpal`, `caspal`). Se puede relajar por función con un archivo revisable (`NPS5_TSO_RELAX_FILE`), vacío por defecto, con la física siempre estricta (playbook filas 44, 129, 130).

**macky-core hoy.** x86 usa hilos **cooperativos** en un solo hilo del host (`x86_hybrid.hpp`, "Cooperative guest threading"); x64 tiene un solo hilo invitado (`x64_hybrid.cpp`: "LOCK: one guest thread, already atomic"). Hoy no hay carrera posible. [PLAN.md](../PLAN.md#reglas-que-aplican-a-las-dos) dice "barreras solo donde el análisis muestre acceso compartido" y [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación) propuso `GuestSyncPoint`.

**Brecha y recomendación.** No urge mientras sigamos en un solo hilo. Cuando pasemos a hilos reales (lo vamos a necesitar por rendimiento), la evidencia de nativeps5 contradice el "solo donde haga falta": lo seguro es **ordenado por defecto y relajado por prueba**, no al revés. Elegiría su política: accesos ordenados salvo privados probados, lista de relajación por función en el perfil del juego, `LOCK` a LSE y un *litmus test* en `tests/`. `GuestSyncPoint` sirve como complemento, no como reemplazo. Antes de eso, comprobar en macOS 26 si el bit TSO del chip está disponible fuera de Rosetta (sigue abierto en PLAN).

### 1.4 Flags, SIMD y calidad del código

**nativeps5.**
- **Liveness de flags** ya incluida: `CALL` mata CF/OF/ZF/SF/PF/AF; `RET`/`UD2`/`HLT` no dejan flags vivas; tampoco una llamada de cola (playbook fila 128).
- **Liveness de carriles vectoriales:** de 5,05 a 1,84 instrucciones del host por instrucción x86 en un microbenchmark, pero olvidó el registro índice de un `gather` y el juego se cayó a los 50–60 s. Regla que sacaron: todo cambio del traductor pasa por una corrida larga del juego.
- AVX2 y FMA (`VPERMD`, `VPGATHERQD`, `VFMADDSUB`). Un *fuzzer* diferencial contra Rosetta encontró `VPHMINPOSUW`, `VPERMILPD` y `VRCPSS` mal traducidas. Corpus oráculo de FEX-Emu en cada cambio.
- Sacar los caminos fríos a otra sección (`-cold-outline`): −15,7 a −19,6 % de instrucciones calientes.
- x87: no lo documentan (PS5 compila con SSE).

**macky-core hoy.** `X86State` (prelude de `src/x86_recomp/x86_lifter.cpp`) guarda `cf, zf, sf, of, af, df` y `pf_byte` como campos de `s`; `alu_add/alu_sub/alu_logic` los escriben en cada instrucción. Los GPR ya son locales (`MACKY_LX_ENTER`, línea ~1029) justamente porque la memoria del juego puede apuntar a `s`; las flags no. x87 en `double`. Prueba diferencial en `tools/x86_difftest.cpp` y `x86_difftest_fp.cpp`. En x64, SSE..SSE4.2 + AVX 128/256 en el intérprete.

**Brecha y recomendación (punto 4).** Mover las flags a locales dentro de cada cuerpo (guardar en `s` solo en las fronteras, como los GPR) y calcular solo las que estén vivas, con la regla de `CALL`/`RET` de arriba. Es el mayor ahorro barato que veo en el código generado. Después, caminos fríos fuera de la función caliente. Proteger cada cambio con `x86_difftest` y una sesión larga de Sims 2 (su lección del `gather`). El x87 exacto como oráculo sigue como en [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación), punto 3.

### 1.5 Memoria invitado/host

**nativeps5.** El mapeo identidad es imposible en macOS arm64: las bases bajas caen en el `__PAGEZERO` de 4 GiB, `0x2_0000_0000` es la caché compartida de dyld y `0x10_0000_0000` una reserva de la GPU. Regla: **host = guest + un sesgo constante (2^40)**, una sola vista contigua. Traducir es una suma, nunca una búsqueda, y el nulo sigue nulo. Páginas del host de 16 KiB contra 4 KiB del invitado: un acceso atrapado se ejecuta sobre un mapeo alias (~3 µs, 86 formas de instrucción probadas). macOS cuenta una página una vez por mapeo: los alias inflan el *footprint* (architecture.md §2, memory.md).

**macky-core hoy.** x86 ya lo hace: `GuestMemory` reserva 4 GiB planos (`kSpan`) y el código levantado usa `guest_mem + a` sin comprobar. x64 no: `X64GuestMemory` (`include/macky/x64_recomp/x64_hybrid.hpp`) es una lista de segmentos y cada `Read`/`Write` busca el suyo.

**Brecha y recomendación (punto 5).** Antes del lifter x64, reemplazar `X64GuestMemory` por una reserva grande con sesgo constante (`host = guest + base`), al estilo de nativeps5, con `PROT_NONE` donde no hay nada mapeado y el fallo convertido en excepción del invitado (lo que exige el punto 1). Ojo con el *footprint* si se agregan alias.

### 1.6 Excepciones, código cifrado y automodificable

**nativeps5.** Parte de un volcado descifrado: nunca ve código cifrado y no documenta código automodificable. En el host sí tiene un manejador de fallos para las vigilancias de escritura de la GPU, con pilas de señal alternas protegidas (256 KiB por hilo) para que un fallo dentro del manejador no las desborde (CHANGELOG v1.1). No hay nada sobre entregar excepciones al código del juego.

**macky-core hoy.** `X64HybridExecutor` arma `KiUserExceptionDispatcher` y el puntero `Wow64PrepareForException` como en Windows, pero **no entrega excepciones al invitado** (`x64_hybrid.hpp`, líneas ~222–234). AoM para en `0x143778d44` con un opcode inválido justo después de `NtProtectVirtualMemory` + `NtFlushInstructionCache` ([aomretold-mac/AGENTS.md](../../aomretold-mac/AGENTS.md), "Abierto").

**Brecha y recomendación (punto 1).** Trabajo propio, sin referente aquí: al `#UD` (y luego a los fallos de memoria), armar `EXCEPTION_RECORD` + `CONTEXT` en la pila del invitado, llamar al gancho de `Wow64PrepareForException` si está puesto y después `RtlDispatchException` sobre `.pdata`. Confirmar antes desensamblando el gancho `0x143896b99`, como ya dice el Kanban de AoM. Para nuestro x86, el mecanismo `verify_ranges` de `LiftOptions` (comparar bytes al entrar) ya cubre código que se reescribe; para x64, el tier-1 con clave por hash de bytes descifrados (§1.2) es el equivalente.

### 1.7 Runtime: SO, hilos, GPU, audio y entrada

| Área | nativeps5 | macky-core | Qué haría |
|---|---|---|---|
| SO | HLE en la frontera de llamada: ~1 300 exportaciones (kernel, libc, pad, audio) del fork de AnyPS5, compiladas arm64 y enlazadas | Igual en espíritu: shims nativos (`win32_shims`, `x64_shims_crt.cpp`, `x86_shims_*`) | Nada nuevo. Su dato útil: adelgazar shims calientes (malloc+free 13,4 → 6,8 ns, reloj 16,1 → 2,9 ns). Revisar `HeapAlloc` y el reloj virtual en Sims 2 con esa vara |
| Hilos | pthreads reales con nombre; hilos que alimentan la GPU con QoS de tiempo real (−6 % de tiempo de cuadro); `_umtx_op` WAIT/WAKE | Cooperativos sobre un hilo (x86), un hilo (x64) | Al pasar a hilos reales: nombrarlos, QoS por rol y *back-off* en los `yield` (ver §1.8). Su TLS "rápido" causó un *use-after-free*: no reinventar TLS sin pruebas |
| Memoria | Sesgo constante, límite propio de memoria (salida 86 a 37/48 de la RAM) | x86 plano; x64 por segmentos | §1.5. El límite propio es buena idea para AoM (36 GB de datos) |
| GPU | AGC → Kyty o AnyPS5 → Vulkan → KosmicKrisp (Mesa) → Metal 4 | D3D9/D3D12 directo a Metal 4, una sola capa | **No copiar la pila Vulkan.** Ellos la aceptan porque Kyty ya existía; nuestra regla de una sola capa sigue en pie |
| Audio / entrada | Audio por las librerías de AnyPS5; mandos por SDL (DualSense con hápticos) | `dsound`/`winmm`, `dinput8` sobre SDL | Nada que cambiar |

### 1.8 Dónde se va la CPU

**nativeps5.** En un nivel de ASTRO BOT el código del juego era **7,4 %** de la CPU del proceso (otra muestra: 0,8 %), y **70 %** eran esperas, despertares y `yield` del kernel. Había 60–95 mil `scePthreadYield` por cuadro; un *back-off* de 50 µs bajó la CPU. Optimizar el código del juego "no puede mover el cuadro" (playbook filas 127, 145; learnings "Game-side CPU patches"). En niveles de 5 000 draws el cuello era un *lock* lector-escritor más dos búsquedas en mapas por cada lectura de memoria del invitado en el back-end gráfico: de 87–146 µs a 9–12 µs por draw (frame-rate.md, "CPU-bound levels").

**macky-core hoy.** El KANBAN dice que el dylib `93546de` bajó los traspasos al intérprete de 42 M a 22 M sin mejorar los FPS a la vista. `docs/medicion.md` define las métricas pero no hay un reparto por cubetas.

**Recomendación (punto 3).** Antes de más trabajo en el lifter, una corrida de Sims 2 en el barrio con Time Profiler y cubetas fijas: intérprete, código levantado, shims, `x86_d3d9_bridge`, esperas y `yield` del planificador cooperativo, y tiempo de GPU. Si las esperas o el puente D3D9 dominan, el punto 4 espera. Es barato y evita lo que nativeps5 documenta varias veces: optimizar lo que no limita el cuadro.

---

## 2. Motor genérico, datos por juego y "preparar el juego"

**nativeps5.**
- Todo lo de un juego vive en `games/<title id>/`; el código lee el perfil y nunca menciona un juego. Un `scripts/check.sh` acepta solo los archivos permitidos (games/README.md).
- `game.tsv` tipado por `schema.tsv`. `patches.py` es **solo datos** (`ast.literal_eval`), parchea el binario **traducido**, nunca el volcado: entrada de función + desplazamiento + palabra original **comprobada** + palabra nueva, atado al *build ID*; vuelve a firmar.
- Reemplazos de funciones del juego por dirección + sha256 en un JSON por título; con otro build, `nps5 build` se niega.
- Listas de pipelines con solo posiciones y hashes, verificadas contra la copia del jugador ("ningún trozo de 64 bytes del juego adentro") y un `.verified` comprometido.
- Flujo del jugador: clonar un repo → componentes fijados en `components.lock` (~40 min de build) → `nps5 build` (traduce y enlaza; ~11 min para ASTRO BOT) → `nps5 cache prepare` (shaders: 16–18 min la primera vez) → `nps5 run`. El volcado queda de solo lectura; compresión APFS opcional.

**macky-core hoy.** Misma regla (nada del juego en git; el dylib sale del `.exe` del usuario, `tools/macky_recomp.cpp`). `ImageCodeHash` ata un módulo a su `.exe`. Faltan: perfil de datos tipado por juego para el runtime, parches comprobados contra la palabra original y el sello de lo derivado.

**Recomendación.** Coincide con [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación), puntos 4 y 5; nativeps5 agrega dos detalles que vale la pena copiar en diseño: **comprobar la palabra original antes de parchear** (nunca escribir a ciegas) y un **validador de la carpeta de perfil** que rechace cualquier archivo no previsto. Para los usuarios: el "preparar" debe guardar rutas relativas (su fallo de carpetas movidas).

## 3. Rendimiento medido (para calibrar expectativas)

- Traducción: 681 043 funciones en 427 s (SAROS); ASTRO BOT 369 s. Un fallo tier-1: 4,1 s.
- TSO por software: +18 % instrucciones, +9,7 % CPU.
- Juego: ASTRO BOT ~30 FPS en el mapa y 15–17 FPS en su nivel más pesado (M4 Pro, MetalFX desde 720p), por debajo de la consola; Unity ~88–115 FPS. Ninguna escena está limitada por el código traducido: limitan la GPU, la preparación de draws del back-end o la memoria (architecture.md §5).

Lectura: una traducción AOT completa y segura es viable y su costo no domina. Lo que domina en ellos es el back-end gráfico y la sincronización; en nosotros, hoy, el intérprete.

## 4. Licencia y qué no copiar

- **Licencia:** GPL-2.0-only en el repo paraguas y en los tres *forks*; solo `kosmickrisp/` es MIT. `macky-core` no es GPL: **no se copia ni una línea** del traductor, el runtime ni los scripts. Se estudian mecanismos y se citan (regla de `referentes/` en [AGENTS.md](../AGENTS.md)).
- AstroHybrid (`imnotsharingmyname/pcportastrobot`) no tiene licencia: ni leerlo como fuente de código.
- **No copiar el diseño:** la pila AGC → Vulkan → KosmicKrisp → Metal (dos saltos); lo fatal sin traductor (`translator_spawn_failed`); las rutas absolutas en el programa traducido; el "sin intérprete" absoluto (nosotros lo conservamos como red mientras compila el tier-1).

## 5. Componentes externos (no clonados)

`components.lock` apunta a estos repos. Para que Esteban decida si se agregan a `tools/referentes.sh`:

| Repo | Qué es | Licencia | ¿Agregar? |
|---|---|---|---|
| https://github.com/computerguy526/nativeps5-recomp | Traductor x86-64 → arm64, runtime y empaquetador (tag `v1.4.5`, `696d0db`) | GPL-2.0 | **Sí, el más valioso**: ahí están `cfg.go`, `carry_liveness.go`, `arm64_lifter_tso.go`, `nps5_tier1.c` y sus docs `rewriter.md`, `threads.md` |
| https://github.com/wie-project/PS4Recomp | Upstream del anterior | GPL-2.0 | Opcional, solo si el fork no basta |
| https://github.com/computerguy526/nativeps5-kyty | Back-end GPU (KytyPS5 + AstroHybrid) | GPL-2.0 | No: pila Vulkan |
| https://github.com/Jetsku/KytyPS5 | Upstream de Kyty | GPL-2.0 (código original de InoriRus MIT) | No |
| https://github.com/computerguy526/nativeps5-anyps5 | Librerías de sistema PS5 y driver AGC para arm64 macOS | GPL-2.0 | No (HLE de PS5, no de Windows) |
| https://github.com/boykopovar/AnyPS5 | Upstream de AnyPS5 | GPL-2.0 | No |
| https://gitlab.freedesktop.org/mesa/mesa | KosmicKrisp (Vulkan sobre Metal 4) | MIT | Solo si algún día estudiamos Metal 4 desde Vulkan |
| https://github.com/imnotsharingmyname/pcportastrobot | AstroHybrid | Sin licencia | No |
