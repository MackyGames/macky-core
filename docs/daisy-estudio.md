# Estudio daisy: qué sirve a `macky-core` y a MackyStore

daisy (nullmoth/daisy) convierte programas de Windows (32 y 64 bit), de Linux, de Java y apps viejas de Mac de 32 bit en apps nativas de Mac. Reescribe el código x86 a C **una sola vez, por adelantado**, lo compila con clang para arm64 y lo enlaza con su propia versión Mac de las APIs que el programa espera. Es el referente más cercano a nuestro diseño de CPU (lift a C/C++ + clang) y el único que arma una `.app` completa en el Mac del usuario, que es justo lo que MackyStore quiere hacer al instalar.

## Fuente y límites

| Alias | Qué es |
|---|---|
| `D` | `referentes/daisy/`, commit `ad7f83d` (2026-12-09). Solo lectura: no se compiló ni se ejecutó nada. Se leyeron `README.md`, `docs/ARM64.md`, `docs/CODEGEN.md`, `docs/MAC64.md` y el código por búsquedas dirigidas. |

- **Licencia PolyForm Noncommercial 1.0.0.** Permite estudiar y usar para fines no comerciales. **No se copia código**: la regla de siempre para los referentes, y con más razón aquí si MackyStore llega a cobrar. Las ideas y los mecanismos no tienen esa restricción; se reimplementan desde cero.
- No usa Metal 4: compila shaders para Metal 3 / `air64-apple-macos13` y `IRGPUFamilyMetal3` (`D/tools/build_shaderlib.py:2`, `D/tools/msc12/conv12.c:38`). Nuestra base sigue siendo Metal 4.
- Su regla es **"solo por adelantado"**: no hay intérprete ni traducción mientras el juego corre (`D/docs/CODEGEN.md` §Rules). Nosotros sí tenemos intérprete de respaldo y eso no cambia (SecuROM, código descifrado en ejecución, saltos indirectos sin resolver).

## 1. CPU: x86 → arm64

| Tema | daisy | macky-core | Decisión |
|---|---|---|---|
| Descubrir código | Estático: descenso recursivo, destinos de relocaciones validadas, tablas de saltos, búsqueda de prólogos y tablas de clases de Delphi (`D/pe2mac/rewrite.py:292-493`) | Por cobertura: lo que el juego ejecutó al jugar (`x86_lifter.cpp` `ProgramBuilder::Build`, `Executed(va)`) | **Adoptar como semilla:** estático ∪ cobertura. El primer arranque de un juego nuevo tendría mucho más código nativo sin tener que jugar. El intérprete se queda. |
| Bloques y despacho | Una función C por bloque básico, `musttail` entre bloques, direcciones del invitado originales y tabla hash de bloques (`D/runtime/arm64/glue.c:196`) | Una función C++ por función del invitado, con los registros en variables locales | No rediseñar. Nuestro modelo mantiene los registros en registros del procesador; el de daisy los vuelca en cada borde. Se puede usar su tabla hash solo para los saltos indirectos. |
| Flags | Perezosos: se guarda `(op, resultado, a, b)` y se calcula solo la condición que se lee (`D/runtime/arm64/x86cpu.h:188`); clang une `cmp; jl` en una sola comparación | Calculados siempre (`cf/zf/sf/of` como bool; solo la paridad es perezosa) | **Medir primero.** Puede ganar en código con muchos `cmp`/`jcc`, pero toca la corrección de todo el lifter. |
| Orden de memoria | Política TSO con `ldapr`/`stlr` y pruebas litmus (`D/docs/ARM64.md` §2) | No aplica hoy: los hilos del invitado son fibras en un solo hilo del host | Anotar para cuando haya hilos reales. |
| SIMD y cpuid | SSE hasta 4.2, AVX/AVX2/FMA/BMI; cpuid anuncia solo lo que la imagen usa | SSE/SSE2/MMX; sin AVX | Sin urgencia para los juegos de 32 bit actuales. |
| Pruebas | Certificador: 2.063 formas de instrucción × 16 estados, comparadas contra Rosetta en registros, flags, xmm, 512 B de memoria, pila x87 y dirección de los saltos, con fallas forzadas que debe detectar (`D/tests/arm64/certify.py`) | `tools/x86_difftest*.cpp`: lista manual, una instrucción por caso, solo el intérprete | **Lo más valioso.** Generar formas × estados y correr también el código del lifter, no solo el intérprete. |
| Packers, DRM y anti-cheat | Detección por bytes antes de convertir: nombres de sección, bytes del punto de entrada, entropía; UPX se desempaca y el resto se detiene con nombre (`D/pe2mac/packers.py:91`) | Reactiva: `--image-snapshot`, `--lift-section` | **Nuestra meta es otra:** que el juego corra con su protección, no rechazarlo (candidato: `planetzoo2-mac`). De daisy solo tomamos la identificación por bytes, para saber qué protección trae un `.exe` y elegir cómo tratarla. |
| Generadores de código (JIT) | Tabla: LuaJIT, CEF, V8, Mono… y qué recibe cada uno; se niega memoria ejecutable y el programa usa su propio respaldo (`D/tools/codegen.py:185`) | Sin equivalente | Útil si un juego trae LuaJIT o un navegador incrustado. |
| Recompilar solo lo que cambió | Por módulo completo (`D/tools/build.py:38-51`) | Por bloques de 250 funciones con `.meta` y ABI (`macky_recomp`, `prepare.cpp`) | El nuestro ya es más fino; nada que tomar. |

## 2. Gráficos y shaders

- **D3D9:** traduce SM1–3 a MSL y arma un `.metallib` por adelantado con funciones `vs_/ps_<hash>`. Fixed function con hash del estado (`D/runtime/d3d9_ff.c`). Niebla, alpha test y sRGB van en un buffer de constantes del driver, así que cambiar esos estados no recompila shaders (`D/runtime/d3d9_shader.c:7-11`). **Por verificar:** qué estados nos obligan hoy a otra variante de shader en `d3d9_shader_translator.cpp` / `shader_ir_msl.cpp`.
- **DirectDraw y OpenGL:** DDraw 1/2/4/7 por software sobre IOSurface; una capa OpenGL propia compartida entre 32 y 64 bit (`D/runtime/gl32.m`, `D/w64/glcore.h`). Nosotros no tenemos OpenGL. Anotarlo para cuando un juego lo pida.
- **D3D11:** traductor DXBC → MSL propio (`D/pe2mac/dxbc.py`). Los geometry shaders y la teselación se fusionan en un vertex shader (`D/tools/gsmerge.py`, `stagemerge.py`) o se pasan por MSC con `IRCompilerEnableGeometryAndTessellationEmulation`.
- **D3D12:** DXIL → MSC, con archivos `<tipo>_<hash shader>_<hash root signature>.metallib` (`D/w64/d3d12.h:1-4`). Es el mismo camino que el nuestro.
- **Grabar y reconstruir:** el shader que falta se graba en una carpeta `learn/` y entra en la siguiente conversión. Hay además un helper dentro de la `.app` (`Contents/Helpers/conv12`) que convierte en vivo con un tope de 30 s (`D/w64/d3d12.h:288-302`). Si no sale, el draw se salta con `MISSING SHADER`.
  - **Nuestro `macky::prep` ya va más lejos:** manifiesto, caché negativa, guardia de caídas del compilador, poda, pantalla de preparación, `IRCompiler` en proceso y archivos de Metal 4 ([preparacion-y-cache.md](preparacion-y-cache.md)). daisy no tiene caché negativa ni guardia. Lo único que tomamos es el tope de tiempo por conversión en vivo, que ya tenemos con `CompileGuard`.

## 3. Empaquetado: la `.app` con todo adentro (para MackyStore)

Pasos de `D/app/convert.sh` (930 líneas):

1. **Revisión de entrada.** Abre zip, dmg o instalador y encuentra el `.exe` principal. Detecta Steam, packers, DRM y anti-cheat, y pasa reglas YARA contra malware; si algo coincide, se detiene.
2. **Copia de los datos.** Los archivos del juego quedan en `~/Library/Application Support/DAISY/Games/<título>`, no dentro de la `.app`. La app sabe dónde están porque `Resources/daisy-root` guarda esa ruta.
3. **Recompilación y enlace** con clang, con progreso por fases.
4. **Helpers según la API.** Solo se meten en `Contents/Helpers/` los conversores de shaders que ese juego usa, más `libmetalirconverter` en `Frameworks/`.
5. **Identidad de la app.** El icono y el nombre salen de los recursos del `.exe`; el `Info.plist` lleva `LSAppNapIsDisabled`.
6. **Instalación.**
   - Escribe entitlements con App Sandbox: escritura solo en su carpeta, red solo si el juego la usa y micrófono solo si lo usa.
   - Firma ad hoc.
   - Copia la cuarentena del archivo de origen, para que Gatekeeper juzgue la app igual que el original.
   - Mueve la app a `/Applications`.
7. **Logs.** Quedan en `~/Library/Logs/DAISY/<app>.log`.
8. **Reconvertir conserva las partidas.** Hace `rsync --update` del `data/` viejo al nuevo, así no se pierden partidas ni ajustes.

Qué tomamos para MackyStore:

- **El diseño de dos partes.** La `.app` es el ejecutable más el kit, y los datos del juego viven en Application Support. Encaja con `prepare.hpp`, que ya recompila al arrancar con `macky_recomp` dentro del bundle.
- **Lo que nos falta:** un paso de instalación que escriba el `Info.plist` (nombre e icono del `.exe`), los entitlements, la firma ad hoc y la cuarentena, y que conserve las partidas al reinstalar.
- **El sandbox no se activa por defecto** hasta probarlo con el puente de Steam y la caché compartida.
- **De la revisión de entrada tomamos** la búsqueda de malware y la identificación de la protección. A diferencia de daisy, encontrar una protección no detiene la instalación: dice qué camino usar.

## 4. Apps viejas de Mac de 32 bit (ruta m32)

- Reescribe el Mach-O i386 a arm64. Reimplementa en 64 bit lo que macOS ya no trae: SDL 1.2, Objective-C con el runtime "frágil", Carbon sobre HIToolbox, CoreGraphics y CoreFoundation (`D/m32/`, `D/tools/build_m32.py`).
- **No cubre OpenGL, OpenAL ni QuickTime**: QuickTime y Sound Manager responden con stubs (`D/m32/carbon.m:639-656`). Toma solo la parte i386 de los binarios universales; **PowerPC no está cubierto**.
- **Para los ports de Aspyr (Los Sims 2, AoM para Mac): hoy no sirve sin mucho trabajo**, porque esos juegos dependen de OpenGL, OpenAL y QuickTime. La idea reutilizable es reconstruir el runtime de Objective-C y Carbon. El trabajo grande sería OpenGL → Metal, y eso no lo trae.

## 5. Audio, entrada y Steam

- **Audio:** DirectSound como mezclador por software sobre Core Audio, igual que el nuestro. Además trae XAudio2 y OpenAL, que nosotros no tenemos.
- **Entrada:** DirectInput solo con teclado y ratón; XInput va aparte.
- **Steam:** responde `steamclient.dll` con el Steam real de Mac. Las tablas de interfaces las genera de las del repo público de Proton (`D/tools/gen_steam.py`), no desensamblando cada juego. **Revisar** si podemos generar las de `src/steam_bridge` de la misma fuente (Proton ya está en `referentes/`).

## 6. Qué hacer, en orden

1. **Certificador de instrucciones contra Rosetta** que corra también el código del lifter (L). Es lo que más ahorra tokens a la larga: los errores de CPU se encuentran en `ctest` y no jugando.
2. **Descubrimiento estático como semilla de la cobertura** (M). Más código nativo desde el primer arranque. **Hecho (2026-12-09):** `macky_recomp` sin `--coverage`; ver `tools/README.md` y el tablero.
3. **Paso de instalación de MackyStore:** `Info.plist`, icono, entitlements, firma, cuarentena y conservar las partidas (M).
4. **Identificar la protección de cada `.exe`** (packer, DRM, anti-cheat) para elegir cómo hacerla correr (S). La meta es soportarlas; el primer candidato es `planetzoo2-mac`.
5. **Constantes de driver en D3D9:** verificar qué estados nos crean variantes de shader y moverlas a un buffer (S–M).
6. Medir los flags perezosos (M) y las tablas de Steam generadas desde Proton (S).

Para después: OpenGL, XAudio2, OpenAL y fusión GS/teselación en D3D11. Cada uno se toma cuando un juego lo pida. La ruta m32 queda en el tablero para revisarla de nuevo en daisy: hoy no cubre OpenGL, OpenAL ni QuickTime, pero eventualmente pueden agregarlo.
