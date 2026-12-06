# Preparación de shaders y caché de pipelines

Un solo módulo para "Preparando el juego": traducir y compilar todo lo conocido antes de jugar, recordarlo en disco y no repetir lo que ya falló. Hoy lo usan el puente D3D9 (`metal_backend.mm`), el preparador AOT (`shader_aot.mm`) y el camino D3D12 (Metal Shader Converter y pipelines Metal del puente x64).

| Pieza | Archivo | Para qué |
|---|---|---|
| Módulo genérico | `include/macky/shader_prep.hpp`, `src/shader_prep/` (`namespace macky::prep`) | Trabajos en paralelo, regla de pantalla, manifiesto, caché negativa, memoria de caídas, caminos D3D9 y DXIL |
| Preparador AOT | `include/macky/shader_aot.hpp`, `src/render_core/shader_aot.mm` | Archivos de pipelines de una sola escritura (Metal 4 y `MTLBinaryArchive`) |
| Puente D3D9 | `src/render_core/metal_backend.mm` | Lista de pipelines por usuario, paso de preparación en cada arranque, archivos de 8 |
| Identidad del traductor | `cmake/translator_identity.cmake` → `build/generated/macky/translator_identity.hpp` | Hash de las fuentes del traductor, calculado al compilar |

## Cómo lo usa un juego

### D3D9 (lo normal: no hay que llamar nada nuevo)

El puente ya hace todo dentro de `MetalBackend`:

1. `SetShaderCacheDir(dir)` (o `MACKY_SHADER_CACHE_DIR`) fija la carpeta; sin eso usa `~/Library/Application Support/MackyGames/<CFBundleName>/shader_cache`.
2. `SetPrepareProgressCallback(fn)` recibe `(hechos, total)` solo cuando vale la pena mostrar la pantalla (regla abajo). El juego dibuja "Preparando el juego" ahí.
3. `PreparePipelines()` (o el primer `SetShaderCacheDir`) corre el paso de preparación. Corre **en cada arranque**, sin marca de "listo": si macOS borró su caché de Metal, la marca saltaría justo cuando hace falta.
4. `ShaderCacheStats()` devuelve los contadores; al cerrar sale una línea `[macky-core] shader cache: ...` en stderr.

Variables nuevas:

| Variable | Valor | Efecto |
|---|---|---|
| `MACKY_PSO_ASYNC` | `1` | Compila en otro hilo los pipelines que faltan al dibujar. Apagado por defecto |
| `MACKY_PSO_ASYNC_WAIT_MS` | ms, por defecto `20` | Cuánto espera un draw a su pipeline antes de aplazarse |
| `MACKY_PSO_ARCHIVE_MAX_MB` | MB, por defecto `1024` | Tope de `pso_archive/` antes de podar los archivos sin uso más viejos |

Siguen igual `MACKY_PSO_PREPARE=0`, `MACKY_PSO_PREPARE_THREADS`, `MACKY_NO_SHADER_CACHE`.

### Preparación propia (herramientas, juegos sin puente, D3D12)

```cpp
#include "macky/shader_prep.hpp"
using namespace macky;

// D3D9: bytecode o asm → MSL en disco + manifiesto.
std::vector<prep::D3D9Input> in = {{"water.vso", "vs", "vs_3_0", "", bytecode}};
prep::D3D9Options opt;
opt.cache_dir = cache;                                   // <cache>/msl/<id del traductor>/
opt.manifest_path = repo + "/data/shaders_manifest.tsv"; // solo metadatos: se puede commitear
opt.compile = [](const std::string& msl, const std::string& entry) {
    return prep::CompileMslWithMetal(msl, entry);        // opcional: comprobar que Metal lo compila
};
opt.run.on_progress = [](uint32_t done, uint32_t total) { /* pantalla */ };
prep::PrepStats st = prep::PrepareD3D9(in, opt);

// DXIL: contenedores → metallib en paralelo con metal-shaderconverter.
prep::MscCliConverter msc;                       // busca el CLI: $MACKY_MSC_BIN, PATH, /usr/local/bin, /opt/...
prep::DxilOptions dopt{cache, manifest, {}};
prep::PrepareDxil(dxil_inputs, msc, dopt);       // <cache>/metallib/<id del convertidor>/<sha256>.metallib

// DXIL con el convertidor del runtime D3D12 (en el proceso): lo que se prepara es lo que el juego pide.
auto translator = d3d12::CreateMetalShaderConverterTranslator(cache);   // el mismo que usa el juego
d3d12::DxilTranslatorConverter conv(*translator);                       // macky/d3d12/dxil_prep_converter.hpp
// cada entrada lleva stage ("vs", "ps", "cs"...) y root_signature_blob (el RTS0 del juego)
prep::PrepareDxil(dxil_inputs, conv, dopt);      // queda en <cache>/dxil/<llave>.mkdx, la caché del juego
```

**`PrepareDxil` en proceso.** `d3d12::DxilTranslatorConverter` envuelve el `DxilTranslator` del runtime: `Convert` llama a `Translate` (Metal Shader Converter en el proceso, un `IRCompiler` por hilo de trabajo), `Key()` es `DxilTranslator::TranslationKey` (la misma `DxilTranslation::hash` que calcula el juego: DXIL entero, etapa, root signature serializada, versión y ajustes del convertidor, identidad de la librería) e `Identity()` es la del traductor. La salida queda en la caché del traductor (`OwnsOutput()`), así que un traductor nuevo sobre la misma carpeta la encuentra sin convertir (`HasTranslation`): cero fallos por llave distinta. `PrepareDxil` deduplica por llave (mismo DXIL con otra root signature = otra entrada) y guarda sus rechazos y marcadores en `<cache>/metallib/id-<16 hex>/` (identidad digerida: lleva la ruta de la librería). Prueba: `tests/test_prep_dxil.cpp`.

**Ajustes del convertidor en la llave.** Los que cambian el metallib (MetalHorizon `docs/PASSATION-IA.md:724-726`): mezcla de doble fuente, *depth feedback*, máscara de destinos enteros, máscara de muestras. Viven en `OutputConfig` (`dxil_translator_msc.cpp`), que se aplica antes de cada compilación (el convertidor los reinicia después de cada una) y entra completo en la llave (`kCacheFormat` 4). Hoy ninguno se fija: son los valores por defecto del convertidor, los de siempre. `SetUnorm8RTMask` no existe en MSC 4.0.3. La llave usa el contenedor DXIL entero, no la parte `HASH`: un shader reescrito es otra llave aunque nadie actualice su `HASH` (la trampa que MetalHorizon documenta para la caché de D3DMetal).

**Nombres de etapa.** `macky::ShaderStage` (D3D9) y `macky::d3d12::ShaderStage` chocan cuando un archivo abre los dos `using namespace`. Usa `D3D9ShaderStage` y `DxilShaderStage`; los nombres viejos siguen como alias.

Piezas sueltas para quien arme su propio paso:

- `prep::RunJobs(n, job, opts)`: `hw.activecpu` hilos con QoS *user-initiated*, progreso en el hilo que llama, cancelación con `std::atomic<bool>`.
- `prep::ScreenRule`: la pantalla aparece solo pasados 0,5 s y si quedan ≥ 0,3 s al ritmo actual. Nunca "parpadea".
- `prep::Manifest`: TSV ordenado `hash, name, stage, profile, size, status, reason`. Limpia rutas absolutas (`<path>`) y deja solo el nombre de archivo.
- `prep::NegativeCache`: lo que ya falló, con su razón. Se borra sola si cambia la identidad del traductor o de la herramienta. Las caídas, los tiempos agotados y los pipelines que Metal rechazó valen solo para el mismo build de macOS.
- `prep::CompileGuard`: memoria de caídas. Ver la sección D3D12 para un ejemplo completo.
- `prep::IdentifyTool(path)`: identidad de una herramienta externa (ruta real + tamaño + mtime). Una actualización del convertidor invalida su caché sola.
- `prep::PruneVersionDirs`: deja las 3 carpetas de versión más recientes (la actual siempre).

### D3D12 (cableado)

Un solo `CompileGuard` + `NegativeCache` por raíz de caché, en `<cache>/d3d12_guard/` (al lado de `pso_archive_d3d12`), abierto con `d3d12::OpenD3D12CompileGuard(cache, translator->Identity())` (`d3d12_pso_list.hpp`). Lo comparten el convertidor y el núcleo GPU; las claves llevan prefijo:

1. **Arranque** (`Bridge::CreateDevice`, `x64_d3d12_bridge.cpp`): abre el guardián **antes** del paso de preparación; `RecoverCrashes()` vuelve veredicto "crash" los marcadores que dejó un proceso muerto (válido solo para ese build de macOS). Se lo pasa al traductor (`DxilTranslator::SetCompileGuard`) y al compilador (`GpuCompiler::SetCompileGuard`).
2. **Metal Shader Converter** (`MscTranslator::Translate`, clave `msc:<hash>`; el hash ya incluye DXIL, etapa, root signature e `Identity()` del convertidor): si hay veredicto no convierte y falla con la razón guardada (`prep::RememberedReason`: un rechazo conserva su texto; una caída dice `crashed compiler (remembered)`). Si no, convierte dentro de un marcador (el convertidor corre en el proceso: una caída tumba el juego) y guarda cada rechazo con su razón. La cabecera del archivo negativo lleva `kD3D12GuardVersion` y la identidad del convertidor: si cambia la librería, todo se reintenta. La conversión es síncrona y no se puede interrumpir: si pasa de 60 s se anota "timeout" después.
3. **Pipeline Metal** (`GpuCompiler::GetPipeline`, clave `pso:<PipelineIdentity>`; compute: `GetComputePipeline`, clave `cpso:<ComputePipelineIdentity>`): antes del archivo y del compilador consulta el veredicto; si no hay, compila en un hilo aparte dentro de `guard.Run` y espera como máximo 60 s (pasado eso graba "timeout" y sigue; una compilación que sigue viva bloquea la escritura de archivos de pipelines hasta que termine). La llamada asíncrona de `MTL4Compiler` se probó y se cayó dentro de Metal, por eso el hilo. Si Metal **rechaza** el pipeline (devuelve error), el rechazo se guarda con el mensaje de Metal (`gpu pipeline build failed: <Metal>`) para este build de macOS; el siguiente arranque no lo compila y el motivo es `gpu pipeline build failed (remembered)` (`gpu compute pipeline build failed ...` en compute). Los PSO de compute pasan también por el archivo indexado (segmentos + `.keys`) y por el paso de preparación.
4. **PSO** (`CreatePipelineStateFromMetallib`): es la misma compilación del punto 3, no se envuelve dos veces; solo pasa la razón. Un PSO con veredicto se crea **inutilizable** con esa razón y sus draws se descartan y cuentan (`D3D12DropCounter`), igual que un shader rechazado ("vertex shader rejected: crashed compiler (remembered)").

El paso de preparación (`PrepareD3D12Pipelines`) cuenta aparte lo que saltó por un veredicto (`remembered`) y construye también los PSO de compute de `pso_user_d3d12.tsv` (la línea `c` que ya escribía el puente), igual que `CreatePipelineStateFromMetallib`: misma librería, mismo `[numthreads]`, misma llave. Pruebas: `tests/test_d3d12_msc.cpp` (marcador de caída → PSO inutilizable; rechazo recordado sin reconvertir; otra identidad de herramienta lo limpia) y `tests/test_prep_dxil.cpp` (rechazos de Metal en render y compute, compute preparado y servido del archivo), sin archivos del juego.

**D3D9.** `metal_backend.mm` guarda igual los pipelines que Metal rechaza (en el draw, en el modo asíncrono y en la preparación) en `pso_guard/negative.tsv`, con el motivo `metal pipeline: <Metal>` y el build de macOS; la cabecera del archivo lleva la identidad del traductor D3D9, así que un traductor nuevo los reintenta. El siguiente arranque no los prepara ni los compila y el rasterizador de referencia los dibuja.

**Medir.** `macky_prep_bench [--rondas N]` (en `tools/`) arma una lista de 34 PSO (32 de render y 2 de compute) con las fixtures de las pruebas y mide `PrepareD3D12Pipelines` en frío y en caliente, como lo corre el puente.

## Archivos en disco

Todo vive fuera del `.app`, en la carpeta de caché del juego.

```
<cache>/
  pso_user.tsv              lista de pipelines del usuario (crece, nunca se recorta)
  bytecode/, bytecode_msl/  bytecode visto y su MSL (formato 2: sello con la identidad del traductor)
  negative_msl.tsv          traducciones rechazadas, con razón
  pso_archive/NNNNN-n.binarchive (+ .keys)   archivos de ≤ 8 pipelines, una sola escritura
  pso_guard/negative.tsv, pso_guard/inflight/ memoria de caídas del puente
  pso_archive_d3d12/, d3d12_guard/   archivos de pipelines D3D12 y su memoria de caídas y rechazos
  aot_mtl4/, aot_legacy/    segmentos del preparador AOT (+ .keys, validated.keys, negative.tsv, guard/)
  msl/<id traductor>/       MSL de PrepareD3D9
  metallib/<id convertidor>/ metallib de PrepareDxil (en proceso: solo negative.tsv y guard/; la salida va a dxil/)
  dxil/<llave>.mkdx         traducciones de Metal Shader Converter del runtime D3D12
```

**Qué se puede commitear:** solo metadatos. El manifiesto de `prep::Manifest`, el `AotManifest` comunitario (`<juego>-mac/shaders/manifest.tsv`) y la lista semilla de `PsoList` (hashes y estado de pipeline). **Nunca** MSL, bytecode, metallib ni archivos de pipelines: dependen de la GPU y de macOS y contienen bytes del juego. Es la misma regla de la caché compartida (`AGENTS.md`).

## Qué mejoró y de dónde sale

| Mejora | Dónde | Fuente (KB) |
|---|---|---|
| Paso de preparación en cada arranque, sin marca de "listo"; `hw.activecpu` hilos, QoS *user-initiated* | `prep::RunJobs`, `metal_backend.mm` | `macky-core:nx2apple/pipelines-and-prewarm#the-prepare-step` |
| Regla de pantalla 0,5 s / ≥ 0,3 s restantes | `prep::ScreenRule` | `macky-core:nx2apple/pipelines-and-prewarm#the-prepare-step` |
| Identidad del traductor = hash de sus fuentes al compilar, sin subir versión a mano | `cmake/translator_identity.cmake`, `D3D9TranslatorIdentity()` | `macky-core:vivid/shader-translation#translation-cache-keys-and-refusals` |
| La identidad entra en el MSL en disco y en el sello de los archivos de pipelines | `shader_cache` (formato 2), `ArchiveStamp` | ídem |
| Caché negativa: un rechazo se guarda con su razón y no se retraduce | `prep::NegativeCache`, `negative_msl.tsv` | `macky-core:vivid/shader-translation#translation-cache-keys-and-refusals` |
| Identidad de herramienta externa (ruta + tamaño + mtime) en la clave | `prep::IdentifyTool`, `MscCliConverter::Identity` | `macky-core:vivid/gpu-pipelines-and-memory#pipeline-shader-and-library-caches-on-disk` |
| Memoria de caídas por pipeline + build de macOS; tope de 60 s | `prep::CompileGuard`, `pso_guard/`, AOT `guard/` | `macky-core:vivid/gpu-pipelines-and-memory#pipelines-off-the-render-thread-prewarm-and-warm-up` |
| Pipelines fuera del hilo de render, draws aplazados y contados (opcional) | `MACKY_PSO_ASYNC`, contadores `put_off`, `timeouts` | ídem |
| Archivos de una sola escritura con índice `.keys`; sello que no coincide → se descarta | `shader_aot.mm`, `metal_backend.mm` | `macky-core:nx2apple/pipelines-and-prewarm#pipeline-archive-files` |
| Poda: archivos sin uso más de 14 días (30 en AOT) o por encima del tope de tamaño | `PruneArchives`, `AotPruneOptions` | ídem |
| DXIL → metallib en paralelo con `metal-shaderconverter`, con tope de tiempo por proceso | `prep::PrepareDxil`, `MscCliConverter` | `macky-core:metal-shader-converter/measured-dxil-conversion#throughput` |
| Manifiesto TSV común, ordenado y sin rutas | `prep::Manifest` | Regla de base del org (solo metadatos) |

## Decisiones y costos

- **Identidad del traductor en el sello de los archivos.** Un cambio del traductor rehace todos los archivos de pipelines en el siguiente arranque (una preparación en frío). Lo elegí así porque las identidades de pipeline ya llevan el hash del MSL, pero un cambio que altere el significado sin alterar los bytes no puede reusar un archivo viejo. El costo es una sola preparación por actualización.
- **El tope de 60 s solo aplica al modo asíncrono.** Una compilación síncrona de Metal no se puede interrumpir; ahí solo queda la memoria de caídas.
- **`MACKY_PSO_ASYNC` apagado por defecto.** Con la preparación en cada arranque, un fallo de pipeline al jugar es raro; aplazar draws cambia lo que se ve en el primer frame de un pipeline nuevo. Se activa para medir.
- **Mientras haya compilaciones asíncronas en curso no se serializa ningún archivo** (Metal se cae si se serializa mientras compila): `Flush` lo deja para después y `Shutdown` espera hasta 60 s.
- **Metal 4 en AOT:** un compilador y un serializador por grupo de 8, porque el serializador captura todo lo que compila su compilador.
- **El `touch` de uso** solo mueve el mtime de archivos con más de un día, una vez por sesión: un archivo recién escrito no se vuelve a escribir.

## Pendiente

- `PrepareDxil` en proceso existe (`DxilTranslatorConverter`); falta que un juego D3D12 (`aomretold-mac`) lo llame con sus contenedores y el RTS0 de cada uno. La preparación de PSO sigue en `PrepareD3D12Pipelines`.
- Los rechazos de pipelines D3D9 se guardan, pero la prueba solo cubre la lectura de veredictos (no hay un pipeline D3D9 que Metal rechace a propósito).
- Migrar `sims2-mac` y `aomretold-mac` a este módulo (sus repos no se tocaron).
- Barrido de shaders desde la consola (`tools/macky`) y cola LIFO de compilación asíncrona (VIvid compila primero el último pedido).
