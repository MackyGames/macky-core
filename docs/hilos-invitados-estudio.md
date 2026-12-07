# Hilos invitados reales en `X64HybridExecutor` (y luego `X86HybridExecutor`)

Estudio de diseño, no implementación. Fecha: 2026-12-06. Base: `main` `01da661`.

Glosario mínimo (una frase cada uno):

- **Hilo invitado:** un hilo del juego de Windows (lo que crea `CreateThread` o `NtCreateThreadEx`).
- **Hilo nativo / del host:** un hilo real de macOS (`pthread`), que el sistema reparte entre los núcleos.
- **Hilo verde (cooperativo):** varios hilos invitados que se turnan dentro de un solo hilo del host; nunca corren dos a la vez.
- **Carrera (data race):** dos hilos tocan el mismo dato a la vez y al menos uno escribe; el resultado depende de quién llegue primero.
- **Candado (mutex):** un objeto que deja pasar a un solo hilo a la vez por una sección de código.
- **Variable de condición (condvar):** la forma de dormir un hilo hasta que otro le avise, sin gastar CPU.
- **TSO (Total Store Order):** el orden de memoria de x86: cada núcleo ve las escrituras de los demás en el orden en que se hicieron. ARM64 es más débil: puede reordenar lecturas y escrituras entre sí.
- **Atómico LSE:** instrucciones de ARM64 (`casal`, `ldaddal`, `swpal`) que leen, modifican y escriben memoria en un solo paso indivisible, el equivalente de `lock cmpxchg` / `lock xadd` / `xchg`.
- **Punto seguro (safe point):** un lugar entre dos instrucciones invitadas donde el estado de la CPU invitada está completo y guardado; ahí se puede pausar un hilo sin dejarlo a medias.
- **TEB:** el bloque por hilo de Windows (pila, id del hilo, TLS, cadena de excepciones); en x64 se lee por `gs:`.
- **TLS:** almacenamiento local de hilo: variables que tienen un valor distinto en cada hilo.

---

## 1. Recomendación

**Hilos nativos: cada hilo invitado corre en su propio `pthread`.** La inclinación de Esteban se confirma. Todos los referentes que corren juegos de Windows a velocidad real lo hacen así (Wine, CrossOver, Rosetta 2, FEX-Emu, Box64, nativeps5, VIvid; §3), y AoM es un RTS con render D3D12, FMOD y PlayFab en hilos: con hilos verdes todo eso queda en un solo núcleo y no le ganamos a CrossOver, que es la vara del org (`../AGENTS.md`, "Regla de rendimiento").

Pero **no se pasa de un hilo a concurrencia total en un solo salto.** El camino elegido:

1. **Primero, hilos nativos con un candado de ejecución** (*run lock*): cada hilo invitado ya tiene su `pthread`, su pila, su TEB y sus esperas reales con condvar, pero solo uno ejecuta código invitado a la vez. El candado se suelta en cada espera, `Sleep`, syscall que bloquea y cada N pasos. Esto **desbloquea AoM ya** sin tener que arreglar antes todas las carreras del ejecutor.
2. **Ese mismo candado, con turnos en orden fijo, es el modo determinista** de pruebas y depuración (`MACKY_THREADS=serial`). Reemplaza al planificador cooperativo con fibras del x86: el mismo código sirve para los dos modos, sin fibras, porque cada hilo ya tiene su propia pila del host.
3. **Después se suelta el candado por partes** (candados finos por estructura, atómicos LSE para `LOCK`, lecturas/escrituras con orden TSO) hasta que los hilos corren de verdad en paralelo (`MACKY_THREADS=concurrent`, el modo de producción).

Es el mismo camino que recorrió QEMU: años con TCG de un solo hilo y candado global, y luego MTTCG (2.9, 2017) soltando el candado por estructura. Lo elijo frente a "hilos verdes primero, nativos después" porque los hilos verdes obligan a construir fibras y un planificador que luego se tira; el candado de ejecución es código que se queda (modo determinista) y cada paso hacia la concurrencia se mide por separado.

**`X86HybridExecutor` no se toca ahora.** Su modelo cooperativo con fibras funciona para Sims 2 y su cuello no está medido (nativeps5-estudio §1.8 pide medir antes). El núcleo nuevo (tabla de hilos, esperas, APC) se diseña sin depender del x64 para que el x86 migre cuando una medición lo justifique (§7).

---

## 2. Lo que hay hoy (confirmado en el código)

| Pieza | Estado | Fuente |
|---|---|---|
| Hilos x64 | `NewGuestThread` crea un `KObject::Thread` con handle e id y lo apunta en `State::threads`; **nunca corre**. `NtCreateThreadEx` valida flags y la lista de atributos (solo `PsAttributeClientId`) y llama a lo mismo | `src/x64_recomp/x64_shims_crt.cpp:138-151`, `:1539-1600` |
| Esperas x64 | Una espera que no se puede cumplir: con timeout, `AdvanceVirtualClock(timeout)` y `STATUS_TIMEOUT`; sin timeout, `StopSyscall` ("it would block forever"). `NtYieldExecution` devuelve `STATUS_NO_YIELD_PERFORMED`. `NtDelayExecution` infinito detiene la corrida | `x64_shims_crt.cpp:1067-1076`, `:1440-1537` |
| Tabla de handles | Una sola para NT y Win32: `std::unordered_map<uint64_t, shared_ptr<KObject>>`, `next_handle` sin candado | `x64_shims_crt.cpp:92-125` |
| Mutex invitado | Dueño fijo `kGuestThreadId` (`kTid`) en todas las esperas | `x64_shims_crt.cpp:1188` |
| CPU x64 | Un solo `X64CpuState cpu_` en el ejecutor; `Interp` se construye con `exec.cpu_`; `Arg()` y `SyscallArg()` leen `cpu_` | `include/macky/x64_recomp/x64_hybrid.hpp:461`, `x64_hybrid.cpp:169`, `:2752`, `:2829` |
| `gs` base | Campo `gs_base` dentro de `X64CpuState` (ya es por estado de CPU) | `x64_hybrid.hpp:40` |
| TEB/PEB | Un TEB fijo en `kTebVa = 0x7FFD0000`, `ClientId.UniqueThread = kGuestThreadId (0x1004)` | `x64_hybrid.hpp:152,180`, `x64_hybrid.cpp:2215-2225` |
| TLS estático | `LoadPe` copia la plantilla `.tls` a un bloque y pone `TEB.ThreadLocalStoragePointer[0]`; `RunTlsCallbacks(reason)` existe y acepta `reason` | `x64_hybrid.hpp:285-293` |
| Reloj | `VirtualMicros() = steps_/100 + (++clock_bump_)`; `KUSER_SHARED_DATA` se refresca cada 4096 pasos | `x64_hybrid.cpp:2236-2251`, `:3006` |
| `LOCK` | El prefijo `F0` se ignora: "one guest thread, already atomic" | `x64_hybrid.cpp:1879` |
| Memoria | `X64GuestMemory`: vector de segmentos con un `mutable size_t last_` como caché de búsqueda; `Map` agrega segmentos | `x64_hybrid.hpp:93-128`, `x64_hybrid.cpp:78-100` |
| Acceso a memoria del intérprete | Centralizado en `Interp::Load/Store/LoadBytes/StoreBytes` | `x64_hybrid.cpp:302-319` |
| Caché de traducción x64 | **No hay.** El intérprete decodifica de la memoria invitada en cada paso; `NtFlushInstructionCache` no hace nada por eso | `x64_shims_crt.cpp:507-511` |
| Excepciones | `X64ExceptionState` por proceso: listas VEH/VCH, tablas de funciones, y `dispatches`/`active` (anidamiento de entregas en curso) | `x64_exceptions.cpp:144-175` |
| Ventanas | Colas de mensajes por hilo invitado (id = `gs:[0x48]`), `std::mutex mu_` y `SetThreadsRunConcurrently(true)` para que `SendMessage` entre hilos espere | `include/macky/x64_recomp/x64_shims_user32_windows.hpp:39-80` |
| Puente D3D12 | Asume un solo hilo invitado | `x64_d3d12_bridge.cpp:1358-1360` (citado en `docs/vivid-estudio.md`) |
| x86 | Cooperativo: `GuestThread` por hilo, una pila del host por hilo (fibras, `macky_fiber_switch`), round robin sobre reloj virtual, **una sola página TEB en `kTebBase` que se intercambia** al cambiar de hilo, cola de APC por hilo, `SuspendThread` real | `include/macky/x86_hybrid.hpp:153-216`, `:540-646`; `docs/sintomas.md` (filas de `TerminateThread`, `QueueUserAPC`, fibras) |

AoM (confirmado en `aomretold-mac/AGENTS.md` y `KANBAN.md`): el anti-tamper del inicializador #15 crea 2 hilos con `NtCreateThreadEx` (inicios `0x1437afe08` y `0x1437abd74`, parámetro `0x2710`), descifra funciones al atrapar `#UD` desde su gancho en `Wow64PrepareForException`, y atiende la ruta de registros de depuración. Hoy la corrida para antes (`PBLENDVB` en `0x1436f7455`, 277 831 813 pasos), así que todavía no ha esperado a esos hilos.

**Supuesto:** `0x2710` = 10 000; probablemente un intervalo en ms de un hilo vigía (chequeos periódicos de integridad o depurador). No está desensamblado.

---

## 3. Cómo lo resuelven los referentes

| Referente | Modelo de hilos | Orden de memoria | Código que cambia | Fuente |
|---|---|---|---|---|
| **nativeps5** | `pthread` reales con nombre; hilos que alimentan la GPU con QoS alta (−6 % de tiempo de cuadro); `_umtx_op` WAIT/WAKE | TSO por software: `LDAPR`/`STLUR` por defecto salvo acceso privado probado (+18 % instrucciones, +9,7 % CPU); tratar toda la pila como privada dio 13,6 M resultados prohibidos en un *litmus test*. `LOCK` → LSE. Lista de relajación por función | No ve código cifrado | `docs/nativeps5-estudio.md` §1.3, §1.7, §1.8 |
| **x86recomp (nx2apple-estudio)** | — | Sin barrera por instrucción; `lock`/`xchg` seq_cst; un `GuestSyncPoint` con barrera seq_cst al entrar y salir de cada primitiva Win32 de sincronización | — | `docs/nx2apple-estudio.md` §2.2, §2.4 |
| **VIvid** | Un hilo del host por hilo del título; dos bases GS por hilo (la del host y la del TEB) que se intercambian en cada cruce (~370 ns); un solo candado del host, con hash de memoria fuera del candado | Rosetta (no aplica) | — | `docs/vivid-estudio.md` §1, tabla de rendimiento |
| **Metal Horizon (Forza)** | — | — | La protección reescribe su código sin parar; Rosetta vacía **toda** la tabla de traducciones y congela todos los hilos 100-300 ms. FEX conserva las traducciones y no lo sufre | `docs/metalhorizon-estudio.md` §2 |
| **Wine / CrossOver** | Un hilo Unix por hilo de Windows, TEB propio por hilo. Sincronización por `wineserver`, luego esync/fsync en Linux, `ntsync` en el kernel de Linux; en macOS CrossOver usa semáforos Mach (msync) | Corre x86 nativo o bajo Rosetta: no emula orden | Nativo | Conocimiento público, **no verificado en esta sesión** (`gitlab.winehq.org/wine/wine`, `dlls/ntdll/unix/thread.c`) |
| **Rosetta 2** | Un hilo nativo por hilo x86 | **Modo TSO por hardware** del chip (bit `ACTLR.TSOEN`), que el kernel activa solo para procesos de Rosetta | Traducción AOT + JIT con caché compartida | Linux `[PATCH 0/4] arm64: Support the TSO memory model` (lists.infradead.org, 2024-05); TSOEnabler (saagarjha) |
| **FEX-Emu** | Un hilo del host por hilo invitado; caché de código compartida | `LDAPR`/`STLR` (LRCPC 1-4) para cargas y escrituras normales; los accesos desalineados se parchean en caliente (*backpatching*) a una secuencia con barreras; usa el TSO del chip donde el kernel lo expone (Asahi) | Detecta escrituras a páginas de código protegidas e invalida por página | Hilo LKML "Implement unaligned atomic emulation" (2025-11/2026-01, respuestas de R. Houdek y W. Deacon) |
| **Box64** | Hilos nativos; bloques del dynarec compartidos, creación bajo candado | Opción `BOX64_DYNAREC_STRONGMEM` (apagada por defecto, por rendimiento) | Páginas de código protegidas contra escritura; un bloque "sucio" se retraduce | Documentación de Box64, **de memoria, no verificado en esta sesión** |
| **QEMU** | Primero TCG de un hilo con round robin; MTTCG (2.9) soltó el candado global por estructura | Barreras en el código generado según el modelo del invitado | `tb_invalidate_phys_page` por página | Conocimiento público, **no verificado en esta sesión** |

**Lo que dicen juntos:**

1. Todos los que corren a velocidad real usan un hilo del host por hilo invitado. Nadie serio usa hilos verdes en producción.
2. Sin el bit TSO del hardware, el estándar es `LDAPR`/`STLR` + atómicos LSE (FEX, nativeps5), no barreras "solo donde haga falta". Esto corrige `PLAN.md` ("barreras solo donde el análisis muestre acceso compartido"), como ya dijo nativeps5-estudio §1.3.
3. La caché de traducción se comparte entre hilos y se invalida **por página**, nunca entera (lección de Metal Horizon).
4. macOS **no** ofrece el modo TSO a procesos que no son Rosetta. Las vías son una kext de terceros (TSOEnabler, solo M1, inaceptable para un `.app`) o una pregunta sin respuesta en los foros de Apple sobre `thread_set_x86_64_compat` con un *entitlement* de Rosetta. Se sigue diseñando sin TSO por hardware; si Apple lo abre, se activa por hilo y se apagan las barreras.

---

## 4. Arquitectura propuesta

### 4.1 Qué pasa a ser por hilo

Un objeto `X64Thread` por hilo invitado (en el ejecutor, no en los shims):

| Campo | Hoy | Por qué es por hilo |
|---|---|---|
| `X64CpuState cpu` (incluye `gs_base`) | `cpu_` del ejecutor | Registros |
| Pila invitada (reserva de `SizeOfStackReserve` del PE o del `StackSize`/`MaximumStackSize` de `NtCreateThreadEx`) + página de guarda | una pila fija | Windows da una pila por hilo |
| TEB propio (0x2000) en direcciones distintas, `gs_base` = ese TEB | uno en `kTebVa` | `gs:[0x30]` Self, `0x08/0x10` límites de pila, `0x48` id, `0x58` TLS, `0x68` LastError, `0x1480` TlsSlots, `0x1780` TlsExpansionSlots |
| Bloque de TLS estático (copia nueva de la plantilla `.tls`) | uno | `__declspec(thread)` |
| `steps` local + `step_end` | `steps_`, `step_end_` | Presupuesto y diagnóstico por hilo; el total global es un atómico que se suma por lotes |
| `call_depth`, `guest_call_rsp[]`, `guest_call_slot[]`, `guest_call_failed`, `guest_call_result` | del ejecutor | `CallGuest` anidado es una pila de llamadas de **ese** hilo |
| `context_replaced`, `pending_stop*`, `syscall_stop`, `prev_rip`, `rip_history` | del ejecutor | Estado de la instrucción/syscall en curso |
| Entregas de excepción en curso (`dispatches`, `active`) | dentro de `X64ExceptionState` | Cada hilo tiene su propio anidamiento de excepciones |
| Cola de APC de usuario + bandera *alerted* | no existe | `NtQueueApcThread`, esperas alertables |
| `suspend_count`, solicitud de pausa (atómico), contexto publicado | `KObject::suspend_count` | `NtSuspendThread`/`NtGetContextThread` |
| `exit_code`, terminado | no existe | `GetExitCodeThread`, esperar el handle del hilo |
| Condvar propia para dormir | no existe | Esperas reales |

**Cómo se llega a él sin tocar los miles de líneas de shims:** un `thread_local X64Thread* t_cur` dentro del ejecutor. `Cpu()`, `Arg()`, `SyscallArg()`, `CallGuest()`, `StopRun()`, `ResumeGuest()` y `DeliverException()` leen `t_cur`. Los shims ya reciben `X64CpuState& cpu` por parámetro y llaman a `e.Arg(i)`: siguen igual. `Interp` se construye con `t_cur->cpu`.

### 4.2 Qué queda compartido y con qué candado

| Estructura | Uso | Candado propuesto |
|---|---|---|
| Memoria invitada | Toda instrucción | **Ninguno en el camino caliente.** Antes del modo concurrente, cambiar `X64GuestMemory` por la reserva `host = guest + sesgo` (ya en `KANBAN.md`, "x64: memoria host = guest + sesgo"). Con segmentos, `Map` realoca el vector y `last_` es una carrera; con sesgo no hay nada que buscar |
| Heap invitado (`heap_live_`, `heap_free_`, `heap_class_`, `heap_next_`) | `HeapAlloc`/`malloc` | Un `std::mutex` del heap (Windows también serializa el heap del proceso salvo `HEAP_NO_SERIALIZE`). Medir; si pesa, listas libres por hilo |
| `vregions_`, `guard_pages_`, `image_sections_` | `VirtualAlloc/Protect/Query` | Un candado de memoria virtual (lector-escritor). `guard_pages_` se consulta en cada `Load`: pasar a un bit por página en la reserva con sesgo para leerlo sin candado |
| Tabla de handles y `KObject` (`State`) | Todas las esperas y handles | Un candado de objetos (como el `wineserver`, pero en proceso). Cada espera bloqueante duerme en una condvar sin tenerlo |
| `trampolines_`, `trampoline_by_key_` | `GetProcAddress`, despacho de imports | Arreglo de tamaño fijo (64 Ki ranuras ya reservadas) con contador atómico: el despacho lee sin candado; crear uno toma un mutex |
| `handlers_`, `syscalls_` | Despacho | Solo lectura después del arranque. Regla: registrar antes de `Run`; un `RegisterImport` durante la corrida toma el candado y sube `handlers_gen_` atómico |
| `loader_modules_` (PEB->Ldr) | `LoadLibrary`, recorridos del anti-tamper | Candado de cargador (el *loader lock* de Windows: `PEB.LoaderLock`) |
| VEH/VCH, `top_filter`, tablas de funciones | Entrega de excepciones | Lector-escritor (Windows usa un SRW lock) |
| `import_log_` | Diagnóstico | Buffer por hilo, se une al final |
| Reloj (`clock_bump_`, refresco de `KUSER_SHARED_DATA`) | Tiempo | §4.6 |
| Ventanas | Mensajes | Ya tiene `mu_`; encender `SetThreadsRunConcurrently(true)` |
| Puente D3D12 | Render | D3D12 es *free-threaded* por contrato: listas de comandos por hilo, la cola es segura entre hilos. Un candado por `Device`/cola al principio; luego por objeto |
| `exit_requested_` | `ExitProcess` | Atómico; todos los hilos lo ven en su siguiente punto seguro |

Orden fijo de candados para no caer en *deadlock* (dos hilos esperándose mutuamente): cargador → objetos → memoria virtual → heap → trampolines. Ningún candado se tiene mientras se ejecuta código invitado (ni dentro de `CallGuest`).

### 4.3 El candado de ejecución y los dos modos

- **`serial` (determinista):** un testigo (*token*) de ejecución. Solo el hilo que lo tiene interpreta. Lo cede en cada espera bloqueante, `Sleep`, `NtYieldExecution` y cada N pasos (cuanto fijo, p. ej. 100 000). El siguiente se elige en round robin por orden de creación entre los ejecutables. Reloj = pasos globales (como hoy). Mismas entradas → misma corrida, paso por paso.
- **`concurrent` (producción):** sin testigo. Cada hilo corre libre; la sincronización es la de los objetos y la memoria (§4.4, §4.5). Reloj real.

El modo se elige al crear el ejecutor (`MACKY_THREADS=serial|concurrent`). Los tests siempre en `serial`. Durante la transición (pasos 1-5 del plan) `concurrent` aún no existe: corre `serial` con cuanto, que ya usa `pthread` y condvars reales.

### 4.4 Orden de memoria y atómicos

- **`LOCK` + `ADD/SUB/AND/OR/XOR/INC/DEC/NEG/NOT/ADC/SBB/BTS/BTR/BTC/XADD/CMPXCHG/CMPXCHG8B/CMPXCHG16B` y `XCHG` con memoria (bloqueo implícito):** `__atomic_*` con `__ATOMIC_SEQ_CST` sobre el puntero del host; clang los baja a LSE (`ldaddal`, `ldclral`, `ldsetal`, `ldeoral`, `swpal`, `casal`, `caspal`). Las que no tienen instrucción directa (`ADC`, `NEG`, `BTx`) van con un bucle `casal`. Las banderas se calculan del valor viejo que devuelve el atómico.
- **Atómico desalineado que cruza 16 bytes (*split lock*):** raro y el propio kernel de Linux se niega a emularlo (W. Deacon, hilo LKML). Respaldo: candado global por franjas (hash de la dirección) y se registra una vez con la dirección. Si AoM lo usa, aparece en el log.
- **Cargas y escrituras normales en modo `concurrent`:** `Load` = `__atomic_load_n(…, __ATOMIC_ACQUIRE)` (→ `LDAPR` con LRCPC, `LDAR` sin él) y `Store` = `__atomic_store_n(…, __ATOMIC_RELEASE)` (→ `STLR`). Eso da TSO salvo el reordenamiento escritura→lectura, que x86 también permite. Desalineadas: carga normal + `DMB ISHLD` después; escritura con `DMB ISH` antes. `MFENCE` → `DMB ISH`; `LFENCE`/`SFENCE` → barreras de carga/escritura.
- **Política:** ordenado por defecto, relajado por prueba (lista por función en el perfil del juego), con *litmus test* en `tests/` (decidido ya en nativeps5-estudio §1.3). `GuestSyncPoint` de x86recomp (barrera seq_cst al entrar y salir de cada primitiva de sincronización) se añade también: es barato y cubre los shims escritos en C++.
- En modo `serial` nada de esto hace falta (un solo hilo toca la memoria a la vez y el traspaso del testigo ya es una barrera completa), así que `Load/Store` siguen con `memcpy`. Una plantilla por modo evita pagar el costo cuando no se usa.

**Supuesto a medir:** en el intérprete, el costo de `LDAPR/STLR` frente a la decodificación por paso es pequeño (nativeps5 midió +9,7 % de CPU en código *traducido*, donde pesa mucho más). Hay que confirmarlo con el banco de §6.

### 4.5 Esperas reales, APC y alertable

- Cada `KObject` sincronizable lleva una lista de esperadores. `NtWaitForSingleObject/MultipleObjects`: bajo el candado de objetos se revisa; si no se cumple, el hilo se apunta como esperador y duerme en **su** condvar con el timeout convertido a reloj del host (o a reloj virtual en `serial`). `NtSetEvent`, `NtReleaseSemaphore`, `NtReleaseMutant`, el fin de un hilo y el cierre de un proceso despiertan a los esperadores que corresponda (evento manual: todos; automático y semáforo: los que alcancen; `WaitAll`: solo si todos los objetos se cumplen a la vez, revisado bajo el candado).
- Mutex abandonado: si un hilo termina siendo dueño, el siguiente que lo toma recibe `STATUS_ABANDONED_WAIT_0 + i` (`0x80`), como Windows.
- `RtlEnterCriticalSection` y `SRWLock`/`WaitOnAddress`/`RtlWaitOnAddress`: una tabla de direcciones → lista de esperadores (es lo que hace `ntdll` sobre *keyed events*). El camino rápido lo hace el propio código invitado con `lock cmpxchg`, que ahora sí es atómico.
- **APC:** cola por hilo. `NtQueueApcThread` encola y, si el destino está en espera alertable, lo despierta; la espera devuelve `STATUS_USER_APC` (`0xC0`) después de correr los APC en ese hilo con `CallGuest` (el mismo esquema que ya funciona en x86, `docs/sintomas.md`, fila de `QueueUserAPC`). `NtTestAlert` los vacía. `NtAlertThread` despierta sin APC.
- `Sleep`/`NtDelayExecution`: dormir de verdad en `concurrent`; avanzar el reloj virtual solo para ese hilo en `serial` (como el x86 hoy: "`Sleep` duerme solo al hilo que llama").

### 4.6 Reloj virtual frente a reloj real

- `serial`: el reloj sigue saliendo de los pasos (global, determinista). Cuando **todos** los hilos vivos duermen o esperan, salta al vencimiento más cercano (regla que ya prueba el x86).
- `concurrent`: reloj real del host (`mach_continuous_time` convertido a 100 ns para QPC, `GetTickCount`, `InterruptTime`). Con hilos de verdad, los pasos de un hilo ya no dicen nada del tiempo. El anti-tamper de AoM ya compara contra la hora real del host (`c74f5ba`), así que no cambia nada para él.
- `KUSER_SHARED_DATA` en `concurrent`: lo refresca un hilo del host cada 1 ms (Windows lo hace cada 15,6 ms o 1 ms con `timeBeginPeriod`), escribiendo `High1Time` → `LowPart` → `High2Time` con *release*, el protocolo que los lectores ya respetan.
- **Riesgo conocido:** Sims 2 enseñó que un hilo de audio con reloj ligado al intérprete se come la CPU (`docs/sintomas.md`). Con reloj real pasa lo contrario: si el intérprete no alcanza a mezclar FMOD a tiempo, el audio se corta. Eso no lo arreglan los hilos sino la traducción tier-1; mientras tanto se mide.

### 4.7 Crear y terminar un hilo

1. `NtCreateThreadEx`/`CreateThread`: bajo el candado de objetos, reservar pila y TEB, copiar la plantilla `.tls`, llenar el TEB, crear el `KObject::Thread`, escribir `CLIENT_ID`. Con `CREATE_SUSPENDED` (flag `1`) el `pthread` nace dormido en su condvar.
2. El `pthread` arranca en una función del host que pone `t_cur`, y si no viene `THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH` (`2`) llama a los callbacks de TLS con `DLL_THREAD_ATTACH` (`2`) (`RunTlsCallbacks(2)` ya existe) y al `DllMain` de los módulos invitados que haya, bajo el *loader lock*.
3. Entra al inicio con `RCX = parámetro`, `RSP` alineado a 16 con la dirección de retorno en un centinela "fin de hilo". **A verificar:** en Windows el hilo empieza en `ntdll!RtlUserThreadStart(start, param)`; si el anti-tamper mira el RIP inicial o el marco de pila, hay que arrancar ahí (el ntdll sintético puede exportar un stub con ese nombre).
4. Al volver al centinela, o en `NtTerminateThread`/`RtlExitUserThread`: `DLL_THREAD_DETACH` (`3`), código de salida, objeto señalado, esperadores despiertos, mutex abandonados, pila y TEB liberados cuando se cierre el último handle.
5. `NtTerminateThread` sobre **otro** hilo: se pide por bandera atómica y el destino termina en su siguiente punto seguro (§4.8).
6. `NtSetInformationThread(ThreadHideFromDebugger)`, prioridad y afinidad: se aceptan; la prioridad se traduce a QoS del host (nativeps5: hilos de GPU con QoS alta, −6 % de tiempo de cuadro). Nombre del hilo (`SetThreadDescription`) → `pthread_setname_np`, útil en Instruments.

### 4.8 `SuspendThread`, `GetThreadContext`, `SetThreadContext`

No usar `thread_suspend` de Mach: congelaría el hilo del host en mitad de un shim con un candado tomado. En su lugar, **puntos seguros**: el intérprete revisa una bandera atómica por hilo cada vez que sale de una instrucción que salta (o cada N pasos) y en cada entrada a un shim. `NtSuspendThread` sube el contador y espera a que el destino se estacione en su punto seguro y publique su `X64CpuState`; `NtGetContextThread` lee esa copia (registros de depuración `Dr0-Dr7` en cero: no hay depurador, que es lo que el anti-tamper quiere ver); `NtSetContextThread` la reemplaza y el hilo sigue con ella al reanudarse. Un hilo bloqueado en una espera ya está en un punto seguro. Para cuando haya código ARM64 traducido: punto seguro en entradas de función y saltos hacia atrás, más una tabla PC del host → RIP invitado (contrato de VIvid, `docs/vivid-estudio.md` punto 8).

### 4.9 Excepciones por hilo

`DeliverException` arma `CONTEXT` + `EXCEPTION_RECORD` en la pila del hilo que falló y sigue en su `KiUserExceptionDispatcher`. VEH compartido bajo lector-escritor; el anidamiento (`dispatches`, `active`) pasa a `X64Thread`. Dos hilos que pisan la misma función cifrada a la vez: los dos reciben `#UD` y el manejador del anti-tamper se encarga, como en Windows. Hoy no hay caché que invalidar: el intérprete lee los bytes nuevos en el siguiente paso. Intel tampoco garantiza que otro núcleo vea código modificado sin una instrucción serializante (SDM vol. 3, §8.1.3, código que modifica a otro núcleo), así que leer bytes frescos en cada paso es al menos tan fuerte como el hardware.

### 4.10 Caché de traducción (para cuando llegue el tier-1 x64)

Hoy no existe, pero el diseño de hilos debe dejarle sitio:

- **Compartida entre hilos**, no por hilo (FEX, Box64, QEMU y Rosetta comparten: el código es el mismo y traducir dos veces cuesta memoria y CPU). Búsqueda sin candado (tabla con punteros atómicos), inserción bajo mutex. Cada hilo puede tener una caché L1 pequeña de las últimas direcciones.
- **Invalidación por página, nunca total** (Metal Horizon). Disparadores: `NtProtectVirtualMemory` que deja escribible una página con traducciones, `NtFlushInstructionCache` (AoM lo llama justo antes de saltar al código descifrado) y fallo de escritura sobre una página de código protegida. Las entradas de esa página se marcan inválidas con un atómico; su memoria se libera solo cuando todos los hilos pasaron por un punto seguro (reclamación por épocas: cada hilo anuncia "ya no uso nada viejo" y lo viejo se borra cuando todos lo anunciaron).
- Clave por hash de los bytes descifrados (ya en `KANBAN.md`, tier-1).

---

## 5. Plan por pasos

Cada paso termina con `cmake --build build -j && ctest --test-dir build --output-on-failure` en verde y la corrida de AoM con el mismo número de pasos o más.

| # | Paso | Qué desbloquea | Hecho cuando |
|---|---|---|---|
| 1 | **Contexto por hilo sin hilos:** `X64Thread` + `thread_local t_cur`; mover al hilo `cpu_`, `steps_` local, `CallGuest`, estado de syscall y anidamiento de excepciones. `Interp` toma `t_cur->cpu` | Nada visible; prepara todo | `ctest` igual; AoM llega a los mismos 277 831 813 pasos |
| 2 | **TEB, pila y TLS por hilo**, aún sin correrlos: `NewGuestThread` arma el TEB, la pila y la copia `.tls` del hilo nuevo | Datos correctos para el paso 3 | Test: el TEB del hilo nuevo tiene Self, límites, id y `ThreadLocalStoragePointer[0]` distintos del principal |
| 3 | **`pthread` por hilo + testigo de ejecución (`serial`)**, esperas sobre condvar, `Sleep` por hilo, salto de reloj cuando todos duermen, fin de hilo con código de salida, esperar un handle de hilo, `DLL_THREAD_ATTACH/DETACH` | **AoM deja de parar en la primera espera infinita** a uno de sus hilos | Tests: productor/consumidor con evento, `WaitAll`, mutex recursivo y abandonado, semáforo, timeout; dos corridas iguales dan el mismo log paso a paso. AoM pasa el inicializador #15 con los 2 hilos del anti-tamper vivos |
| 4 | **Suspender, contexto y APC:** puntos seguros, `NtSuspend/ResumeThread`, `NtGet/SetContextThread`, `NtQueueApcThread`, alertable, `NtTestAlert`, `NtTerminateThread` de otro hilo | Lo que el anti-tamper o PlayFab usen de esto | Tests de cada syscall; un hilo suspendido no avanza ni un paso |
| 5 | **Candados finos** de §4.2 (heap, memoria virtual, objetos, cargador, trampolines, VEH, log). Aún en `serial` | Que soltar el testigo sea seguro | Revisión: ningún dato compartido sin candado; TSan sobre los tests del paso 3 en un modo de prueba que suelta el testigo |
| 6 | **Memoria con sesgo** (`host = guest + base`, ya en Kanban) | Acceso a memoria sin búsqueda ni carreras | Mismos pasos en AoM; medir pasos/s antes y después |
| 7 | **Atómicos LSE para `LOCK`/`XCHG` + `Load`/`Store` acquire/release + `GuestSyncPoint`** (plantilla por modo) | Corrección con concurrencia | *Litmus tests* (message passing, store buffering, IRIW) en `tests/`: cero resultados prohibidos por TSO en 10⁶ iteraciones; contador con `lock xadd` desde 8 hilos da el total exacto |
| 8 | **Modo `concurrent`:** sin testigo, reloj real, refresco de `KUSER_SHARED_DATA` por hilo del host, `SetThreadsRunConcurrently(true)` | Rendimiento: hilos de AoM en varios núcleos | AoM llega al mismo punto que en `serial`; Time Profiler muestra varios hilos del intérprete en núcleos distintos; métricas de `docs/medicion.md` |
| 9 | **Puente D3D12 multihilo** (candado por dispositivo/cola primero) | Render de AoM en sus hilos | Test: dos hilos graban listas y una cola las ejecuta, con TSan |
| 10 | (Con el tier-1) **caché compartida con invalidación por página y épocas** | Traducción sin intérprete | Test: un hilo reescribe una función mientras otro la llama; el segundo ve el código nuevo después de `NtFlushInstructionCache` |

Lo mínimo que desbloquea a AoM son los pasos **1 a 3**. El 4 depende de lo que pida el juego (puede adelantarse si el anti-tamper suspende hilos). Del 5 en adelante es rendimiento.

---

## 6. Cómo probarlo

- **Tests unitarios sintéticos** (x64 ensamblado a mano, como los de hoy) en `serial`: cada primitiva de §4.5, creación y fin de hilos, TLS por hilo (`__declspec(thread)` distinto en dos hilos), callbacks de TLS con `reason = 2/3`, APC, suspender, contexto.
- **Determinismo:** la misma corrida dos veces en `serial` produce el mismo `ImportLog` y el mismo número de pasos por hilo. Un test lo compara.
- **ThreadSanitizer (TSan, herramienta de clang que detecta carreras en ejecución):** un preset de CMake `-fsanitize=thread` para los tests multihilo en `concurrent`. Detecta carreras del **ejecutor** (C++), no de la memoria invitada (que es memoria cruda y además debe tener carreras legales de x86).
- **Litmus tests de orden de memoria** (paso 7): x86 en el invitado, conteo de resultados prohibidos por TSO. Patrón de nativeps5 y FEX.
- **Estrés:** 64 hilos con `CRITICAL_SECTION`, `SRWLock`, `WaitOnAddress` y `InterlockedIncrement` durante 10⁸ pasos; el total debe cuadrar.
- **AoM real:** cada paso del plan registra en `aomretold-mac/KANBAN.md` hasta dónde llega y con cuántos hilos vivos (`MACKY_TRACE_THREADS=1`, el mismo nombre que en x86).
- **Rendimiento** (paso 8): `docs/medicion.md`, más pasos/s por hilo y CPU total. Sin medición no se dice que rinde.

---

## 7. Riesgos

| Riesgo | Probabilidad | Mitigación |
|---|---|---|
| **Carreras escondidas en el ejecutor** (el código asume un hilo en muchos sitios: `last_` de la memoria, `handlers_gen_`, `next_handle`, el puente D3D12, `static` en shims) | Alta | Pasos 1, 5 y 6 antes de soltar el testigo; TSan; regla de revisión "ningún `static` mutable en shims" |
| **Pérdida de determinismo** en producción: un fallo que solo aparece a veces | Alta (inevitable en `concurrent`) | El modo `serial` reproduce la lógica; si un fallo solo sale en `concurrent`, es de orden de memoria o de candados: litmus + TSan. Registrar el modo en cada reporte |
| **Depuración más difícil:** `MACKY_TRACE_*` mezcla hilos | Media | Prefijo `[tid]` en cada línea; buffers por hilo |
| **Anti-tamper sensible al hilo:** espera que su hilo vigía corra con cierta cadencia, mira `RtlUserThreadStart`, lista hilos con `NtQuerySystemInformation` o los suspende | Media | Desensamblar `0x1437afe08` y `0x1437abd74` antes del paso 3 (encargo pequeño); que `SystemProcessInformation` liste los hilos reales (hoy `procs[2].threads` solo tiene el principal, `x64_shims_crt.cpp:355`) |
| **Costo de TSO por software** en el intérprete y luego en lo traducido | Media | Plantilla por modo; lista de relajación por función; si Apple abre el bit TSO, usarlo |
| **Audio con reloj real e intérprete lento** (FMOD sin alcanzar tiempo real) | Media | Es de rendimiento de CPU, no de hilos: tier-1. Mientras tanto, `serial` sigue con reloj virtual |
| **Muchos hilos de motor girando** (`yield`, *spin-wait*): nativeps5 vio 70 % de la CPU en esperas y `yield` | Media | `NtYieldExecution` → `sched_yield` con *back-off*; `pause` → `yield`/`wfe` del host; medir con Instruments |
| **Atómicos desalineados que cruzan 16 bytes** | Baja | Candado por franjas + aviso en el log |
| **Deadlock entre candados del host** | Baja | Orden fijo de §4.2; nunca un candado tomado mientras corre código invitado |

---

## 8. Confirmado y supuesto

**Confirmado (leído en el código o en los docs del repo, o en fuente pública citada):**

- El x64 hoy registra hilos y no los corre; las esperas avanzan el reloj o paran (`x64_shims_crt.cpp`).
- El `LOCK` se ignora (`x64_hybrid.cpp:1879`); el acceso a memoria del intérprete está centralizado en `Load/Store` (`:302-319`); `Arg`/`SyscallArg` leen el `cpu_` único.
- No hay caché de traducción x64; el intérprete decodifica de la memoria en cada paso.
- AoM crea 2 hilos con `NtCreateThreadEx` en el anti-tamper (`aomretold-mac/KANBAN.md`).
- El x86 usa hilos cooperativos con fibras y una página TEB intercambiada en `kTebBase` (`x86_hybrid.hpp`).
- Las ventanas x64 ya tienen colas por hilo y el interruptor de concurrencia.
- nativeps5: TSO por software con `LDAPR/STLUR` y sus costos medidos (`docs/nativeps5-estudio.md`).
- macOS no expone el modo TSO del chip a procesos que no son Rosetta: no hay API pública; solo una kext de terceros (TSOEnabler) y una pregunta sin respuesta en los foros de Apple.
- FEX usa LRCPC (`LDAPR`/`STLR`) para cargas y escrituras normales y parchea accesos desalineados (hilo LKML de 2025-2026).

**Supuesto o por verificar:**

- ~~`0x2710` es un intervalo de 10 s de un hilo vigía.~~ Descartado, ver §10.1 [C].
- ~~El anti-tamper de AoM no depende de `RtlUserThreadStart` ni de suspender hilos.~~ Confirmado en §10.1 [C].
- El costo de acquire/release en el intérprete es pequeño frente a la decodificación (sin medir).
- Que el Mac de pruebas tenga LRCPC/LSE2 (la línea M las tiene según la documentación de ARM y lo que asume FEX; confirmar con `sysctl hw.optional.arm.FEAT_LRCPC` y `FEAT_LSE2`).
- Los detalles de Wine/CrossOver (msync), Box64 (`STRONGMEM`) y QEMU (MTTCG) vienen de conocimiento público y no se releyeron en esta sesión.
- Qué tantos hilos usa AoM en juego y qué primitivas (se sabrá en el paso 3 con `MACKY_TRACE_THREADS`).

---

## 9. Para el x86 (`X86HybridExecutor`)

No migrar todavía. Cuando una medición de Sims 2 muestre que un núcleo saturado limita el cuadro:

1. El TEB intercambiado en `kTebBase` no sirve con concurrencia: cada hilo necesita su TEB en su propia dirección y `fs` base por hilo (el lifter ya baja `fs:[off]`; hay que ver si asume `kTebBase` fijo).
2. Las fibras desaparecen: cada hilo invitado ya tiene su `pthread` y su pila del host.
3. Reutilizar el núcleo del paso 3 (tabla de hilos, esperas con condvar, APC, testigo `serial`), que ya replica lo que el x86 aprendió en `docs/sintomas.md`.
4. El módulo ARM64 de `macky_recomp` necesita `lock`/`xchg` como LSE y el modelo de `GuestSyncPoint` (nx2apple-estudio §2.4), más acquire/release en accesos no probados como privados.

---

## 10. Implementado: pasos 0 a 3 (2026-12-06, rama `x64-guest-threads`)

### 10.1 Paso 0: los dos hilos del anti-tamper [C]

Desensamblados ejecutándolos (su código está cifrado en disco) con traza de instrucciones:

- **Ninguno pasa por `RtlUserThreadStart`.** La primera instrucción de cada uno ya está cifrada: el hilo arranca con un `#UD` que el gancho `Wow64PrepareForException` (`0x143896b99`) descifra instrucción por instrucción en ranuras de 0x20 bytes de la página RWX `0x147140300+`. Por eso **las excepciones tienen que ser por hilo desde el primer paso** (anidamiento y conteo en `X64ExceptionState::PerThread`).
- En 3 M de pasos: **ni `SuspendThread`, ni `GetThreadContext`, ni `NtQueryInformationThread`, ni registros de depuración.** El paso 4 no es requisito del anti-tamper.
- **Hilo A, `0x1437afe08` (param 0):** bucle que espera el evento `0x124` con 2 s de timeout, trabaja bajo el SRW `0x1453d6790` (con un xorshift en `0x1437ade78`), crea un evento propio (`0x138`) y lo espera 125 ms, sondea los eventos `0x12c` y `0x130` (timeout 0) y los resetea. Más adelante pide `NtQueryPerformanceCounter` (syscall 0x18, aún sin implementar, desde el gadget `0x4000106f0`).
- **Hilo B, `0x1437abd74` (param `0x2710`):** latido. Espera el evento `0x120` con 1,5 s: si lo señalan, sale; con `STATUS_INVALID_HANDLE`, sale; con timeout llama `0x1437b0b08(0x2710)`, que recorre registros de chequeo (intervalo `+0x28` = 60 000 ms, vencimiento `+0x30`, evento `+0x38`) y hace dos `NtSetEvent` por latido (medido; sobre `0x12c`, `0x124` y `0x130`). **`0x2710` (10 000) no es el periodo del bucle** (son 1,5 s): se guarda en `-0x19(%rbp)` y se carga en `r12d` en `0x1437b2794`, sin uso en el camino observado.
- También corren ahora los dos *workers* de `0x1425d19f0` (ids `0x1008`, `0x100c`), que usan `std::mutex` (`msvcp140!_Mtx_lock`).
- **Verificado en una segunda sesión [C]** (rama integrada a prueba con la topología de CPU de `main`, `09b533e`, y el hilo principal dormido N s virtuales en `_create_locale`): a 30 s virtuales el hilo B lleva 20 latidos (`NtWaitForSingleObject` x21, `NtSetEvent` x40: dos por latido) y el A sigue en su bucle; a ~64 s virtuales B lleva 41 latidos y **el hilo A detiene la corrida con la syscall `0x18` (`NtQueryPerformanceCounter`, sin implementar) en el gadget `0x4002106f0`**, tras 10,85 M pasos propios y justo después de su primer `__stdio_common_vswprintf_s` + `RtlAllocateHeap`: es el chequeo de 60 000 ms. Ese es el próximo muro de los hilos, cuando el principal avance ~60 s de reloj virtual (≈ 6·10⁹ pasos al ritmo de 100 pasos/µs, o menos si duerme).

### 10.2 Diseño final

- **Por hilo (`struct X64Thread`):** CPU, pasos, anidamiento de `CallGuest`, estado de syscall/stop pendiente, TEB (`kTebVa - 0x2000 * índice`, `ClientId.UniqueThread` = `gs:[0x48]` = `GetCurrentThreadId`), pila con página guarda (`VirtualAlloc`, reserva del PE), copia de `.tls` en `TEB+0x1000` y `ThreadLocalStoragePointer` apuntando a ella, ranuras `TlsAlloc` en cada TEB, último error en el TEB, conteo de suspensión, código de salida, predicado de espera. `thread_local X64Thread* t_cur` detrás de `Cpu()`, `Arg()`, `SyscallArg()` y `Teb()`; las firmas de los shims no cambian.
- **Un `std::thread` del host por hilo invitado, con testigo serial:** un solo hilo interpreta a la vez (`sched_mu_` guarda `running_`; cada hilo duerme en su propia condvar). Turnos *round robin* en orden de creación; el testigo se suelta en cada espera, `Sleep`/`NtDelayExecution`/`NtYieldExecution`/`SwitchToThread` y cada `kThreadQuantum` = 100 000 pasos.
- **Esperas = predicados** que evalúa quien tiene el testigo (`BlockCurrentThread(ready, infinite, micros)`); consumen el objeto al cumplirse. Los `KObject`, `NewHandle`, `CloseHandle` y las tres lambdas de `X64HandleOps` quedan como estaban.
- **Reloj virtual en `serial`:** pasos globales / 100 = µs; si todos duermen, salta al vencimiento más cercano. Si nadie puede despertar a nadie: `X64StopReason::Deadlock` (el principal lo reporta; antes era la parada "bloquearía para siempre").
- **Fin de hilo** (`return`, `ExitThread`, `_endthreadex`, `RtlExitUserThread`, `NtTerminateThread` propio): `DLL_THREAD_DETACH` a los callbacks TLS, señala el objeto hilo con su código de salida y abandona sus mutex. Al crear: `DLL_THREAD_ATTACH`. `CREATE_SUSPENDED` y `NtResumeThread`/`ResumeThread`.
- **Primitivas que ahora bloquean de verdad:** `CRITICAL_SECTION`, SRW, `InitOnce`, `WaitFor*`/`NtWaitFor*`, condvars Win32 (`SleepConditionVariableSRW/CS`, `Wake*`) y de msvcp140 (`_Mtx_*`, `_Cnd_*`, `_Thrd_sleep_for`, `_Thrd_yield`), con un modelo de condvar por tiquetes (`State::condvars`).
- **`MACKY_THREADS=serial`** por defecto; `concurrent` se reconoce pero corre en `serial` con un aviso.
- **Contadores legibles desde otro hilo (atómicos relajados):** `StepsExecuted()` / `TotalSteps()`, `LastRip()`, `LastThreadId()` y `ProbeLive()` → `ProbeSnapshot{total_steps, last_rip, last_thread_id, live_threads}`.
- **ThreadSanitizer:** `cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS=-fsanitize=thread` y `build-tsan/test_x64_hybrid threads` (solo las pruebas de hilos, incluida una sonda del host que lee `ProbeLive()` mientras corren). Necesita `libSDL3.dylib` junto al ejecutable (`docs/sintomas.md`, fila de TSan y `sdl2-compat`).
- **`SetThreadsRunConcurrently(true)` sigue apagado en `serial`:** el bucle de `SendMessage` entre hilos (`sm->Wait(5)`) y `GetMessage` de user32 esperan en condvars del host *con el testigo tomado*. Se enciende en el paso 8 (`concurrent`) o cuando esas esperas pasen por `BlockCurrentThread`.

### 10.3 AoM

Antes: 369 303 088 pasos, parada en `GetLogicalProcessorInformation`. Ahora: **369 545 890 pasos** en total, misma parada (`kernel32!GetLogicalProcessorInformation` desde `0x1430580b5`, inicializador #28, ajeno a los hilos). El hilo principal da exactamente los mismos 369 303 088 (+21 de los callbacks TLS); los cuatro secundarios corren y quedan bloqueados: los dos *workers* en sus eventos (`0x100`, `0x104`), el hilo A en el evento `0x124` (2 s) y el B en `0x120` (1,5 s). Se entregan 82 `#UD` (26 del principal, el resto de los hilos al descifrarse). La velocidad no cambia (≈ 15 M pasos/s).

**Rebasada sobre `main` `dd4aaae`** (topología de CPU, locales UCRT, `LdrLoadDll`...): **388 674 719 pasos** en total; el principal da **388 431 938** (los 388 431 917 de `main` + 21 de los callbacks TLS) y para primero, como en `main`, en `iphlpapi!GetAdaptersInfo` (2028/7 109 de `_initterm`, inicializador `0x140113d84`), a **3,89 s** de reloj virtual (100 pasos = 1 µs). 92 `#UD` (36 del principal), 72 direcciones distintas. Los cuatro secundarios quedan bloqueados como arriba: los del anti-tamper arrancaron a ~2,74 s virtuales (paso 274 M), así que sus primeros vencimientos (B a ~4,24 s, A a ~4,74 s) todavía no llegan; el hilo A no alcanza `NtQueryPerformanceCounter` antes que el principal (eso pasa hacia los 60 s virtuales).

**`NtQueryPerformanceCounter` (syscall 0x18) implementado** sobre el reloj virtual (10 MHz, como `QueryPerformanceCounter`). Experimento con el principal dormido 300 s virtuales en `GetAdaptersInfo` [C]: el hilo A pasa su chequeo de 60 s (7 `NtQueryPerformanceCounter`, `SystemFunction036`, `malloc`/`memcmp`) y el anti-tamper crea más hilos (`0x14378dc1c`, que termina; `0x1437a5c98`, y otros que esperan el evento `0x138`). La corrida para en **`kernelbase!TerminateThread`** (import sin shim, 441 331 712 pasos): terminar otro hilo es el paso 4 del plan, y ese es el próximo muro de los hilos cuando el principal avance.

## Fuentes

- Código: `include/macky/x64_recomp/x64_hybrid.hpp`, `src/x64_recomp/x64_hybrid.cpp`, `src/x64_recomp/x64_shims_crt.cpp`, `src/x64_recomp/x64_exceptions.cpp`, `include/macky/x64_recomp/x64_shims_user32_windows.hpp`, `include/macky/x86_hybrid.hpp`.
- Docs del repo: `docs/nativeps5-estudio.md` (§1.3, §1.6-1.8), `docs/nx2apple-estudio.md` (§2.2-2.4), `docs/vivid-estudio.md` (§1 y tabla de rendimiento), `docs/metalhorizon-estudio.md` (§2), `docs/sintomas.md` (filas de hilos x86 y NT x64), `PLAN.md` ("Orden de memoria"), `KANBAN.md` (tier-1, memoria con sesgo), `../AGENTS.md` (regla de rendimiento), `../aomretold-mac/AGENTS.md` y `KANBAN.md`.
- Públicas: [Linux `arm64: Support the TSO memory model`](https://lists.infradead.org/pipermail/linux-arm-kernel/2024-May/927080.html) y [respuestas](https://lkml.iu.edu/hypermail/linux/kernel/2405.1/01830.html); [TSOEnabler](https://uithub.com/saagarjha/TSOEnabler); [foro de Apple sobre `thread_set_x86_64_compat`](https://developer.apple.com/forums/thread/861018); [RFC "arm64: Implement unaligned atomic emulation"](https://patchew.org/linux/20251117160841.334224-1-andrealmeid@igalia.com) y [discusión con FEX](https://lkml.iu.edu/hypermail/linux/kernel/2601.2/05692.html); Intel SDM vol. 3, §8.1.3. Wine (`gitlab.winehq.org/wine/wine`), Box64 y QEMU: de memoria, sin releer en esta sesión.
