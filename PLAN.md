# macky-core — Plan de Arquitectura

Librería estática y framework en C++17 que implementa el runtime nativo para Apple Silicon. Traduce el código x86/x64 de los juegos a ARM64, y las llamadas de Windows y DirectX directamente a POSIX y Metal.

---

## 🎯 Objetivo
Proveer una base común y limpia para que los proyectos de juegos (NFSU2, Prince of Persia, Sims 2, Zoo Tycoon 2, Tarzan, AoM Retold) enlacen contra ella sin reinventar la capa de compatibilidad en cada repositorio.

Dos condiciones de diseño:
1. **Sin Rosetta 2 y sin Wine.** macOS 27 es la última versión con Rosetta 2 completo, y lo que Apple deje después para juegos viejos no está documentado. Todo el código del juego termina en ARM64 por nuestra cuenta.
2. **La traducción no debe costar recursos de más.** En juegos viejos sobra hardware. En juegos nuevos, cada milisegundo por frame que gaste la capa de traducción le quita fidelidad a la experiencia.

---

## 🧱 Componentes del Núcleo

1. **`x86_recomp` (Traducción de CPU x86/x64 → ARM64):** ver [Estrategia de CPU](#-estrategia-de-cpu).
2. **`win32_shims` (Capa de Sistema Operativo):**
   * **Archivos y VFS:** Redirección de rutas de Windows (`C:\...`, barras `\`) a rutas POSIX relativas y APFS insensible a mayúsculas.
   * **Memoria:** Emulación de `VirtualAlloc` / `VirtualProtect` adaptada al tamaño de página de 16 KB de Apple Silicon.
   * **Entrada y Audio:** Shims mínimos de `dinput8` y `dsound` redirigidos a SDL2 / CoreAudio.
   * **COM:** lo mínimo para que los módulos que lo necesitan (por ejemplo `xbox-bridge` con WebView2) se registren sin que el core dependa de ellos.
3. **`render_core` (Metal nativo: headers C++17 puros, implementación Objective-C++/ARC):**
   * Backend unificado en Metal que implementa la interfaz `IDirect3DDevice9`, y luego las de D3D11 / D3D12 que pidan los juegos analizados.
   * Ver [Estrategia de gráficos](#-estrategia-de-gráficos) y [Shaders](#-shaders-todo-se-traduce-al-instalar).
4. **`d3d8to9` (Adaptador DirectX 8):**
   * Integración directa del código probado de `crosire/d3d8to9` (licencia BSD-2-Clause) para juegos que requieran Direct3D 8. Es un adaptador fino de una sola capa, aceptable porque D3D8 solo aparece en juegos viejos.
5. **`ddraw_metal` (DirectDraw / DirectX 6-7):**
   * Implementación de superficies 2D, paletas de 16 bits y blits rectangulares hacia texturas de Metal.

---

## 🧠 Estrategia de CPU

Los juegos de PC son x86 / x64 y Apple Silicon no los ejecuta. El orden de prioridad es fijo:

### 1. Recompilación estática (siempre primero)
Todo el ejecutable se traduce a ARM64 **una vez, al instalar**, y lo que corre es código nativo.
* Se descubre el código desde los puntos de entrada, las exportaciones, las tablas de relocalización, las tablas de excepciones (`.pdata` en x64) y las vtables, y se recompila función por función.
* El resultado se guarda en la máquina del usuario, nunca en el repo, porque sale del ejecutable del juego.
* Es la referencia de rendimiento: sin traducción mientras se juega.

### 2. Híbrida (solo si la estática falla y no hay solución)
Se usa únicamente cuando, después de investigar, queda código que la estática no puede alcanzar: saltos indirectos que no se resuelven, código generado en ejecución o protecciones que se descifran al arrancar.
* Todo lo descubierto sigue siendo estático. Lo que falte se traduce la primera vez que se ejecuta, **se guarda en disco** y se agrega al resultado estático. Así la segunda vez ya no se traduce.
* El traductor de respaldo puede basarse en FEX-Emu o Box64 (licencia MIT; hay que confirmarla antes de importar código).
* Cada juego que use híbrida lo justifica en su `docs/analisis.md`: qué falló en la estática, qué se intentó y por qué no se pudo.

### 3. JIT pura: nunca
Traducir todo mientras se juega gasta CPU y batería en cada sesión, que es justo lo que este proyecto quiere evitar.

### Reglas que aplican a las dos
* **Librerías envueltas.** Solo se traduce el código propio del juego. Cuando el juego llama a Windows, DirectX o al runtime de C, salta directo a la implementación nativa ARM64 de `win32_shims` / `render_core`, sin pasar por código x86.
* **Orden de memoria (TSO).** x86 garantiza un orden de memoria más estricto que ARM. Rosetta usa un modo del chip para eso; **hay que confirmar si macOS deja usarlo fuera de Rosetta.** Si no, el traductor inserta barreras solo donde el análisis muestre acceso compartido entre hilos, nunca en cada instrucción. En juegos de un solo hilo no hace falta.
* **x87 y SIMD.** El punto flotante x87 (juegos viejos) y SSE/AVX (juegos nuevos) se traducen a NEON con la precisión del original. Si un resultado cambia la física o la IA del juego, es un bug de fidelidad.

---

## 🎨 Estrategia de gráficos

Lo aprendido de [nxnative](https://github.com/seedds/nxnative), aplicado a DirectX:

1. **Directo a Metal, una sola capa.** D3D9 → Metal, nunca D3D9 → Vulkan → MoltenVK → Metal. Cada salto cuesta CPU en cada frame.
2. **Grabar y reproducir.** Las llamadas del juego se graban en un formato propio y se convierten a Metal al enviar el frame, no llamada por llamada.
3. **Estado en caché por hash.** Pipelines, estados de profundidad y samplers se buscan por hash. Metal solo se toca cuando algo cambió.
4. **Cero copias.** Apple Silicon tiene memoria unificada: los buffers del juego son los mismos `MTLBuffer` que lee la GPU, sin copiar.
5. **D3D12 antes que D3D11 cuando el juego trae los dos.** D3D12 y Metal son explícitos (heaps, *argument buffers*, bindless) y se corresponden casi uno a uno. D3D11 obliga a rastrear estado implícito y gasta más CPU.
6. **Ritmo de frames del original.** Se respeta el límite de frames del juego, sin esperas activas, y se presenta al ritmo de la pantalla (ProMotion incluido).

---

## 🧩 Shaders: todo se traduce al instalar

Como en Steam Deck: al instalar (o después de una actualización del juego, del port o de macOS) aparece una pantalla de **"Preparando shaders"** con progreso, y después no hay tirones en partida.

### Al instalar
1. Se extraen **todos** los shaders de la copia del usuario.
2. Se traducen al formato intermedio de Metal (`.metallib`): DXIL con Metal Shader Converter de Apple, y DXBC / bytecode de D3D9 con un traductor propio (por ejemplo vía SPIR-V, como nxnative).
3. Se precompilan los pipelines que dice el manifiesto y se guardan en un `MTLBinaryArchive` local.

### Al jugar
* Un pipeline que no estaba en el manifiesto se compila en segundo plano y se anota en el manifiesto del usuario. La meta es que esto no pase.

### Manifiesto comunitario
* Cada repo de juego guarda `shaders/manifest.tsv`: **solo hashes de shaders y estados de pipeline**, sin código ni datos del juego.
* El jugador puede enviar su manifiesto local (con un botón o en un PR). Se fusiona con el del repo y el siguiente jugador ya no tiene ese tirón.
* **Nunca se suben shaders traducidos ni archivos de pipeline compilados.** Salen del código del juego (problema legal) y además dependen de la GPU y de la versión de macOS (no le sirven a otro Mac).

---

## 📏 Cómo se mide

Sin medición, todo lo de arriba es hipótesis.

### La vara: ganarle a Sikarugir y a CrossOver
Un port de MackyGames tiene que **correr mejor y gastar menos** que el mismo juego en Sikarugir y en CrossOver, en el mismo Mac y con la misma configuración gráfica. Si no les gana, el port no está terminado.

Por qué se puede ganar:
* **CPU.** Las dos herramientas corren Wine. Wine es x86, así que bajo Rosetta 2 se traducen el juego **y** todas sus DLLs de Windows. Con librerías envueltas, en MackyGames solo se traduce el código del juego, y todo lo de Windows y DirectX corre nativo en ARM64.
* **Gráficos.** Ellas pasan por DXVK + MoltenVK (D3D → Vulkan → Metal, dos saltos) o por D3DMetal de Apple, que es genérico para todos los juegos. Aquí hay una sola capa y se puede ajustar a lo que haga cada juego.
* **Shaders.** Ellas compilan en partida (tirones). Aquí todo se traduce al instalar.
* **Futuro.** Las dos dependen de Rosetta 2. Cuando se acabe, sus juegos x86 se quedan sin CPU, y los de MackyGames siguen funcionando.

Ojo: D3DMetal es de Apple y la GPU puede rendir muy parecido. Donde más se gana es en CPU, memoria y tirones, así que se mide todo, no solo los frames por segundo.

### Presupuesto por juego
Cada juego define en su `AGENTS.md` un presupuesto, medido en el mismo Mac contra Sikarugir y CrossOver (y, como referencia, contra Windows con hardware parecido):
* Frames por segundo, promedio y 1 % más bajo.
* Tiempo de CPU por frame que gasta la capa de traducción.
* Memoria residente.
* Tirones en partida después de "Preparando shaders": la meta es cero.
* Consumo de energía y temperatura en una sesión fija (lo que el jugador nota en batería y ventiladores).
* Tiempo de arranque hasta el menú.

Cada medición registra el Mac, la versión de macOS, la versión de Sikarugir / CrossOver y su backend gráfico (DXVK o D3DMetal), para que se pueda repetir.

Herramientas: Instruments (Metal System Trace, Time Profiler) y la captura de frames de Xcode.

---

## 🚀 Plan de Implementación (MVP)

* **Paso 1 (Dispositivo Metal):** Crear un ejecutable de prueba en C++ en Objective-C++ (headers C++17 puros, implementación ARC) con `clang++` que inicialice un dispositivo Metal, abra una ventana nativa con SDL2/Cocoa y pinte un triángulo con shaders MSL básicos.
* **Paso 2 (Shims de Win32 y Archivos):** Implementar `CreateFileA`, `ReadFile`, `CloseHandle` con normalización de rutas POSIX y pruebas unitarias.
* **Paso 3 (Recompilación estática mínima):** recompilar a ARM64 un `.exe` x86 de prueba propio (sin juego), que llame a los shims del Paso 2 como librerías envueltas.
* **Paso 4 (Librería Estática):** Empaquetar todo como `libmacky_core.a` con cabeceras limpias en `include/` listas para ser consumidas por los repositorios de juegos.
* **Paso 5 (Pipeline de shaders):** traducción al instalar, pantalla de "Preparando shaders" y manifiesto, probados primero con el juego piloto (`nfsu2-mac`).

---

## 🎮 Componentes pedidos por juegos analizados
Se llena con el paso 4 de *Juego nuevo* (`AGENTS.md`). Una fila por componente, con el juego que lo pide y su análisis.

| Componente | Juego | Análisis |
|---|---|---|
| `x86_recomp` (x86 32-bit + x87) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `render_core` (`d3d9.dll` / `IDirect3DDevice9` + `ID3DXFragmentLinker` / bytecode D3D9) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `win32_shims` (`kernel32`, `user32`, `advapi32`, `shell32`, `gdi32`, `imm32`, `ole32`, `version`, `bcrypt`, `crypt32`, `ws2_32`, `iphlpapi`) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `win32_shims` Audio y Video (`dsound`, `winmm`, `avifil32`, `msvfw32`, `vp6vfw`) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `x86_recomp` x64 (PE32+ AMD64, VEX/AVX, `.pdata`/unwind, Fibras Windows, híbrido por `.text` cifrado, syscalls NT directas + `KiUserExceptionDispatcher`/`Wow64PrepareForException`) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `render_core` (`d3d12.dll` + `dxgi.dll` sobre Metal 4 + pipeline DXIL SM 6.2/6.5 → Metal Shader Converter) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `steam_bridge` dentro de `macky-core` (`steam_api64.dll` 12 funciones + Steam Input, y `steam_api.dll` para juegos x86) | `aomretold-mac`, `sims2-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `win32_shims` x64 (`api-ms-win-core-*`, UCRT/MSVC/ConcRT, `advapi32` `CredEnumerateW` con filtro `prefijo*` / `CredWriteW` / `CredDeleteW` / `CredFree`, `winhttp`, `wininet`, `mfplat`) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
