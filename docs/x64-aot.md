# Traductor x64 por adelantado (x86-64 → ARM64)

Mismo flujo que el de 32 bits: `macky_recomp juego.exe --out modulo.dylib` traduce el `.exe` entero en una corrida, sin cobertura, y `X64HybridExecutor::LoadNativeModule` lo carga. El intérprete se queda como respaldo de todo lo que el módulo no hace. Código: `include/macky/x64_recomp/x64_lifter.hpp`, `x64_native_abi.hpp`, `src/x64_recomp/x64_lifter.cpp`, `x64_native.cpp`; certificador `tools/x64_certify.cpp`.

Mecanismos estudiados en daisy (`docs/daisy-estudio.md`): traducir todo por adelantado y certificar contra Rosetta. El código es nuestro.

## 1. Descubrir el código

- **`.pdata` da todas las funciones con marco** (`RUNTIME_FUNCTION` begin/end). AoMRT_s.exe trae 217 816. Cada entrada, fragmentos encadenados incluidos, es una raíz con su rango exacto.
- Se suman el punto de entrada, los exports, los callbacks TLS y los destinos de `call rel32` que caen en código sin `.pdata` (funciones hoja). El rango de una raíz sin `.pdata` llega hasta la siguiente raíz.
- Dentro de una función se sigue por descenso recursivo: `jcc`/`jmp` dentro del rango son bloques; fuera del rango son saltos de cola.
- Tope de 6.000 instrucciones por función (`X64LiftOptions::max_instructions_per_function`): el tiempo de clang crece más rápido que el tamaño y dos funciones de ~17.000 instrucciones de AoM tomaban minutos. Las más grandes quedan al intérprete (`too big` en el reporte).
- Sin cobertura: el descubrimiento estático de 32 bits (`x86_static_discovery`) no sirve tal cual porque su decodificador es de 32 bits; en x64 `.pdata` hace ese trabajo. Lo que sí se reutiliza es el pipeline de `macky_recomp` (chunks, `--jobs`, `posix_spawn`, enlace atómico, progreso).

## 2. Estado entre el ejecutor y el código nativo

- `macky_x64::X64State` (`x64_native_abi.hpp`): 16 GPR, `rflags`, `rip`, bases `gs`/`fs`, puntero `ymm` a los 16 registros XMM/YMM del hilo (`X64CpuState::ymm`, los comparten código nativo e intérprete sin copias), contador de instrucciones y presupuesto, caché de ventanas de memoria y los ganchos del ejecutor. La misma definición se compila en el anfitrión y se emite en el módulo (una macro, una sola fuente); su hash es el ABI del módulo.
- Dentro de una función los registros se leen y escriben directo en `X64State` (referencias `r0`…`r15` sobre un puntero `__restrict`: clang los mantiene en registros del anfitrión y guarda solo donde hace falta) y los flags aritméticos viven en seis `bool` locales (clang borra los que nadie lee), que se empacan en `rflags` en las fronteras: llamadas a ganchos, salidas y retornos. Cada salida vuelca y retorna en su propio sitio. La primera versión tenía los 16 registros como locales y un único bloque de salida `X_` al que saltaban todos los accesos a memoria; con miles de aristas fusionando 22 valores, clang tardaba 13 min en un chunk de AoM (una función de 1.900 instrucciones: 23 s; con este modelo, 2,2 s).
- **Memoria:** el invitado x64 no es plano (segmentos de `X64GuestMemory`). Cada acceso prueba en línea la ventana más reciente; si falla, una rutina fuera de línea prueba las otras 7 (y sube la que acierte al primer lugar) y si tampoco, llama `translate`, que llena una ventana (alineada a 1 MiB, dentro de un segmento, sin páginas guardia). Si no hay memoria, el código vuelca el estado y sale con `rip` en esa instrucción: el intérprete la repite y entrega la excepción con su lógica de siempre (access violation, guard page).
- **Códigos de salida de una función nativa:** `RET` (retornó, `rip` = dirección sacada de la pila), `EXIT` (seguir en el ejecutor desde `rip`), `EXIT_INTERP` (el intérprete ejecuta primero la instrucción de `rip`), `STOP` (una corrida anidada paró el programa). Las tramas nativas de los llamadores solo propagan el código: el estado completo ya está en `X64State` y en la pila del invitado, así que abandonar tramas nativas siempre es correcto.
- **Entradas:** cada inicio de bloque es una entrada, y los bloques se cortan cada 32 instrucciones (también entradas). El ejecutor marca un bit por byte de la imagen; al llegar el intérprete a una entrada, salta al código nativo. Así, después de una salida, el siguiente bloque vuelve a ser nativo.

## 3. ABI de Windows x64 y llamadas

- El código traducido no usa la convención de llamadas: los argumentos ya están en RCX, RDX, R8, R9 y la pila del invitado (con su shadow space), igual que en el `.exe`. `call` empuja la dirección de retorno real en la pila del invitado.
- `call rel32` a una función traducida y verificada es una llamada directa de C++; al volver se comprueba que `rip` sea la dirección de retorno esperada.
- Llamada indirecta, a una función sin traducir o sin verificar, o import (`call [rip+IAT]` lleva al trampolín): gancho `call`, que corre el ejecutor anidado hasta que `rip` vuelve a la dirección de retorno con `RSP` en su sitio. Si `RSP` sube por encima del marco (longjmp, unwind de SEH a un llamador), la trama nativa se abandona.
- Instrucción con largo conocido pero sin traducción (SSE, `div`, `cpuid`, `syscall`, cadenas…): gancho `step`, que corre solo esa instrucción en el intérprete y sigue nativo. Largo desconocido: `EXIT`.
- `jmp` indirecto (tablas de `switch` incluidas): siempre salto de cola por el gancho `call` con la dirección de retorno que está en `[rsp]`; si el destino es un punto de reanudación vuelve a código nativo por el `switch` de entrada; si no, el intérprete corre hasta el siguiente punto de reanudación. Un despacho interno sobre todos los líderes hacía funciones C++ de 25.000 líneas que clang tardaba minutos en compilar; el `switch` de entrada cubre solo los puntos de reanudación (inicio, retornos de `call` y destinos de saltos hacia atrás). Registrar los casos de las tablas de `switch` como puntos de reanudación queda para la siguiente versión.

## 4. Excepciones y código que cambia

- Las excepciones del invitado no pasan por el código nativo: toda falla sale al intérprete en la instrucción exacta, y `KiUserExceptionDispatcher`, VEH y SEH por `.pdata` corren como hoy. El unwinder lee `.pdata` del `.exe`, que describe la pila del invitado, y esa pila es idéntica con código nativo o interpretado.
- **Anti-tamper que descifra `.text`:** cada función lleva el hash de sus bytes del archivo. La primera vez que se entra se compara con la memoria viva; si difiere, queda deshabilitada para siempre (interpretada). Las funciones con alguna página de la imagen escribible (el código que se descifra a sí mismo) corren nativas, pero se comparan sus bytes en **cada** entrada y nunca quedan verificadas: el código traducido no las llama directo y no se guarda en caché la ventana de memoria de esas páginas. Si una escritura cae sobre los bytes de una función de estas que está corriendo, la escritura sale al intérprete (`own_writes`).
- El módulo solo se carga si el ABI, la base de la imagen y el hash del código del `.exe` coinciden.

## 5. Primera versión: qué se traduce

Enteros de propósito general en 8/16/32/64 bits con REX y r8–r15: `mov` (todas las formas), `movzx`/`movsx`/`movsxd`, `lea`, `add or adc sbb and sub xor cmp`, `test`, `inc dec neg not`, `mul`/`imul` (1, 2 y 3 operandos), `shl shr sar rol ror`, `push pop`, `xchg`, `cmovcc`, `setcc`, `cbw/cwde/cdqe`, `cwd/cdq/cqo`, `leave`, `bswap`, `nop`, `jcc jmp call ret`, prefijos `gs:`/`fs:`. Lo demás con largo conocido pasa por el gancho `step`.

SSE2/SSSE3 de enteros y movimientos (con prefijos 0/66/F3/F2, registro o memoria): `movdqa movdqu movaps movups movapd movupd` (carga y guardado), `movss movsd movq movd`, `andps andnps orps xorps` (y `pd`), `shufps shufpd`, `pxor pand pandn por`, `padd/psub` b/w/d/q, `pmuludq`, `pcmpeq` b/w/d, `punpck*`, `pshufd`, `pmovmskb`, corrimientos `psll/psrl/psra` por inmediato y `psrldq pslldq`, `pshufb`, `palignr`. Se emiten con los vectores de clang (`__attribute__((vector_size(16)))`), que se vuelven instrucciones NEON. Son el lazo del hash del anti-tamper de AoM: antes de traducirlas, el 53 % de los pasos dentro de funciones traducidas iba al gancho `step`.

Pasos de presupuesto, exactos: el presupuesto llega justo hasta el siguiente evento del ejecutor (refresco de `KUSER_SHARED_DATA` cada 4.096 pasos, fin del cuanto del hilo, tope de pasos). Cada bloque, antes de correr, comprueba que sus instrucciones quepan; si no, sale al intérprete en su propia dirección, que corre hasta el evento y vuelve a la siguiente entrada. Las salidas a mitad de bloque suman solo lo que ya corrió, y las instrucciones del gancho `step` las cuenta el intérprete. Así cada cambio de hilo y cada lectura del reloj virtual ocurren en el mismo paso que con el intérprete solo: `x64_hybrid_aom` da los mismos pasos por hilo con y sin módulo. La primera versión revisaba el presupuesto solo en los saltos hacia atrás, con un tope de 64 Ki pasos: se pasaba del evento hasta un bloque entero y los hilos de fondo de AoM terminaban con otros pasos (122.389 contra 122.337).

Perfil: `MACKY_X64_NATIVE_PROFILE=N` cuenta las direcciones que van al gancho `step` y las que corre el intérprete, y la prueba imprime las N más frecuentes con sus bytes.

## 6. Verificación

- `tools/x64_certify.cpp`: formas x64 generadas (REX.W, r8–r15, `[r15+disp32]`) × estados al azar, corridas en x86_64 bajo Rosetta, en el intérprete y en el módulo nativo, comparando registros, flags definidos y memoria. En `ctest` (`x64_certify`).
- Certificador (2026-12-09): 2.106 formas (620 de SSE, con 4 registros XMM al azar por caso), 33.696 casos, **0 fallas** en intérprete y en nativo contra Rosetta; 5 min 24 s. Primera versión: 1.491 formas, 23.856 casos. Encontró dos diferencias del intérprete con Rosetta, ya corregidas: `cmpxchg` de 32 bits siempre escribe EAX con extensión a cero (y el registro destino en un fallo), y `shld`/`shrd` de 32 bits con cuenta 0 limpia la mitad alta.
- Medición en AoMRT_s.exe (2026-12-09, `macky_recomp AoMRT_s.exe --out aom.dylib`, 12 núcleos): 217.816 entradas de `.pdata`, 220.608 raíces; **204.219 funciones traducidas (201.484 de `.pdata` = 92,5 %)**, 3 demasiado grandes, 16.386 no decodificables en la entrada (cifradas por el anti-tamper hasta que se descifran por `#UD`: el intérprete las corre). 4.625.530 instrucciones: **88,9 % nativas**, 9,0 % por el gancho `step` (casi todo AVX con VEX y `xadd`), 95.808 salidas. 818 unidades, compilación 6 min 40 s, módulo de 354 MB con 530.064 entradas. Con SSE y segmentos de presupuesto: 1.141.450 entradas, módulo de 514 MB, compilación 11 min 22 s.
- Ejecución en AoMRT_s.exe (`x64_hybrid_aom` con `MACKY_X64_NATIVE=<dylib>`, 396.445.088 pasos hasta el primer import sin shim):

  | | Primera versión (4ddbc2b) | Con SSE y presupuesto exacto |
  |---|---|---|
  | Pasos nativos puros | 151,5 M (38,2 %) | 390,4 M (98,5 %) |
  | Gancho `step` | 210,7 M (53,1 %) | 0,49 M (0,12 %) |
  | Interpretados | 34,2 M (8,6 %) | 4,95 M (1,25 %) |
  | Pasos por hilo iguales al intérprete | no (falla la prueba) | sí |
  | Tiempo (intérprete solo: 25,8 s) | 20,1 s | 2,75 s |

  Lo que queda: el gancho `step` es casi todo `pblendw` (66 0F 3A 0E); los interpretados son un comparador de 4 instrucciones y un lazo de 65.536 vueltas en funciones que no se descifran a tiempo, más el resto de segmento en cada evento del ejecutor.
- Siguiente: `pblendw`, VEX/AVX (`vmovups`, `vmovdqu`, `vpxor`, `vzeroupper`, `vmulps`) y `xadd` nativos; casos de las tablas de `switch` como puntos de reanudación.
