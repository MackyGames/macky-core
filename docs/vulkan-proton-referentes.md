# La pila gráfica de Proton y sus pares en Mac: qué nos sirve

Estudio de DXVK (D3D8/9/10/11 → Vulkan), vkd3d-proton (D3D12 → Vulkan), MoltenVK (Vulkan → Metal) y DXMT (D3D10/11/12 → Metal), leídos en clones de solo lectura en `macky-core/referentes/` (sin compilar nada). Complementa, sin repetir, [directx-arquitectura.md](directx-arquitectura.md), [dxmt-metal4-estudio.md](dxmt-metal4-estudio.md), [d3d9-brechas.md](d3d9-brechas.md) y [nx2apple-estudio.md](nx2apple-estudio.md).

**Commits leídos (2026-11-30):** DXVK `a541938`, vkd3d-proton `020fc94`, MoltenVK `5189f8d`, DXMT `f0f9000`, Proton `e78e123` (rama `proton_11.0`).

**Los hechos con fuente (archivo y línea en GitHub) están en la KB**, no aquí: `kb search "<tema>"` desde `macky-core`:

| Archivo de KB | Qué tiene |
|---|---|
| [knowledge/directx/dxvk-d3d9.md](../knowledge/directx/dxvk-d3d9.md) | Flujo ordenado de comandos, `StretchRect`, render target muestreado como textura, FFP, pipelines y cachés, sesgo de profundidad, perfiles por juego |
| [knowledge/directx/vkd3d-proton-d3d12.md](../knowledge/directx/vkd3d-proton-d3d12.md) | Root signatures (RTS0), cuándo se traduce DXIL, layout de parámetros raíz, heaps, caché de PSO, fences |
| [knowledge/metal/metal-translation-layers.md](../knowledge/metal/metal-translation-layers.md) | MoltenVK y DXMT sobre Metal: argument buffers, residencia, barreras, fusión de pasadas, cachés, límites de Metal |

Este documento dice qué hace `macky-core` hoy, la brecha y qué recomiendo. Ninguna recomendación justifica por sí sola un comportamiento del juego: la autoridad sigue siendo el ejecutable original ([regla principal](../../AGENTS.md#regla-principal-fidelidad-al-original)).

---

## 0. Resumen para decidir

1. **El hueco de los plumbobs tiene un candidato concreto (sin confirmar): draws descartados por "bucle de realimentación".** `MetalBackend::Draw` rechaza todo draw cuyo render target también esté ligado como textura en cualquier stage FFP activo, lo lea o no (`metal_backend.mm:2915-2922`). El draw cae a respaldo y fuera de captura se descarta: geometría faltante. DXVK solo cuenta los samplers que el shader o el FFP de verdad leen, y si el draw no escribe el RT, lo dibuja sin ese RT. Ver [§1.3](#13-render-target-ligado-como-textura).
2. **El hover blanco no lo explica ningún referente de forma directa.** Lo que sí sale del estudio: hay tres diferencias reales entre nuestra ruta Metal 4 y la Metal 3 que vale la pena descartar con una captura ([§1.4](#14-hover-blanco-solo-en-metal-4-qué-revisar)).
3. **Copias de superficie en el mismo flujo que los draws (Lote B).** DXVK nunca copia superficies por CPU: `StretchRect`, `GetRenderTargetData` y `ColorFill` se graban en el mismo flujo ordenado que los draws. Nosotros pasamos por el espejo de CPU con una espera de GPU (DEV-01). Confirma el Lote B tal como está y le agrega el orden y los errores exactos ([§1.2](#12-stretchrect-y-copias)).
4. **AoM Retold: la root signature no hace falta "encontrarla" antes de jugar.** vkd3d-proton traduce DXIL al crear el PSO con la root signature que el juego le pasa en ese momento; la RTS0 embebida casi nunca existe ni se necesita. Para nosotros: capturar la RTS0 que el juego serializa en `D3D12SerializeRootSignature`, traducir con Metal Shader Converter usando esa root signature al crear el PSO, y llevar el par (hash DXIL, hash RTS0) al manifiesto de "Preparando el juego" ([§2](#2-vkd3d-proton-y-age-of-mythology-retold)).
5. **Metal 4 en `metal_backend.mm` vs `gpu_metal4.mm`:** el núcleo `gpu/` ya tiene barreras dentro del encoder (`BlitBarrier`); el backend D3D9 abre un encoder por copia y depende solo de barreras de cola. DXMT confirma que el camino rápido es seguimiento por recurso + fusión de pasadas al vaciar la cola, no barreras conservadoras ([§3](#3-moltenvk-y-dxmt-lo-que-sirve-para-gpu_metal4mm)).

---

## 1. DXVK d3d9 (The Sims 2 primero)

### 1.1 Orden: un solo flujo de comandos

| | |
|---|---|
| **DXVK** | Toda llamada que toca la GPU (draw, clear, copia, bind) se graba como lambda con `EmitCs` y la reproduce un solo hilo en orden. Una copia nunca se adelanta ni se atrasa respecto a un draw. |
| **Hoy** | Los draws van a la GPU en orden por `MetalBackend`, pero las copias de superficie salen del orden: `SubHost` → `SyncToCpu` → `ReadRenderTarget` hace `Commit(true)` y espera (`metal_backend.mm:3557-3610`), copia en CPU y sube con `replaceRegion` (`metal_backend.mm:2465-2492`). |
| **Brecha** | Dos mecanismos de orden distintos (cola GPU para draws, CPU para copias). Cualquier error en el renombrado (`Busy`/`last_use`) aparece como contenido viejo o mezclado. |
| **Recomendación** | Copias en GPU dentro del command buffer abierto (Lote B, §1.2). El hilo de codificación aparte (A5 de dxmt-metal4-estudio) sigue condicionado a medir. |

### 1.2 `StretchRect` y copias

DXVK: copia GPU si tamaños iguales, formatos similares, mismas muestras y rect alineado a bloque; *resolve* si la fuente es MSAA; si no, blit filtrado en GPU. El filtro pedido solo se usa al escalar (a mismo tamaño siempre *nearest*). Valida `D3DPOOL_DEFAULT` y filtro con `D3DERR_INVALIDCALL`. Marca mips sucios si el destino es `AUTOGENMIPMAP`. `GetRenderTargetData` es `copyImageToBuffer` en el mismo flujo.

**Hoy:** DEV-01/02/03 de [d3d9-brechas.md](d3d9-brechas.md): CPU, solo *nearest*, solo 32 bits, `S_OK` silencioso con formato distinto.

**Recomendación (Lote B, ya en el Kanban):**
1. `StretchRect`/`ColorFill`/`UpdateSurface` como copia o blit en el command buffer abierto: `copyFromTexture` en un encoder de copia cuando aplica la ruta rápida de DXVK; si no, una pasada de dibujo con muestreo lineal/nearest. Cerrar la pasada abierta antes (como hace DXMT con `SwitchToBlitEncoder`).
2. Después de la copia, si el destino es autogen, `GenerateMipmaps` (DXVK lo marca sucio).
3. `GetRenderTargetData` en GPU hacia el buffer de lectura y espera solo cuando el juego bloquea la superficie de destino, no en la copia.
4. Errores `INVALIDCALL` donde DXVK los da (pool, filtro, destino comprimido en blit).
Archivos: `x86_d3d9_bridge.cpp` (`StretchRect`, `CopyRect`, `SubHost`), `metal_backend.mm` (nuevo `CopyTarget`/`BlitTarget`), prueba en `tests/test_d3d9_gpu_vs_ref.cpp`.

### 1.3 Render target ligado como textura

| | |
|---|---|
| **DXVK** | Marca un peligro solo si la textura ligada es el **mip 0** del RT actual **y** el shader (o el FFP) de verdad lee ese sampler. Si el draw no escribe el RT (máscara de color 0 o el PS no tiene esa salida), no liga el RT: la pasada cambia y el draw sale bien. Solo si lee y escribe usa el *layout* de realimentación con barrera antes de cada draw. Igual para el depth-stencil como textura. Renderizar del mip 0 a otro mip de la misma textura no cuenta (cadenas de blur). |
| **Hoy** | `metal_backend.mm:2915-2922`: con FFP, **cualquier** stage `< stage_count` cuya textura sea uno de los RT hace `return false`; con PS, los samplers de `sampler_mask`. El draw cae a respaldo y se descarta (`x86_d3d9_bridge.cpp:2813-2819` lo clasifica como `Other`). |
| **Brecha** | Un juego que deja ligada como textura el RT al que dibuja, en un stage que el FFP no lee (por ejemplo `COLOROP` que no usa `D3DTA_TEXTURE`, o un stage después del primero `DISABLE`), pierde el draw entero. Es exactamente el síntoma de un hueco. |
| **Recomendación** | (1) Primero medir: correr Sims 2 con `MACKY_TRACE_DRAWS=1` y contar cuántos draws del plumbob devuelven `false` por esta línea (agregar la razón "feedback loop" a `ClassifyFallback` para que salga en el resumen). (2) Si son esos: contar solo los stages FFP cuyos argumentos leen `D3DTA_TEXTURE` (el puente ya conoce `D3DTSS_COLORARG*`/`ALPHAARG*`). (3) Si el draw no escribe el RT: cerrar la pasada (store) y dibujar en una pasada sin ese adjunto o con máscara 0 (en TBDR leer un adjunto de la pasada abierta da el contenido de antes de la pasada). (4) Si lee y escribe: separar la pasada antes del draw; dentro de una pasada Metal no tiene barrera fragmento→fragmento salvo un *tile dispatch* (lo que hace DXMT). Archivos: `metal_backend.mm` (`Draw`), `x86_d3d9_bridge.cpp` (`ClassifyFallback`, armado de `stages`). |

### 1.4 Hover blanco solo en Metal 4: qué revisar

Ningún referente lo explica directamente. La fila de [sintomas.md](sintomas.md) ya descarta mucho. Lo que el estudio agrega, como lista de verificación en este orden:

1. **Si el hover también cae por la regla de §1.3** y lo dibuja el respaldo por software solo en cuadros de captura, la imagen sería distinta entre rutas. Con el contador de la recomendación §1.3 se sabe en una corrida.
2. **Copias dentro de un mismo encoder.** En Metal 4 una barrera de cola (`barrierAfterQueueStages`) solo ordena contra encoders anteriores; dos copias en el mismo encoder no se ordenan entre sí (cabecera `MTL4CommandEncoder.h` del SDK). `metal_backend.mm` abre un encoder por operación (`M4CopyEncoder`, línea 826), así que hoy no pasa; pero `ReadRenderTarget` y `GenerateMipmaps` deben seguir así, o usar `barrierAfterEncoderStages` como ya hace `gpu_metal4.mm:767` (`BlitBarrier`).
3. **Lectura en CPU del almacenamiento viejo al renombrar.** `CopyOtherSubresources` (`metal_backend.mm:2258-2276`) lee con `getBytes` los demás niveles de la textura vieja. Si un nivel de esa textura lo escribió la GPU en el command buffer **abierto** (un `GenerateMipmaps` o una copia todavía no enviada), la CPU lee el contenido anterior. Pasa igual en Metal 3, pero el momento de envío difiere entre rutas. Verificar con `MACKY_TRACE_UNLOCK` si la textura del hover se renombra con mips autogenerados pendientes.

### 1.5 Función fija, pipelines y cachés

| Tema | DXVK | Hoy | Recomendación |
|---|---|---|---|
| FFP | Un *ubershader* de vértice y uno de fragmento precompilados; el estado FFP va en 20 palabras de 32 bits (en búfer para la pipeline base, como constantes de especialización en la optimizada) | Function constants por combinación (`ff_vertex_fns`, `metal_backend.mm:459`): cada combinación es una pipeline nueva | **No cambiar ahora.** Nosotros precompilamos todo al instalar; el ubershader de DXVK resuelve tirones en partida que nuestro AOT ya evita. Sí sirve como **respaldo** igual que el *pulling pipeline* de NX2Apple: si una combinación FFP no está en el manifiesto, dibujar con un ubershader FFP mientras la especializada se compila aparte. Solo si la medición muestra fallos del manifiesto. |
| Pipeline base vs optimizada | Base enlazada de librerías ya compiladas; la optimizada se compila en hilos de fondo con prioridad | Compilación síncrona en `Draw` con `MTLDevice` (`metal_backend.mm:3130-3137`); la ruta D3D9 no usa aún pipelines no especializadas de Metal 4 | Paso 7 de dxmt-metal4-estudio (bases no especializadas con `MTL4Compiler`) ya cubre esto; DXVK confirma el patrón base + especializada. |
| Caché en disco | Ya no hay *state cache*; solo caché del IR de shaders (`.dxvk.bin` + `.dxvk.lut`) por ejecutable | `MTL4Archive` por segmentos + manifiesto | Nada que copiar. Nuestro diseño (NX2Apple) va más lejos. |

### 1.6 Formatos, caps y fidelidad numérica

- **Sesgo de profundidad (ST-07 de d3d9-brechas, se confirma):** DXVK escala por formato (2^16 D16, 2^24 D24, 2^23 D32F). Nosotros siempre 2^24 y todo es `Depth32Float_Stencil8`. Como en Metal el buffer real es D32F, el factor que da el mismo resultado que el hardware D24 original depende de qué formato **pidió** el juego. Recomendación: guardar el formato pedido en el puente y escalar según él (`x86_d3d9_bridge.cpp:2534`). P3 hasta ver *z-fighting*.
- **0 × ∞ = 0:** DXVK lo emula (`d3d9.floatEmulation`). Nosotros ya lo hacemos en el emisor (`shader_ir_msl.cpp:23-39`). Nada que hacer.
- **D24 → D32F_S8 y 3 colores de borde:** mismo límite en MoltenVK y DXMT que en nosotros. Nada que hacer.

### 1.7 Perfiles por juego

DXVK aplica a The Sims 2 (y Body Shop, Stories, herramientas): GPU reportada GeForce 7800 GTX (`10de:0091`), sin RT `A8`, sin `X4R4G4B4`, 2048 MB de memoria, `memoryTrackTest` y buffers de solo escritura en memoria con caché. Prince of Persia (2008, no la trilogía) a 240 FPS máximo. **No hay entradas** para NFSU2, Zoo Tycoon 2 ni la trilogía de Sands of Time.

| Opción de DXVK | Hoy | Qué hacer |
|---|---|---|
| `disableA8RT` ("bug de Sims 2 que también pasa en nativo") | `A8` no está en `kD3d9RenderTargetFormats` (`x86_shims_dx.cpp:985`): ya coincide | Nada. Anotar en `sims2-mac/AGENTS.md` que no se debe agregar `A8` como RT. |
| `customDeviceId` 7800 GTX | 8800 GT (`d3d9_device.cpp:329-345`, CAP-03) | **No copiar a ciegas.** Decidir con `Video Cards.sgr` del juego y el ejecutable; DXVK eligió una tarjeta que el juego reconoce, nosotros también tenemos que justificar la nuestra. |
| `maxAvailableMemory 2048` + `memoryTrackTest` | Hay presupuesto de VRAM (ver d3d9-brechas, "ya resuelto") | Revisar que `GetAvailableTextureMem` no pase de lo que el juego espera y que la creación falle al pasar el presupuesto. Pregunta para Esteban si el valor no sale del ejecutable. |
| `cachedWriteOnlyBuffers` | Memoria unificada: todo es *shared* | Nada. |

---

## 2. vkd3d-proton y Age of Mythology Retold

**El problema (de `aomretold-mac/AGENTS.md`):** 2 542 de 2 964 DXIL fallan en Metal Shader Converter porque usan arreglos sin límite y ningún `.hlslc` trae RTS0; el motor arma la root signature con `D3D12SerializeRootSignature`.

**Cómo lo resuelve vkd3d-proton:**
1. `D3D12SerializeRootSignature` produce un contenedor DXBC con un chunk RTS0; `CreateRootSignature` lo parsea, lo normaliza a 1.2, guarda el layout y un hash de los bytes RTS0.
2. Al crear el PSO, **usa la root signature del desc del PSO** e ignora cualquier RTS0 embebida; solo si el desc no trae ninguna busca una embebida. DXIL sin RTS0 es el caso normal.
3. La traducción DXIL → SPIR-V ocurre **en `CreatePipelineState`**, con la root signature como "interface info".
4. Layout: direcciones de 64 bits de los descriptores raíz, luego las constantes raíz, luego un offset de 32 bits por tabla; cada recurso de tabla se lee del heap global en offset de tabla + offset del rango. `SetGraphicsRootDescriptorTable` solo guarda el offset.
5. La clave de caché del PSO incluye el hash RTS0.

**Qué hacemos hoy:** el frontend D3D12 (`src/render_core/frontends/d3d12/d3d12_device.cpp`) es la rebanada vertical sin root signatures; `aomretold-mac/tools/prepare_shaders.py` convierte offline sin root signature.

**Recomendación (en orden):**
1. **En el puente D3D12 x64:** implementar `D3D12SerializeRootSignature`/`SerializeVersionedRootSignature` (salida RTS0 válida) y `CreateRootSignature` que parsee el blob. Guardar en el objeto el desc normalizado y el hash de los bytes.
2. **Traducir al crear el PSO, no antes.** Con el desc en mano, armar un `IRVersionedRootSignatureDescriptor`, crearlo con `IRRootSignatureCreateFromDescriptor` y fijarlo con `IRCompilerSetGlobalRootSignature` antes de convertir cada DXIL (KB `metal-shader-converter/manual-4.0`, sección libmetalirconverter). El manual de MSC solo documenta la versión 1.1; como hace vkd3d-proton, normalizar primero (1.0 → 1.1 es agregar flags por defecto a rangos y descriptores). Así no hace falta JSON ni ingeniería inversa de `createRootSignature`, y se verifica en la primera corrida si MSC acepta los rangos sin límite del motor.
3. **Manifiesto para "Preparando el juego":** al crear cada PSO, anotar (hash DXIL, hash RTS0, estado) en la lista por usuario (patrón NX2Apple). Las RTS0 son layouts numéricos que el juego genera en ejecución: guardar los blobs en `~/Library/Application Support/MackyGames/<Juego>/`, no en el repo, hasta que Esteban decida si cuentan como metadata sin copyright. Con eso el AOT puede reconvertir los 2 542 al instalar en corridas posteriores.
4. **Layout del argument buffer de nivel superior:** seguir el de MSC (que ya define dónde van constantes, descriptores raíz y tablas); el heap plano de `IRDescriptorTableEntry` ya está previsto en [directx-arquitectura.md](directx-arquitectura.md).
5. **Fences:** el patrón de vkd3d-proton (hilo de envío por cola que bloquea un *wait* sobre un valor aún no señalado hasta que alguien lo señale) es el que hay que copiar en mecanismo cuando el frontend D3D12 tenga más de una cola; hoy `Fence` timeline de una cola basta.

---

## 3. MoltenVK y DXMT: lo que sirve para `gpu_metal4.mm`

| Tema | Qué hacen | Hoy en `macky-core` | Recomendación |
|---|---|---|---|
| Argument buffers | MoltenVK escribe directo `gpuResourceID`/`gpuAddress` (Metal 3, sin encoders). DXMT re-codifica solo los slots sucios que el shader usa (máscara de reflexión) | `MTL4ArgumentTable` por etapa, se reescribe lo sucio (`metal_backend.mm:1066-1070`) | Ya estamos ahí. Tomar de DXMT la máscara de slots usados por el shader para no reescribir lo que no lee. |
| LOD bias | DXMT lo pasa en el argument buffer (no hay sampler por valor) | `lodBias` en `MTLSamplerDescriptor` (macOS 26) | Mantener lo nuestro; solo si la caché de samplers crece demasiado, mover el bias al búfer. |
| Residencia | MoltenVK: un `MTLResidencySet` de dispositivo con add/remove + commit. DXMT D3D12 igual; D3D11 todavía `useResource` | Un set en la cola, commit por envío si cambió | Igual a MoltenVK. Nada que cambiar. |
| Peligros | MoltenVK: recursos *tracked* + fences por etapa en barreras. DXMT: todo *untracked*, seguimiento por recurso con fences; dentro de la pasada, *tile dispatch* para fragmento→fragmento | `metal_backend.mm`: barrera de cola conservadora en cada encoder (líneas 404-405, 820-843). `gpu_metal4.mm`: además `BlitBarrier` dentro del encoder y `Barrier()` explícita | Paso 9 de dxmt-metal4-estudio: afinar con seguimiento por recurso como DXMT (lecturas/escrituras pre-raster y fragmento por recurso) solo si Metal System Trace muestra que las barreras conservadoras cuestan. |
| Fusión de pasadas | DXMT al vaciar: clear + render → `LoadActionClear`; render + clear → store DontCare; resolve → store action; pasadas compatibles consecutivas se unen salvo dependencia vértice←fragmento | `Clear` diferido a `loadAction` (hecho). No hay fusión de pasadas separadas por una copia | Cuando entre el Lote B (copias en GPU), aplicar la regla de DXMT: cerrar la pasada al copiar y no volver a abrirla con `Load` si lo siguiente es un clear completo. |
| Caché de pipelines | MoltenVK no usa `MTLBinaryArchive`; DXMT guarda en SQLite y compila variantes en un pool de hilos, el draw espera | `MTL4Archive` por segmentos + AOT | Lo nuestro es mejor para "Preparando el juego". DXMT confirma que sin AOT el draw bloquea igual. |
| Límites | Tres colores de borde, D24 → D32F_S8, 31 buffers por etapa (vértices de arriba hacia abajo en MoltenVK), *triangle fans* por índice, *primitive restart* no apagable | Mismas soluciones; fans expandidos en CPU (SH-06) | Fans: índice generado una vez por tamaño (patrón MoltenVK) en vez de expandir en CPU cada draw. P3. |
| Metal 4 | DXMT no usa ninguna API `MTL4*` (tope Metal 3.2). MoltenVK tampoco | Ya estamos en Metal 4 | Somos los primeros: lo que aprendamos de barreras Metal 4 va a [sintomas.md](sintomas.md). |

Esto **verifica** lo que [dxmt-metal4-estudio.md](dxmt-metal4-estudio.md) marcaba como "a verificar": DXMT sí graba en *chunks* (32) y codifica en un hilo aparte, sí fusiona pasadas y convierte clears en `loadAction`, sí usa argument buffers con `gpuResourceID`, y su licencia actual es LGPL 2.1+ (MIT hasta v0.80).

---

## 4. Qué NO copiar (licencias y diseño)

| Proyecto | Licencia | Qué hacemos |
|---|---|---|
| DXVK | zlib/libpng | Permisiva, pero no copiamos código: SPIR-V/Vulkan no aplica y su arquitectura (hilo CS, GPL) resuelve problemas que nuestro AOT evita. Describimos mecanismos. |
| vkd3d-proton | LGPL 2.1 | Nada de código (enlazar o copiar obliga al `.app`). Solo el mecanismo de root signature y caché. |
| MoltenVK | Apache 2.0 | No lo usamos (regla: sin Vulkan en medio). Solo mecanismos. |
| DXMT | LGPL 2.1+ (MIT hasta v0.80) | Ni el código actual ni airconv. Las versiones MIT viejas tampoco: no compensan el riesgo de mezclar. |
| Proton | Estilo BSD (`LICENSE.proton`, Valve) para lo propio; cada submódulo con la suya | Solo referencia de cómo empaqueta DXVK/vkd3d por prefijo y de su `compat_config` por juego. Proton 11 trae FEX para ARM64; no aplica (no emulamos x86 con JIT). |

Tampoco copiar: el *ubershader* FFP como camino principal (§1.5), la caché de IR de DXVK, `VKD3D_CONFIG`/`dxvk.conf` como perillas de usuario (las desviaciones por juego van documentadas en el `AGENTS.md` del juego, con evidencia), ni la elección de GPU reportada de DXVK para Sims 2 sin evidencia propia.

---

## 5. Orden propuesto

1. **Medir §1.3 en Sims 2** (razón "feedback loop" en el resumen de respaldos). Si explica el hueco, corregir `Draw` (stages que leen textura + pasada sin el RT). Esfuerzo S–M.
2. **Lote B con el orden de DXVK** (§1.2): copias en GPU en el command buffer abierto. Esfuerzo L. También quita la espera de GPU que pesa en la medición contra CrossOver.
3. **Lista de §1.4** para el hover, con captura de Xcode en Metal 4.
4. **AoM: root signature en el puente D3D12 y traducción al crear el PSO** (§2). Va al `KANBAN.md` de `aomretold-mac` y de `macky-core` cuando lo decida Esteban.
5. **Sesgo de profundidad por formato pedido** y fans por índice: P3, cuando aparezca el síntoma.

## Notas de método

- Se leyó código en los commits citados; no se compiló ni ejecutó nada. Los informes de vkd3d-proton, MoltenVK y DXMT se hicieron con lectura dirigida por archivo y línea; no se leyó el submódulo `dxil-spirv` de vkd3d-proton.
- Las líneas de `macky-core` son de `main` en `fe65693`.
