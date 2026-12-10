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
- **Entries:** the function start, `call` return sites, backward-jump targets and, for the budget, one entry every 24–40 instructions in address order (an existing leader is reused when there is one; otherwise the block is cut). The executor marks one bit per image byte; when the interpreter reaches an entry it jumps into native code, so after an exit the next block is native again.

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

Integer SSE2/SSSE3 and moves (0/66/F3/F2 prefixes, register or memory): `movdqa movdqu movaps movups movapd movupd` (load and store), `movss movsd movq movd`, `andps andnps orps xorps` (and `pd`), `shufps shufpd`, `pxor pand pandn por`, `padd/psub` b/w/d/q, `pmuludq`, `pcmpeq` b/w/d, `punpck*`, `pshufd`, `pmovmskb`, `psll/psrl/psra` by immediate and `psrldq pslldq`, `pshufb`, `palignr`, `pblendw blendps blendpd`. They are emitted with clang vector types (`__attribute__((vector_size(16)))`), which become NEON instructions. They make up AoM's anti-tamper hash loop: before they were translated, 53 % of the steps inside translated functions went to the `step` hook.

Pasos de presupuesto, exactos: el presupuesto llega justo hasta el siguiente evento del ejecutor (refresco de `KUSER_SHARED_DATA` cada 4.096 pasos, fin del cuanto del hilo, tope de pasos). Cada bloque, antes de correr, comprueba que sus instrucciones quepan; si no, sale al intérprete en su propia dirección, que corre hasta el evento y vuelve a la siguiente entrada. Las salidas a mitad de bloque suman solo lo que ya corrió, y las instrucciones del gancho `step` las cuenta el intérprete. Así cada cambio de hilo y cada lectura del reloj virtual ocurren en el mismo paso que con el intérprete solo: `x64_hybrid_aom` da los mismos pasos por hilo con y sin módulo. La primera versión revisaba el presupuesto solo en los saltos hacia atrás, con un tope de 64 Ki pasos: se pasaba del evento hasta un bloque entero y los hilos de fondo de AoM terminaban con otros pasos (122.389 contra 122.337).

Perfil: `MACKY_X64_NATIVE_PROFILE=N` cuenta las direcciones que van al gancho `step` y las que corre el intérprete, y la prueba imprime las N más frecuentes con sus bytes.

Compile time. What makes clang slow is not the amount of code but its shape:

- **Statement expressions** (`({ ...; v; })`): clang gives each result its own temporary and, with the entry switch, each one became *phi* nodes in hundreds of blocks (300,000 in a single AoM function: 16.7 s → 3.1 s once removed). Memory accesses use `MX_PD(v, ea, n, w, rip)`, which declares the pointer as a statement.
- **Entry switch cases:** each one is an edge to a label in the body. Making every leader an entry multiplied the biggest function's time by 4.5, so budget entries are spaced out (entries: 1.14 M → 549 K).
- **Exits:** every memory access and every budget check has an exit; packing the flags inline at each one was about 10 % of the IR. They now call one cold out-of-line routine, `mx_xc`.
- **Order:** `macky_recomp` compiles the biggest units first, so the slow ones do not run alone at the end.

## 6. Verification

- `tools/x64_certify.cpp`: generated x64 forms (REX.W, r8–r15, `[r15+disp32]`) × random states, run as x86_64 under Rosetta, in the interpreter and in the native module, comparing registers, defined flags and memory. Part of `ctest` (`x64_certify`).
- Certifier (2026-12-09): 2,142 forms (656 SSE, with 4 random XMM registers per case), 34,272 cases, **0 failures** in the interpreter and in native code against Rosetta; 3 min 2 s. First version: 1,491 forms, 23,856 cases. It found two interpreter differences from Rosetta, both fixed: 32-bit `cmpxchg` always writes EAX zero-extended (and the destination register on a mismatch), and 32-bit `shld`/`shrd` with a count of 0 clears the upper half.
- Measurement on AoMRT_s.exe (2026-12-09, `macky_recomp AoMRT_s.exe --out aom.dylib`, 12 cores): 217,816 `.pdata` entries, 220,608 roots; **204,219 translated functions (201,484 from `.pdata` = 92.5 %)**, 3 too big, 16,386 not decodable at the entry (encrypted by the anti-tamper until it decrypts them on `#UD`: the interpreter runs them). 4,625,530 instructions: **88.9 % native**, 9.0 % through the `step` hook (mostly VEX AVX and `xadd`), 95,808 exits. 818 units, 6 min 40 s compile, 354 MB module with 530,064 entries. Module compile (CPU summed over the 12 cores is the stable figure; wall time depends on what else runs on the machine):

  | Version | Entries | Module | CPU | Wall |
  |---|---|---|---|---|
  | SSE, every leader an entry (`5f65f23`) | 1,141,450 | 514 MB | 6,737 s | 11 min 22 s |
  | Spaced entries, no statement expressions, cold exits, biggest first | 548,977 | 411 MB | 5,205 s (−23 %) | 9 min 43 s (shared machine, load 22) |
- Run on AoMRT_s.exe (`x64_hybrid_aom` with `MACKY_X64_NATIVE=<dylib>`, 396,445,088 steps up to the first import without a shim):

  | | First version (4ddbc2b) | SSE and exact budget (5f65f23) | `pblendw`, spaced entries |
  |---|---|---|---|
  | Pure native steps | 151.5 M (38.2 %) | 390.4 M (98.5 %) | 390.6 M (98.5 %) |
  | `step` hook | 210.7 M (53.1 %) | 0.49 M (0.12 %) | 1,078 steps |
  | Interpreted | 34.2 M (8.6 %) | 4.95 M (1.25 %) | 5.76 M (1.45 %) |
  | Per-thread steps equal to the interpreter | no (the test fails) | yes | yes |
  | Time (interpreter only: 25.8 s) | 20.1 s | 2.75 s | 2.75 s |

  Still interpreted: a 4-instruction comparator and a 65,536-iteration loop in functions that are not decrypted in time, plus the rest of the segment at each executor event (slightly more with spaced entries).
- Next: native VEX/AVX (`vmovups`, `vmovdqu`, `vpxor`, `vzeroupper`, `vmulps`) and `xadd`; `switch` table cases as resume points.
