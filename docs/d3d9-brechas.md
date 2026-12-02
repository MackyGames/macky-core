# Brechas de Direct3D 9 en `macky-core`

Inventario de lo que falta en nuestra implementación de D3D9 (puente `x86_d3d9_bridge.cpp` + `MetalBackend` + traductor de shaders) para la fidelidad de *The Sims 2* (primero), *NFS Underground 2*, *Zoo Tycoon 2* y *Prince of Persia*. Sirve para pasar los lotes al [KANBAN.md](../KANBAN.md); este documento no cambia código.

## Auditoría 2026-12-02 (Ghidra de Sims 2)

**En corto**

- No queda ninguna brecha visual grande probada en los logs. Las dos corridas `retratos2` cierran con 0 shaders sin traducir y 0 draws fuera de Metal. Eso no prueba que cada píxel sea correcto.
- Lo que falta es sobre todo **velocidad** (`ProcessVertices`, texturas, buffers) y **confirmar en la app** dos arreglos.
- Nuestro banco no mide nada de eso todavía. Por eso el lote 1 es medir.

Marcas: **[V]** verificado en el exe, un log o el código. **[H]** hipótesis. **[App]** solo se confirma jugando.
Código leído en `e8ea132`. Direcciones del descompilado de `Sims2EP9.exe`. Rutas: `bridge` = `src/x86_recomp/x86_d3d9_bridge.cpp`, `shims` = `src/x86_recomp/x86_shims_dx.cpp`, `mb` = `src/render_core/metal_backend.mm`.

### 1. Qué usa el juego de verdad

De `/tmp/sims2_retratos2_ref.log` (4.342 cuadros, la muestra más larga con `MACKY_TRACE_STATES`) salvo que se diga otra cosa.

| Tema | Qué se vio | ¿Lo hacemos? |
|---|---|---|
| Mezcla de draws (muestra de 17.458) | 43 % función fija sin shaders; 24 % vs_2_0 + ps_1_1; 15 % vs_2_0 + ps_2_0; 11 % vs_1_1 + ps_1_1; 6 % vs_1_1 sin PS | Sí, las cinco parejas |
| Iluminación | `LIGHTING` cambia 161.113 veces; `SPECULARENABLE`, `LOCALVIEWER` y `NORMALIZENORMALS` en 0 y 1. Fuentes de material fijas: ambiente 0, difuso 1, especular 2, emisivo 0 | Sí |
| Texgen | `TCI` 0x20000 (posición de cámara) y 0x30000 (reflexión) | Sí; cubo en función fija desde `fb712c9` |
| Matriz de textura | `TEXTURETRANSFORMFLAGS` 0, 2, 3, 0x104 (4 + proyectada); 0x100 en `retratos2_gpu` | Sí; proyectada desde `28bed9a`, [App] |
| Operaciones por etapa | etapas 0–2: 1, 2, 4, 5, 7, 13, 25; `RESULTARG` = TEMP; argumentos TFACTOR y TEMP | Sí. `MULTIPLYADD` (25) = a1·a2 + a0 (`basic.metal:497`) |
| Niebla, bump, wrap, clip planes, puntos, MRT, sRGB, MSAA | Solo se fijan al valor por defecto, una vez | No hacen falta en estas escenas. ST-02 y ST-05 bajan de prioridad |
| Filtros | lineal, anisotrópico 16, `MIPMAPLODBIAS` = -0,2 | Sí |
| Formatos en la etapa 0 | A8 5.117, DXT3 5.047, A8R8G8B8 4.624, sin textura 1.396, DXT1 1.103, A4R4G4B4 99, R8G8B8 63, X8R8G8B8 9 | Se ven bien; A8, A4R4G4B4 y R8G8B8 se convierten en CPU (N-06) |
| Llamadas de estado | 3,96 M `SetRenderState` + 4,16 M `SetTextureStageState` + 1,96 M `SetSamplerState` = 10,07 M en 4.342 cuadros, unas 2.300 por cuadro | Descartamos las que repiten valor (`bridge:4926`, `5002`, `5017`) |
| Buffers | pool 1 (MANAGED), uso 0x10 (SOFTWAREPROCESSING) | Ver N-04 |
| Device | `behavior=0x180` (MIXED + DISABLE_DRIVER_MANAGEMENT), depth 75, 1 back buffer, sin MSAA | Sí |
| Consultas de formato | 65 formatos distintos rechazados; en `retratos_ref`, R32F con filtro pedido 15 veces | Ver N-07 |

El motor **ya filtra** estados repetidos antes de llamar al device (`0x6b8570`, `0x6b7780` comparan con su copia). Quitar redundancia en nuestro lado daría poco [V].

La clase con vtable `0x1208a88` (125 métodos) imita a `IDirect3DDevice9` por dentro y dibuja por software [V: constructores `0x6a79e0`, `0x6aaf20`]. Su `ProcessVertices` (`0x6a98f0`, `0x6a9b40`) no es evidencia de lo que hace el camino normal [H: solo se usa con `forceSoftwareDevice`].

### 2. Respuestas nuestras que cambian el camino del juego

| Respuesta | Qué hace el juego | Estado |
|---|---|---|
| `DevCaps` HWTRANSFORMANDLIGHT, luces direccional y puntual, `MaxVertexIndex` ≥ 0xFFFF, `MaxStreamStride` ≥ 0xFC | Si falla una, fuerza vértices por software (`0x6b25ba`) | Cumplimos: stride 255 [V] |
| Versión de VS y PS | Fija límites propios: PS 8, 32 o 224 constantes (`0x6b25ba`) | vs_3_0 / ps_3_0 [V] |
| `ValidateDevice` y draw de prueba | Cualquier resultado distinto de 0 descarta el shader (`0x6b730a`) | Responde OK salvo shader no traducible [V] |
| `ProcessVertices` de prueba | 1 vértice a un VB de 0x400 bytes. Si falla, el material se descarta (`0x6b8370` → `0xf57c90`) | Caso (b) |
| `ProcessVertices` real | Si falla, **lanza una excepción** (`0x6a48b0`) | Hoy solo responde error en casos raros [V] |
| `GetAvailableTextureMem` y creación hasta agotar | Al arrancar crea 4.096+ texturas y 4.096+ RT hasta `OUTOFVIDEOMEMORY` | Tope de 2.047 MB; `Graphics Rules.sgr` queda en 2.048 [V] |

#### Caso (a): ¿por qué anunciar 8192 constantes bajó la velocidad?

**Respuesta corta:** el juego sí lee el valor, pero lo lee con software apagado. Ahí siempre respondimos 256. No encontramos ningún camino del juego que cambie entre 256 y 8192. La causa de la caída sigue sin probarse.

Revisado en desensamblado de `rld-s2mg/Sims2EP9.exe`, contando los `push`. Ese es el exe del proyecto de Ghidra; el de `retail_sp9` es otro archivo.

**Qué hace el juego con el device MIXED (`behavior=0x180`)**

| Paso | Dirección | Dónde queda | Con `4989807` | Ahora |
|---|---|---|---|---|
| Software encendido, pide las caps | `0x6b2b1b`, `0x6b2b50` | objeto + 0x598; el valor en 0x660 | 8192, recortado a 1024 | 256 |
| Software apagado, pide las caps | `0x6b2b98`, `0x6b2bce` | pila `esp+0xd8`, copia en objeto + 0x468 | 256 | 256 |
| Lee el valor de la pila | `0x6b2e01` (`esp+0x1a0` = 0xd8 + 200) | campo 0x748 = índice 0x10 | 256 | 256 |
| Límite de software | `0x6b2e92` | campo 0x74c = índice 0x11 | 1024 fijo | 1024 fijo |

- [V] Las dos afirmaciones en conflicto eran ciertas a medias: índice 0x10 viene de nuestras caps (hardware); índice 0x11 es el 1024 fijo (software). Se corrige el «no hay lector».
- [V] `0x6b2bd1` es la dirección de retorno de las caps con software **apagado**. La copia con software encendido no pasa por la pila en este camino.
- [V] `0x6b0b40` solo baja lo que pase de 1024; no sube el 256.
- [V] Si el device fuera solo software (`0x20`, `0x6b2a60`), la copia de la pila sería la de software, pero 0x6fe queda en 0 y 0x748 no se escribe (`0x6b2dd4`). No es el caso de este juego.

**Quién usa los índices.** Solo `0xf38750` los pide con un número escrito en el código; es la casilla +0x20 de la tabla `0x12c44a0`. Los índices calculados en registros no se pueden descartar por búsqueda. La llama `0xf59890`:

| Llamada | Qué valida | `param_4` | Índice | Límite |
|---|---|---|---|---|
| `0xf5a258` | programa de preproceso | 0 fijo (`0xf5a24c`) | 0x11 | 1024 |
| `0xf5a350` | programa de vértices | byte +6 de la pasada | 0x10 si es 1, 0x11 si es 0 | 256 o 1024 |
| `0xf5a6cd` | programa de píxeles | byte +6 de la pasada | 0x10 o 0x11 | 256 o 1024 |

- [V] El byte +6 dice «esta pasada usa hardware»: bandera 0 del device (`0xf59a8a`), o el byte +7 de la descripción del programa si hay uno (`0xf59a7d`).
- [V] Decisión: si el programa pide más constantes que el límite, la validación falla (`0xf387a9`) y se descarta la pasada. Los otros dos pares (0x12/0x13 y 0x14/0x15) son constantes enteras y booleanas.
- [V] El preproceso exige solo la bandera 3 (0x6ff), que es 1 con device MIXED o de software (`0x6b2c55`). No depende de nuestras 256.
- [V] 0x660 (único lugar al que llega el 8192): ningún acceso directo. Las caps guardadas salen por `0x6afe00` y `0x6afe30`; busqué por bytes lecturas de +200 a menos de 160 bytes de una llamada a esas casillas (+0x60, +0x5c) y no hay ninguna que parezca caps. También busqué lecturas +200 tras `GetDeviceCaps` con buffer en pila: en la capa gráfica, solo `0x6b2e01`.
- [H] Queda un hueco: que alguien guarde el puntero y lo lea lejos. Ese lector vería 1024 en vez de 256.

**Historia de los builds (corregida)**

- [H] El build rápido fue `7c26942` (dicho por la sesión que midió; no lo pude comprobar). No tenía `a8631f2`.
- [H] `/tmp/sims2_live.log` (22:40) es de ese build, **no** posterior al revert (misma fuente; el log no trae hash). [V] Trae 38 fallos de `slot85`. Si es ese build, anunciaba 256 y ya llegaba a `ProcessVertices`.
- [V] `d6a089f` = `7c26942` + main (`b054fa8`): agrega 4 commits de código sin aislar, `fb712c9`, `28bed9a`, `a6e5bc5` y `4989807` (`git log 7c26942..d6a089f`). El banco de 8192 solo es una parte de `4989807`.
- [V] `92f5452` quitó solo la respuesta de la cap. El resto de `4989807` sigue: acepta registros c256–c8191 (antes `INVALIDCALL`), banco que crece, máscaras de 8192 bits y `ProcessVertices` con esas constantes.
- [H] La cap sola no explica la caída, si no existe el lector del hueco. Sospechosos: los otros tres commits, el resto de `4989807`, o una escena distinta. `a8631f2` no explica que el build rápido fuera rápido.

**Cómo cerrarlo [App]:** primero bisecar los 4 commits sobre `7c26942`, uno a uno. Misma partida y cámara, 5 corridas de 60 s, alternadas. Comparar `steps/s`, `present/s` y, por cuadro, llamadas y milisegundos de `ProcessVertices` y `Lock`. El interruptor de la cap (256 / 1024 / 8192) va después y sirve para confirmar el hueco [H]. No volver a cambiar la cap antes de eso.

#### Caso (b): Sims rojos y silo/granero

**Sims rojos: causa casi segura, arreglo sin confirmar.**

- [V] En la corrida con fallos, justo después de los `slot85 -> 0x8876086c` aparece `TEXTUREFACTOR` rojo (`0x7eff0000`, `0xf1ff0000`, `0xebff0000`; `retratos2_ref.log:12474` en adelante). En `retratos_ref.log` hay 5.001 valores distintos, muchos `..ff0000`. Encaja con un material de respaldo rojo que pulsa.
- [V] La cadena en el exe existe: preproceso falla → `0xf57c90` descarta la pasada.
- [V] `retratos2_gpu.log` no tiene fallos de `slot85` ni rojo, **pero tampoco** líneas `ProcessVertices:` ni cambios de `CLIPPING`. Esa corrida nunca pasó por ahí: no confirma nada.
- **[App]** Abrir Vista Gentil, familia Lápida, con `MACKY_TRACE_STATES=1`. Bien si aparece `ProcessVertices: vs_X_Y -> output decl`, no aparece `slot85 -> hr=0x8876086c` y no hay `TEXTUREFACTOR` `..ff0000`.

**Silo y granero: arreglo coherente, sin confirmar.** [V] Los draws sin color de vértice existen (43 % función fija, casi todos POSITION + NORMAL + TEXCOORD). [App] Mirar Colinas del Río Flor con el build que trae `2f2a6d2`. El cartel blanco puede ser otra causa.

### 3. Dónde se va la CPU

**Línea base.** M4 Pro, `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`, 7 repeticiones, mediana (mín–máx). Carga del sistema ≈ 3, así que no es un Mac en reposo.

| Métrica | `build/d3d9_bench` (5.000 draws) | `build/d3d9_bench --draws 1500 --frames 300 --warmup 2` |
|---|---|---|
| `ms_per_frame` | 11,698 (11,550–11,929) | 3,078 (3,052–3,134) |
| `us_per_draw` | 2,340 (2,310–2,386) | 2,052 (2,035–2,089) |
| `us_draw_call` | 1,395 (1,372–1,446) | 1,132 (1,116–1,155) |
| `thread_cpu_ms_per_frame` | 11,688 (11,544–11,910) | 3,076 (3,050–3,123) |
| `cpu_ms_per_frame` | 13,181 | 3,134 |
| `rss_mb` / `footprint_mb` | 65,9 / 187,0 | 43,6 / 165,9 |

`gpu=1` en todas. Por llamada: `Set*ShaderConstantF` 0,315 µs, `SetTexture` 0,314, `SetStreamSource` 0,395, estados 0,305.

**Perfil del banco** (`sample` 6 s, hilo del juego): draw completo 38,7 %, del cual `MetalBackend::Draw` 31,5 %. El resto es sobre todo el intérprete x86 del propio banco y su cronómetro (~5 %). `RefreshDrawCache` solo 0,5 %: la caché de draw **no** es el problema en esta carga [V].

**Intérprete de `ProcessVertices`** (prueba suelta, vs_1_1 sintético de 33 instrucciones, 7 repeticiones): **372 ns por vértice** (369–377), sin contar leer ni escribir el vértice. Estimado [H]: 10.000 vértices por cuadro serían unos 3,7 ms de los 16,6 ms de un cuadro a 60 FPS. `cbf0feb` puede activar ese costo por primera vez.

**Lo que el banco no mide:** `Lock`/`Unlock`, `ProcessVertices`, función fija con luces, texturas que cambian, render a textura y lecturas de vuelta. Para esos no hay número base; los agrega el lote 1. No hay evidencia en los logs de cuántas lecturas de vuelta hace el juego por cuadro.

### 4. Brechas vigentes

| ID | Qué falta | Evidencia del juego | Nuestro código | Impacto | Tam. | Confianza |
|---|---|---|---|---|---|---|
| N-01 | El banco no cubre lo caro de Sims 2 | Sección 3 | `tools/d3d9_bench.cpp` | Medición | M | Alta [V] |
| N-02 | El log de errores para en 40 para **todo** D3D9: tapa lo que falla después | 38 de 40 se gastaron en `slot85` | `bridge:898-901` | Diagnóstico | S | Alta [V] |
| N-03 | `ProcessVertices` interpreta vértice por vértice y arma textos de log en cada llamada | `0x6a48b0`, `0x6b8370`; 372 ns por vértice | `bridge:3121-3225` (textos en `3145`, `3183`); `shader_ir_interp.cpp`, `IrVertexRunner::Run` | CPU | M | Alta en el costo [V]; media en cuánto lo usa el juego [App] |
| N-04 | `DISCARD` y `NOOVERWRITE` se aceptan en buffers MANAGED; DXVK los ignora fuera de DEFAULT (`d3d9_device.cpp:5463-5467`). Tras `a8631f2`, un `DISCARD` parcial deja bytes de otro buffer | Buffers pool 1, uso 0x10. No vimos qué flags pasa | `bridge:777-812`, `818-846` | Visual | S | Media [H] |
| N-05 | Cada `Lock` copia de `host` a memoria del juego y cada `Unlock` copia de vuelta y luego a la GPU | 29 % del hilo estaba en `Lock` antes de `a8631f2`; falta volver a medir | `LockSub:758`, `LockBuffer:777`, `UnlockBuffer:818`, `UnlockSub:850`, `GpuBufferFor:~2637` | CPU | M | Media |
| N-06 | A8, A4R4G4B4, R8G8B8 y otros se convierten a 32 bits en CPU; un cambio resube **todos** los niveles; `UpdateTexture` no usa el rectángulo sucio (RES-04, RES-07) | A8 es el formato más usado en la etapa 0 | `GpuTextureFor:2566-2620`, `UpdateTexture:4578` | CPU y memoria (A8 ocupa 4×) | M | Alta en el código; baja en con qué frecuencia cambian |
| N-07 | R32F responde "no" a filtro y mezcla. **Revisado: se deja así**; falta la A/B en la app (nota abajo) | `22/0x20001/3/114` ×15 en `retratos_ref` y en `live`. Pregunta el motor (`0xecf730`), no D3DX. El "no" hace que muestree R32F sin suavizar (`0xecfa30`) | `D3d9FormatSupported` en `shims` | Imagen de las texturas R32F (¿sombras?) | S | Alta en el mecanismo [V]; baja en qué se vería [App] |
| N-08 | Costo fijo de `MetalBackend::Draw`: ~81 % del draw del banco | 800–3.400 draws por cuadro en los logs | `mb:3723`, `RingBytes mb:1217`, `EncShaderConstants mb:3214` | CPU | M | Alta en el banco; media en el juego |
| N-09 | `ProcessVertices` de función fija a destino sin POSITIONT responde error | No visto | `bridge:2950` (`PvOutputLayout`) | Visual | S | Baja [H] |
| N-10 | Draw por GPU con más de 256 constantes: lee solo c0–c255 | El motor permite 1024 en software (índice 0x11) y 256 en hardware (0x10). No vimos la línea `constants past c255` | `bridge:3686` | Visual | M | Baja [H] |
| N-11 | Falta un interruptor para probar `MaxVertexShaderConst` | Caso (a) | `bridge:4283` | Decisión | S | Alta |
| N-12 | El juego no pide `FPU_PRESERVE` (0x2). En Windows, D3D9 pondría las cuentas decimales del procesador (x87) en 24 bits | `behavior=0x180` en los logs [V] | `bridge` no lo menciona; no revisé la CPU | Cálculos del juego | M | Baja [H]. Es de CPU: fuera de los lotes |

#### Nota de N-07: qué pregunta el juego y qué decidimos

**Respuesta corta:** no cambiamos ningún formato ni cap. Nuestra GPU sí filtra y mezcla R32F (prueba `TestBackendR32fFilterAndBlend`, Metal 4 y Metal 3). Pero contestar "sí" cambia cómo el juego dibuja, y eso solo se ve jugando.

**Cómo pregunta el motor** [V, desensamblado de `rld-s2mg`]

- Recorre todos los formatos con una lista de 11 tipos de uso (`0x13fe898`): `0x6b1040` pregunta uno; `0x6b0ea0` junta los que respondieron "sí".
- De esa lista, `0x678100` escoge el que tiene **menos bits** de color que alcancen. Por eso un formato nuevo puede ganarle al que hoy se usa.
- `0xf489a0` crea los render target de textura. Con la bandera `+0x28 & 4` pide 32 bits en un solo canal, o sea R32F, y solo exige uso "render target" (clase 8, `0xf48a23`). Eso ya lo contestamos "sí".
- `0xecf730` pregunta si una textura se puede filtrar. Si es "no", `0xecfa30` pone filtro POINT, sin mips ni anisotropía. También la usan las validaciones `0x6bed00` y `0x6befc0`.

| Consulta (uso/tipo/formato) | Quién pregunta | Con "sí" | Con "no" | Tarjetas 2004-2008 [conocimiento general, sin medir] | DXVK / Wine | Decisión |
|---|---|---|---|---|---|---|
| `0x20001/3` R32F, filtro | `0xecf730` desde `0xecfa30` | Conserva lineal | POINT | GeForce 6/7 no; GeForce 8 y Radeon HD 2000 sí | DXVK no mira el bit de filtro: "sí" si es destino y se muestrea. Wine: según el driver | Sin cambio, **por probar en la app** |
| `0x80001/3` R32F, mezcla | `0x6b1040`, clase 7; listas usadas en `0x9ecb27` y `0xf48a5d` | Entra a la lista | No entra | Igual que filtro | DXVK pregunta a la GPU (`CheckDeviceVkFormat`). Wine: según el driver | Sin cambio: no vimos quién la necesita; la bandera 4 va por la clase 8 |
| `0x80001/3` y `0x1/3` R5G6B5, X1R5G5B5, A1R5G5B5 | mismas listas | Podría ganarle a otro formato si se piden 16 bits | Hoy el escogido es otro | R5G6B5 sí en general | DXVK sí si la GPU puede | Sin cambio: `ToMtlTargetFormat` no los crea como destino |
| Otros destinos: L8, A8L8, A8, A4R4G4B4, R3G3B2, 115, 116, DXT, YUV | barrido de las listas | Entra a la lista | No entra | 116 y L8 varían; DXT y YUV no | DXVK según la GPU | Sin cambio: el backend no los crea |
| `0x0/3` 35 y 111–116 (textura normal) | barrido, 1 vez | Entra a la lista | No entra | Varía | DXVK sí si la GPU puede | Sin cambio: el bridge no sube esos formatos |
| `0x2/1` 73, 79, 83 (D15S1, D24X4S4, D24FS8) | `0x6b02d0`, con `CheckDepthStencilMatch` | Entra a la lista | Usa otro (D24S8, 75) | Casi ninguna | DXVK según su tabla | Sin cambio: D24S8 ya se usa |
| Cap anisotropía en cubos (`CubeTextureFilterCaps` 0x400 / 0x4000000) | `0xed12b0` | Conserva anisotropía en cubos | Baja a lineal | Muchas sí | Según la GPU | Sin cambio: puede costar velocidad; **por probar en la app** |

**Por probar en la app (R32F con filtro).** Dos compilaciones iguales, salvo que la de prueba quita `kUsageQueryFilter` de la condición de R32F en `D3d9FormatSupported`:

1. Correr las dos con la misma partida, misma cámara y mismo nivel gráfico, en la escena de `retratos_ref` (ahí salieron las 15 consultas). Guardar un log por corrida.
2. Comprobar que `22/0x20001/3/114` sale en `CheckDeviceFormat NOTAVAILABLE` sin el cambio y ya no sale con él. Si no sale en la corrida sin el cambio, la escena no sirve.
3. Comparar capturas (bordes de sombras), `MACKY_D3D9_STATS` y que no cambie el nivel que escogió `Graphics Rules.sgr`.
4. Solo si se ve igual o mejor y no baja la velocidad, se anuncia.

La prueba de cubos es igual: encender 0x400 y 0x4000000 en `CubeTextureFilterCaps` (`w[17]`) y mirar agua y reflejos. Antes hay que probar en Metal que el backend aplica anisotropía a cubos.

### 5. Lotes (ordenados por impacto en Sims 2)

**Choques:** los seis tocan `bridge` salvo el 1 (casi todo) y el 5 (casi todo en `mb`). Las funciones sí están separadas. Cada lote trabaja en su worktree y se fusiona de a uno.

| Lote | Brechas | Funciones que toca | Pruebas nuevas | Medición antes y después |
|---|---|---|---|---|
| **1. Medir** (va primero) | N-01, N-02, N-11 | `tools/d3d9_bench.cpp` (modos `--lock`, `--pv`, `--ffp`, `--tex`); `BuildTable` (límite por método); `GetDeviceCaps` (slot 7) | El límite de log es por método; la cap sin la variable sigue en 256 | `build/d3d9_bench`: 2,340 µs/draw no debe subir 3 %. Publica la base de los modos nuevos |
| **2. `ProcessVertices` rápido** | N-03, N-09 | `ProcessVerticesVs`, `ProcessVerticesImpl`, `PvOutputLayout`, `Pv*`; `shader_ir_interp.cpp` | Mismo resultado exacto que el intérprete actual en vs_1_1, vs_2_0 y vs_3_0 con paleta de huesos | `d3d9_bench --pv` (lote 1). Base suelta: 372 ns/vértice. Sin meta inventada: reportar la mejora |
| **3. Buffers** | N-04, N-05 | `LockBuffer`, `UnlockBuffer`, `LockSub`, `UnlockSub`, `AllocMem`, `GpuBufferFor` | `DISCARD` en MANAGED conserva datos; locks anidados; NOOVERWRITE; READONLY | `d3d9_bench --lock` (base la da el lote 1); 2,340 µs/draw sin regresión |
| **4. Texturas** | N-06 | `GpuTextureFor`, `UpdateTexture`, `AddDirtyRect`, `UnlockSub` (solo la marca de cambio); formatos en `mb` | A8, A4R4G4B4 y R8G8B8 iguales a la referencia; un nivel sucio sube solo ese nivel | `d3d9_bench --tex`; `footprint_mb` base 187,0 y 165,9 |
| **5. Costo por draw** | N-08, N-10 | `MetalBackend::Draw`, `RingBytes`, `EncShaderConstants`; `BuildGpuDraw` y `GpuDraw` | Imágenes doradas iguales en Metal 4, Metal 3 y referencia; validación en 0 errores | `us_draw_call` base 1,132 y 1,395; `us_per_draw` base 2,052 y 2,340 |
| **6. Caps** | N-07 y cerrar el caso (a) | `D3d9FormatSupported` y `WriteWin32D3dCaps9` (`shims`) | R32F según lo que diga la GPU, con una prueba de filtro y mezcla reales | Banco sin regresión; y la bisección y la A/B del caso (a) [App] |

**Se pueden correr a la vez sin tocar las mismas funciones:**

1. Primero el lote 1, solo.
2. Después, en paralelo: **2, 3, 5 y 6**.
3. El **4** choca con el 3 en `UnlockSub`, y con el 5 si ambos tocan formatos en `mb`. Va después del 3, o en paralelo si el 3 se queda solo con buffers (`LockBuffer`, `UnlockBuffer`).

Ojo: el lote 2 llama a `SubData` y marca cambios con los mismos campos `dirty_*` que el lote 3. No editan la misma función, pero el segundo en fusionarse debe repetir las pruebas del otro.

**Corridas en la app pendientes:** Vista Gentil (Sims rojos), Colinas del Río Flor (silo), CAS (espejo), la bisección de los 4 commits sobre `7c26942` y, después, la A/B de 8192.

### 6. Qué filas viejas ya están resueltas

Cada fila de abajo lleva la marca en su ID. Se contrastó con `KANBAN.md` (Done), la historia de git y partes del código; no volví a probar cada una. "Parcial" = el resto sigue abierto.

- **Resueltas:** DEV-01, DEV-02, DEV-03, DEV-06, DEV-07, RES-02, RES-05, FMT-01, FMT-05, FMT-06, FMT-08, ST-01, ST-04, ST-07, SH-01, SH-02, SH-05, SH-08, SH-09, PRES-01, PRES-03, Q-03.
- **Parciales:** DEV-08 (los parches ahora dan error), DEV-09, DEV-10, DEV-11 (falta la precisión del x87), RES-03, FMT-04, FFP-01 (falta volumen), PRES-05.
- **Sin uso en estas corridas, prioridad más baja:** ST-02, ST-05.

---

## Cómo leerlo

- **Fuentes:** código leído en esta rama (sin ejecutar nada), `KANBAN.md` (Lotes 1–13, FFP restante, IR) y [sintomas.md](sintomas.md) para no repetir lo resuelto; comportamiento de referencia: documentación de D3D9 de MSDN y, como comparación, Wine (`wined3d`) y DXVK (`d3d9`), de memoria. No se clonó nada.
- **Uso real en Sims 2 (2026-11-30):** la columna **Sims 2 lo usa** cruza cada brecha con lo que `Sims2EP9.exe` llama de verdad (Ghidra: `sims2-mac/re/d3d9_calls.tsv`, `d3d9_queries.tsv`, `xrefs.sqlite`, descompilado y desensamblado; ver [Hallazgos de uso](#hallazgos-de-uso-de-sims-2)). Etiquetas: **Sí** (hallado, con dirección y confianza), **Catálogo** (el motor puede fijarlo: está en sus tablas de estados, pero el valor real depende de la corrida), **No encontrado**, **Por confirmar**. Los conteos del TSV son cotas con mucho ruido (el juego envuelve el device y varios offsets coinciden con métodos de sus propias clases COM): solo cuento como "sí" lo que verifiqué leyendo la función.
- **Prioridad (reordenada por uso real):** **P1** = rompe o degrada *The Sims 2* con evidencia de uso. **P2** = *Sims 2* lo usa o lo expone al jugador (opción de menú) pero el efecto es acotado, o es probable en NFSU2/ZT2/PoP. **P3** = no encontrado en *Sims 2*, ya resuelto, o solo por completitud / contrato COM. Las prioridades de antes (basadas en el `analisis.md` sin datos del exe) están en el historial de git.
- **Esfuerzo:** S (horas, un archivo), M (1–2 días, backend + puente + prueba), L (varios días o toca el diseño).
- **Juego:** el que lo necesitaría si se sabe. "general" = parte del contrato de D3D9 sin un juego identificado. Los planes de `nfsu2-mac`, `zootycoon2-mac` y `pop-trilogy-mac` aún no tienen `analisis.md`, así que para ellos casi todo es "por confirmar".
- **"Por confirmar"** = la brecha existe en el código, pero no sé si el juego llega a ese camino. No se inventó ninguna brecha: cada fila tiene `archivo:línea`.
- **Cómo se manifiesta:** *descarte* = el draw no se dibuja (fuera de cuadros de captura, un draw que cae a respaldo se descarta: `x86_d3d9_bridge.cpp:3145`, solo queda el conteo `dropped=` del log de `[x86 D3D9 fallbacks]`); *silencioso* = devuelve `S_OK` sin hacer el trabajo; *error* = devuelve `D3DERR_*`; *cap* = el valor reportado no coincide con lo implementado.

Rutas abreviadas: `bridge` = `src/x86_recomp/x86_d3d9_bridge.cpp`, `shims` = `src/x86_recomp/x86_shims_dx.cpp`, `rc` = `include/macky/render_core.hpp`, `mb` = `src/render_core/metal_backend.mm`, `tr` = `src/render_core/d3d9_shader_translator.cpp`, `dev9` = `src/render_core/d3d9_device.cpp`.

## Lo que ya está resuelto (no se repite abajo)

FFP completo (8 luces, fog, clip planes, texgen, blending indexado, tweening, `D3DFILL_POINT`/wireframe), 8 stages de textura, MRT de 4 RT + RT flotantes + `A2R10G10B10`, stencil de dos caras, depth bias, instancing (`SetStreamSourceFreq`), cube/volume/autogen mipmaps en GPU, estados de sampler (lod bias, border, sRGB), state blocks reales, queries `EVENT`/`OCCLUSION` reales, `ProcessVertices` FFP, `GetRasterStatus`, `Reset` completo, presupuesto de VRAM, traductor de shaders SM1–3 sobre `macky::ir`, `SetGammaRamp`, `SetCursorProperties`. Pendientes que ya están en el Kanban y no se duplican: exponer `macky::ir` al manifiesto AOT / migrar `TranslateAsm`, hover blanco solo en Metal 4, medición contra CrossOver/Sikarugir, D3D8 sobre el puente.

---

## 1. Device (`IDirect3DDevice9`)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| DEV-01 (**resuelta**) | `StretchRect`, `ColorFill`, `UpdateSurface`, `GetRenderTargetData` pasan por el espejo de CPU (`SubHost` -> `SyncToCpu` -> `ReadRenderTarget` espera a la GPU) en vez de un blit en GPU | Cada copia entre render targets o hacia un surface es una **espera de GPU**; en post-proceso por cuadro (bloom, blur, copia del back buffer a textura) baja los FPS. Con RT flotante o de 16 bits, `SubHost` no tiene los bytes reales (la lectura convierte a `0xAARRGGBB`) y la copia sale mal o vacía | Sims 2 (por confirmar), NFSU2 y PoP (post-proceso), general | L | **Parcial.** StretchRect y UpdateSurface solo dentro de D3DX estático (`0xdd44d6`, `0xdd425b`; 1 sitio c/u, media-alta, leído en el descompilado). GetRenderTargetData y ColorFill: **no encontrado** (los 25 y 33 del TSV son objetos propios del juego: `0x52777d`, `0x6fae95`). Hecho en Lote B | P3 | `bridge:1670-1696` (`SubHost`/`SubCommit`), `bridge:1698` (`CopyRect`), `bridge:3365`, `3396`, `3406`, `3434` |
| DEV-02 (**resuelta**) | `StretchRect` solo hace vecino más cercano y solo escala 32 bits; `D3DTEXF_LINEAR` se ignora; formatos distintos de A8R8G8B8/X8R8G8B8 no se convierten | Reducción/ampliación con bordes dentados donde D3D9 filtra en lineal; con formato no 32 bits devuelve `S_OK` y **no copia** (silencioso). El espejado por rect invertido tampoco se hace | general | M | Sí, solo filtro `NONE` (0), mismo formato y tamaño que el origen (`0xdd44d6`, 1 sitio, media-alta). Linear no se usa | P3 | `bridge:3406-3432` (`if (!c32) return kOk` en `3421`), `shims:1041-1050` (lo que `CheckDeviceFormatConversion` declara) |
| DEV-03 (**resuelta**) | Copias con formato distinto no devuelven error: `CopyRect` sale sin hacer nada y el método responde `S_OK`; `UpdateSurface` no valida pools (`SYSTEMMEM` -> `DEFAULT`), `StretchRect` no valida combinaciones prohibidas (depth, mismo surface con rects que se solapan, `Lockable`) | Un juego que depende de `D3DERR_INVALIDCALL` para elegir otra ruta nunca la recibe; el fallo se ve como imagen vacía | general | S | Sí: D3DX decide por el código de retorno; si UpdateSurface falla copia por CPU (`0xdd425b` -> `0xdd4136`, 1 sitio, media-alta). Hecho en Lote B | P3 | `bridge:1698-1701`, `3365-3375`, `3406-3412` |
| DEV-04 | `Clear` recorta al viewport pero ignora `D3DRS_SCISSORTESTENABLE` | Con scissor activo, `Clear` pinta fuera del rectángulo (Wine intersecta con el scissor). **Por confirmar** si D3D9 nativo lo hace en el hardware de la época | general | S | Scissor sí (`SetScissorRect` `0x6b5756`, `D3DRS_SCISSORTESTENABLE` literal 0xAE en `0x6b5bc3`); `Clear` sin rects (`0x6a6c06`). Clear con scissor activo: por confirmar | P3 | `bridge:3054-3081` (`ClearRects`, solo viewport) |
| DEV-05 | `TestCooperativeLevel` siempre `D3D_OK`: nunca `D3DERR_DEVICELOST` / `D3DERR_DEVICENOTRESET`; `Reset` no comprueba objetos `D3DPOOL_DEFAULT` vivos | Los juegos que perderían el device al hacer Cmd-Tab / suspender pantalla no ejercitan su ruta de recuperación (por diseño: Metal no pierde recursos). Un `Reset` con DEFAULT vivos no da `INVALIDCALL` | general | S | Por confirmar. Hay wrapper de `TestCooperativeLevel` (`0x6bb590`) y ruta de recreación tras `Reset` (`0x6a6739`); con Metal nunca se activa | P3 | `bridge:3170`, `3233-3278` |
| DEV-06 (**resuelta**) | `GetDisplayMode` del device devuelve el tamaño del back buffer y siempre `X8R8G8B8`, no el del escritorio; `IDirect3D9::GetAdapterDisplayMode` sí usa el escritorio | Incoherencia entre las dos llamadas; en ventana un juego que calcula la resolución máxima con `GetDisplayMode` ve el tamaño de su propia ventana | Sims 2 (por confirmar) | S | Sí: wrapper de `GetDisplayMode` (`0x6aa170`); enumera modos de 5 formatos (`0x6b25ba`: `GetAdapterModeCount` x1, `EnumAdapterModes` x4, `CheckDeviceType` x17). Efecto de la incoherencia: por confirmar | P2 | `bridge:3191`, `1450-1453` (`WriteDisplayMode`); `shims:1264-1280` |
| DEV-07 (**resuelta**) | `ProcessVertices` con vertex shader enlazado devuelve `D3DERR_INVALIDCALL`; no calcula iluminación de los colores copiados ni transformaciones/generación de texcoords | Salida de `ProcessVertices` incompleta para quien lo use con luces o `D3DTSS_TEXCOORDINDEX`. **Por confirmar** que algún juego lo llame | general | M | **Sí, 2 sitios en la capa DX (media-alta):** `0x6b8506` (prueba "Shader validation": 1 vértice, destino VB, declaración, `Flags=0x800`) y `0x6a4929`. Con VS enlazado devolvemos `INVALIDCALL` y el motor lo lee como shader inválido | P2 | `bridge:2228`, comentario `2113-2115` |
| DEV-08 (**parcial**) | `DrawRectPatch`, `DrawTriPatch` y `DeletePatch` devuelven `S_OK` sin dibujar; `SetNPatchMode` guarda el valor sin teselar; `GetNPatchMode` devuelve un entero en `EAX` (un llamador x87 lee `ST(0)`) | Superficies de parche desaparecen. Las caps no los anuncian (`NPATCHES`/`RTPATCHES` apagados), así que un juego bien escrito no los usa | general | L | No encontrado (sin `DrawRectPatch`/`DrawTriPatch` en el TSV). `SetNPatchMode` 6 sitios del TSV sin verificar | P3 | `bridge:3895-3897`, `3699-3701` |
| DEV-09 (**parcial**) | Vertex samplers (`D3DVERTEXTEXTURESAMPLER0..3` = 257..260) se mapean sobre los stages 0..3 de pixel (`SetTexture`) y sobre los samplers 12..15 (`SetSamplerState`) | Si un juego liga una textura de vértice **sobrescribe** la textura del stage 0..3. Latente: caps y `CheckDeviceFormat` dicen que no hay vertex texture fetch | general | S | No encontrado: tabla de samplers de 13 entradas, bucles de stages 0..7 (`0x6b5820`), sin índices 257+ | P3 | `bridge:3643-3645`, `3666`, `3671` |
| DEV-10 (**parcial**) | `SetClipStatus`/`GetClipStatus` solo guardan el valor; `SetPaletteEntries`/`GetPaletteEntries` no hacen nada; `SetSoftwareVertexProcessing` solo guarda | Coherente con las caps (sin paletas ni `D3DCLIPSTATUS`), pero un juego que lee `ClipUnion` tras un draw ve siempre 0 | general | S | Por confirmar: `SetClipStatus` 5 y `SetPaletteEntries` 20 sitios del TSV, sin verificar (cota con ruido) | P3 | `bridge:3633-3634` (`s[62]`,`s[63]`), `3680-3697` |
| DEV-11 (**parcial**) | `CreateDevice` ignora `BehaviorFlags` (`D3DCREATE_FPU_PRESERVE`, `MULTITHREADED`, `PUREDEVICE`, `SOFTWARE_VERTEXPROCESSING`) | D3D9 nativo pone el x87 en precisión de 24 bits si **no** se pasa `FPU_PRESERVE`; no sé si el ejecutor lo modela. Relevante por el uso intensivo de x87 de Sims 2. **Por confirmar** (toca `x86_hybrid`, no solo el puente) | Sims 2 | M | **Sí:** `SetSoftwareVertexProcessing` en 9 funciones de la capa DX (`0x6b25ba` x3, `0x6b6020`, `0x6b6929`, `0x6b6ad0`, `0x6b78ba`, `0x6b8570`, `0x6b91e0`); lee caps tras ponerlo en TRUE; valida `D3DUSAGE_SOFTWAREPROCESSING` en VB/IB (`0x6b730a`); claves `forceSoftwareVP`, `fixedFunctionHWVertexProcessingOK`. `FPU_PRESERVE`: por confirmar (no se halló un `CreateDevice` crudo) | P2 | `shims:1392-1397` (se guardan en `init.behavior_flags`, sin uso); `sims2-mac/docs/analisis.md` sección 2 |

## 2. Recursos (superficies, texturas, volúmenes, cubos, buffers)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| RES-01 | `IDirect3DSurface9::GetDC` devuelve `D3DERR_INVALIDCALL` (y `ReleaseDC` no hace nada) | Todo texto/dibujo GDI sobre un surface falla. D3DX `ID3DXFont` y algunos *splash/loading* lo usan. **Por confirmar**: Sims 2 importa `CreateDIBSection` pero no sabemos si lo cruza con `GetDC` | Sims 2 (por confirmar) | M | No encontrado: el D3DX estático no trae `ID3DXFont` (sin cadenas) y el `GetDC` importado es el Win32 de la ventana (6 sitios). El TSV no cubre `IDirect3DSurface9` | P3 | `bridge:913-914` |
| RES-02 (**resuelta**) | `SetPrivateData`/`FreePrivateData` no guardan nada y `GetPrivateData` devuelve `D3DERR_NOTFOUND` siempre | Quien guarda un puntero o GUID en un recurso (D3DX lo hace en algunos objetos) no lo recupera | general | S | Por confirmar (el TSV no cubre `SetPrivateData`) | P3 | `bridge:789-791`, `922-925` |
| RES-03 (**parcial**) | `GenerateMipSubLevels` y `SetAutoGenFilterType` no hacen nada; `GetAutoGenFilterType` siempre `D3DTEXF_LINEAR` (el filtro real de `GenerateMipmaps` es fijo) | Texturas **no** `AUTOGENMIPMAP` cuyo juego llama `GenerateMipSubLevels` (RT con mips) se quedan sin niveles inferiores; el filtro pedido se ignora | general | M | Por confirmar | P3 | `bridge:970-972` |
| RES-04 | `AddDirtyRect` no hace nada y `UpdateTexture` copia todos los niveles completos (ignora el rect sucio) | Solo costo: sube más bytes de los necesarios en cada actualización de textura grande (lightmaps, atlas) | general | S | Sí, solo costo: `UpdateTexture` 9 sitios del TSV (`0x56e380`, `0x56e46f`, `0x85acf2`, media) | P3 | `bridge:1003`, `1034`, `3376-3395` |
| RES-05 (**resuelta**) | `LockBox` ignora `pBox` (devuelve el inicio del nivel y no el offset de la caja) | Un bloqueo parcial de un volumen escribe en el lugar equivocado | general | S | No encontrado: el motor solo consulta `hasCubeMapSupport` entre sus claves de caps (`0x12cf830`), ninguna de volúmenes | P3 | `bridge:1081-1092`, `938-950` |
| RES-06 | Render target con cadena de mips (`CreateTexture` con `RENDERTARGET` y `Levels > 1`): solo el nivel 0 se muestrea en sitio; los demás niveles no siguen a la GPU. Tampoco hay RT cubo ni de volumen | Reflejos/sombras que dibujan en niveles > 0 o en caras de cubo salen vacíos. **Por confirmar** que algún juego lo haga (`CheckDeviceFormat` ya rechaza RT cubo/volumen) | general | L | Render a textura sí (cadenas `OceanReflection`, `PoolReflection`, `ScreenReflection`, `ShadowMap`, `enablePostProcessing`; "Too many render target surfaces" en `GZGraphic4RenderTargetsStateDX`). Niveles > 0 y RT cubo: por confirmar | P3 | `bridge:1901-1910` (`GpuTextureFor`, solo `children[0]`), `shims:1002-1007` |
| RES-07 | Formatos de 16 bits, luminancia, `A8`, bump y R8G8B8 se **decodifican en CPU** a BGRA8 en cada cambio de la textura (no hay formato Metal nativo) | Costo de CPU y de ancho de banda en texturas dinámicas de 16 bits (UI, lightmaps). Funciona | general | M | Sí (DXT1-5 y YUY2/UYVY/GRGB/RGBG en la rutina de lock de D3DX `0xdd42f7`, 1 sitio de cada creación) | P3 | `bridge:1930-1965` (`decode`), `src/render_core/d3d9_softraster.cpp:87-133` |
| RES-08 | Los buffers dinámicos sin `D3DLOCK_NOOVERWRITE`/`DISCARD` dependen de la heurística `Preserve`; el espejo `host` duplica cada buffer en CPU | Memoria y copias extra en vértices grandes; sin brecha de corrección conocida | general | M | Por confirmar (`CreateVertexBuffer` 1 sitio, `CreateIndexBuffer` 1 sitio del TSV: son pocos; el motor usa su propia capa) | P3 | `bridge:534-620` (`LockSub`/`LockBuffer`) |

## 3. Formatos (`D3DFMT_*`) y `CheckDevice*`

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| FMT-01 (**resuelta**) | **Sin MSAA**: `CheckDeviceMultiSampleType` solo acepta `D3DMULTISAMPLE_NONE`; `CreateRenderTarget`/`CreateDevice`/`Reset` guardan `MultiSampleType` pero el render es de una muestra, sin resolve | El juego no ofrece suavizado de bordes (Sims 2 tiene la opción) o, si lo pide sin consultar, no se aplica. `StretchRect` MSAA->no MSAA no resuelve | Sims 2 (por confirmar), NFSU2, ZT2 | L | **Sí:** opción Antialiasing y claves `AllowAntialiasing`, `antialiasingQuality`, `antialiasingSupport` (7 sitios), `enumerateMultisampleLevels` (`0x6b324e`). `CheckDeviceMultiSampleType` 37 sitios del TSV (ruido). Sin MSAA el juego simplemente no lo ofrece | P2 | `shims:1314-1330`, `bridge:3250` (`multisample` solo se copia), `3353-3363`, `rc:405` (`CreateRenderTarget` sin parámetro de muestras) |
| FMT-02 | Texturas flotantes **muestreables con carga desde CPU** (`R16F`, `G16R16F`, `A16B16G16R16F`, `R32F`, `G32R32F`, `A32B32G32R32F`) con `usage` 0: `CheckDeviceFormat` las rechaza y `DecodeTexture` no las decodifica | Ruta HDR por tabla de datos (LUT, gradientes) sale blanca o sin elegir esa ruta. Como RT sí existen (menos `G32R32F`/`A32B32G32R32F`) | general (por confirmar) | M | No encontrado: sin HDR ni claves de formato flotante. El `ShadowMap` como RT flotante ya lo cubrimos (RT sí) | P3 | `shims:980-988` (`kD3d9TextureFormats`), `src/render_core/d3d9_softraster.cpp:99-133` |
| FMT-03 | **Texturas de profundidad** (`INTZ`, `RAWZ`, `DF16`, `DF24`, `D24X8`/`D16` como textura): `CheckDeviceFormat` las rechaza ("hasta P1.3") | Sombras por mapa de profundidad y efectos de profundidad (SSAO, niebla suave) no se pueden usar. En 2004–2006 era raro; más probable en NFSU2/PoP | NFSU2, PoP (por confirmar) | L | No encontrado: el motor no consulta profundidad como textura; `ShadowMap` parece de color (por confirmar con una corrida) | P3 | `shims:975-976`, `1004-1007` |
| FMT-04 (**parcial**) | Formatos de display y de superficie no listados: `R8G8B8` (20), `A8R3G3B2` (29), `R3G3B2` (27), `A4L4` (52), `L16` (81), `G16R16` (34), `A16B16G16R16` (36), `A2B10G10R10` (31), `Q8W8V8U8` (63), `V16U16` (64), `A2W10V10U10`, `UYVY`/`YUY2`, `R8G8_B8G8`, `G8R8_G8B8`, `MULTI2_ARGB8`, `A1` | `CheckDeviceFormat` -> `D3DERR_NOTAVAILABLE`; el juego elige otro formato o falla. `GetFormatInfo` ya conoce algunos tamaños, pero sin decodificador/subida | general | M | Por confirmar (solo los FourCC que D3DX maneja en `0xdd42f7`) | P3 | `shims:980-988`, `bridge:66-82` |
| FMT-05 (**resuelta**) | **Bump maps** (`V8U8` 60, `L6V5U5` 61, `X8L8V8U8` 62) tienen decodificador y `D3DTOP_BUMPENVMAP` está en el FFP, pero `CheckDeviceFormat` no los acepta | Un juego que consulta antes de crear no usa el bump; uno que no consulta sí lo usa. Incoherencia de caps | general | S | No encontrado | P3 | `shims:980-988` vs `src/render_core/d3d9_softraster.cpp:117-132` |
| FMT-06 (**resuelta**) | `D3DUSAGE_QUERY_SRGBREAD` y `QUERY_SRGBWRITE` se rechazan, pero el backend **sí** implementa `D3DSAMP_SRGBTEXTURE` y `D3DRS_SRGBWRITEENABLE` | Un juego que consulta antes de activar sRGB cae a la ruta lineal (colores distintos a una GPU real); uno que no consulta lo usa y funciona | NFSU2, ZT2, PoP (por confirmar) | S | Hecho en Lote A. En los catálogos del motor: `D3DRS_SRGBWRITEENABLE` (194) y `D3DSAMP_SRGBTEXTURE` (11); uso real por confirmar | P3 | `shims:1017-1019` (`kUnsupportedUsage`), `bridge:1987`, `2536` |
| FMT-07 | Formatos de profundidad no listados: `D16_LOCKABLE` (70), `D15S1` (73), `D24X4S4` (79), `D32F_LOCKABLE` (82), `D24FS8` (83). Todos los que sí se aceptan se guardan como `Depth32Float_Stencil8`; **no hay profundidad lockable** | Un juego que bloquea el depth buffer (picking por Z, lectura de profundidad) no puede. La precisión de 32 bits difiere de D16/D24 (z-fighting distinto) | general | M | Por confirmar: `CheckDepthStencilMatch` 31 sitios del TSV, formatos `?` (ruido) | P3 | `shims:988`, `rc:411` (`CreateDepthStencil` solo D32F_S8) |
| FMT-08 (**resuelta**) | `CheckDeviceType` ignora formatos (siempre `OK` si adaptador 0 y HAL); `GetAdapterModeCount`/`EnumAdapterModes` solo para `X8R8G8B8`/`A8R8G8B8` (0 modos para `R5G6B5`, `X1R5G5B5`, `A2R10G10B10`) | Juegos que enumeran modos de 16 bits no ven ninguno | general | S | Sí: enumera modos de 5 formatos de display (`0x6b25ba`). En Mac solo importan los de 32 bits | P3 | `shims:1238-1295` |
| FMT-09 | `Direct3DCreate9Ex` / `IDirect3D9Ex` / `IDirect3DDevice9Ex` no existen; `RegisterSoftwareDevice` devuelve `INVALIDCALL` | No aplica a los 4 juegos objetivo (son de la era D3D9 puro). Solo por completitud | general | L | No aplica: `Direct3DCreate9` por `GetProcAddress` (cadenas `0x13b9ae2`, `0x1bd6c50`); sin `Ex` | P3 | `shims:1196-1201`; no hay registro de `Direct3DCreate9Ex` en `src/x86_recomp` |

## 4. Estados (render, sampler y texture stage)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| ST-01 (**resuelta**) | `D3DRS_SHADEMODE = D3DSHADE_FLAT` no se aplica (el backend siempre interpola) | Caras planas (depuración, algunas UI o geometría con normales por cara) salen con Gouraud | general | S | Catálogo: `SHADEMODE` (9) en la tabla del motor; el reset lo fija a GOURAUD (`0x6bdcbe`). Valor FLAT: por confirmar | P3 | `bridge:1432` (solo el default `GOURAUD`); ningún `RsOr(d, 9, ...)`; `src/render_core/shaders/basic.metal` sin `flat` |
| ST-02 | `D3DRS_WRAP0..7` (128..135) y `WRAP8..15` (198..205) no se leen: no hay envoltura cilíndrica de texcoords | Texturas que cruzan el borde (esferas, cielos, agua cilíndrica) muestran una costura. Pocos juegos lo usan | general | M | Catálogo: `WRAP0..7` y `WRAP8..15` (16 entradas, tabla `0x13feba8`). Uso real por confirmar | P3 | `bridge:2530-2600` (`RefreshDrawCache` no lee 128..135 ni 198..205); `rc:176` (`GpuTexCoordGen` sin campo wrap) |
| ST-03 | `D3DRS_ZENABLE = D3DZB_USEW` (2) se trata como `TRUE`: no hay W-buffer | Para la mayoría solo cambia la precisión; con proyecciones muy lejanas puede cambiar el orden de profundidad | general | S | Catálogo: `ZENABLE` (7). `D3DZB_USEW` por confirmar | P3 | `bridge:2554` |
| ST-04 (**resuelta**) | `D3DTA_CONSTANT` (6) y `D3DTSS_CONSTANT` (32) no se usan: el argumento `CONSTANT` sale **blanco** (`default` de `ff_arg`) | Mezclas por color constante por stage salen mal. **Las caps anuncian `D3DPMISCCAPS_PERSTAGECONSTANT`**, así que un juego puede usarlo | general (por confirmar) | S | Catálogo: `D3DTSS_CONSTANT` (32), `COLORARG0`, `ALPHAARG0`, `RESULTARG` en la tabla de TSS (`0x13fefd8`); uso real por confirmar. Lote A quitó `PERSTAGECONSTANT` de las caps | P3 | `shims:1064` (`0x000FCEF2` incluye `0x8000`), `src/render_core/shaders/basic.metal:424-435` (`ff_arg` sin caso 6), `rc:162` (`GpuTextureStage` sin `constant`), `bridge:2500-2510` |
| ST-05 | Estados de render sin efecto: `D3DRS_MULTISAMPLEANTIALIAS`/`MULTISAMPLEMASK` (161/162), `ANTIALIASEDLINEENABLE` (176), `DITHERENABLE` (26), `LASTPIXEL` (16), `POSITIONDEGREE`/`NORMALDEGREE` (172/173), `PATCHEDGESTYLE` (163), `ADAPTIVETESS_*` (181–184), `ENABLEADAPTIVETESSELLATION`, `DEBUGMONITORTOKEN` (165), `CLIPPING` (136) solo gobierna los clip planes | Se guardan y se devuelven con `GetRenderState`, pero no cambian el dibujo. `CLIPPING = FALSE` no apaga el recorte del frustum | general | S | `D3DRS_CLIPPING` (136) **sí lo fija el juego** con literal (`0x6b54b6`, `0x6b587e`). Catálogo también trae `MULTISAMPLEANTIALIAS`/`MASK`, `PATCHEDGESTYLE`, `POSITIONDEGREE`/`NORMALDEGREE`, tesselación; efecto de cada uno por confirmar | P3 | `bridge:3594-3601` (guarda sin interpretar); lista de `RsOr(d, N, ...)` en `bridge:2500-2600`; `2599` |
| ST-06 | `D3DSAMP_ELEMENTINDEX` (12) y `D3DSAMP_DMAPOFFSET` (13) se guardan pero no se usan | Sin efecto; DMAP/N-patches no están en las caps | general | S | Catálogo: `ELEMENTINDEX` y `DMAPOFFSET` (tabla de samplers de 13 entradas, `0x13ff0b0`); sin efecto en nuestras caps | P3 | `bridge:1503-1510`, `FillSamplerState` en `bridge:1976-1990` |
| ST-07 (**resuelta**) | `D3DRS_DEPTHBIAS` se escala por 2^24 siempre, sin mirar el formato del depth buffer | Con un depth de 16 bits el sesgo real queda 256 veces más pequeño que el pedido. **Por confirmar** contra DXVK, que escala según el formato | general | S | Catálogo: `DEPTHBIAS` (195) y `SLOPESCALEDEPTHBIAS` (175); formato de depth que pide `CreateDevice`/`CheckDepthStencilMatch`: por confirmar | P3 | `rc:255` (comentario de `depth_bias`: "scales it by 2^24"), `bridge:2534-2535` |
| ST-08 | Cada texture stage > 7 y `D3DTSS_TEXCOORDINDEX` con índice >= 8 deja la draw como `stage_err` ("texcoord index > 7") | Draw **descartado** (D3D9 también lo considera inválido, pero el nativo no descarta) | general | S | No encontrado: el motor recorre 8 stages (`0x6b5820`, bucle `< 8`) | P3 | `bridge:2504`, `2714` |

## 5. Shaders (traductor SM1–3 sobre `macky::ir`)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| SH-01 (**resuelta**) | Un shader que no se traduce deja el **draw descartado** (no hay reintento ni respaldo). El log lo cuenta como `shader_fail` y `dropped`, pero no dice qué instrucción falló en el resumen por cuadro | Objetos sin dibujar. Sims 2 enlaza fragmentos de `vs_1_1`..`vs_3_0` / `ps_2_0`..`ps_3_0` en ejecución (`ID3DXFragmentLinker`), así que el conjunto de combinaciones es amplio y desconocido. Hay que medir cuántas fallan | Sims 2 (la mayor incertidumbre), todos | M | **Sí, crítico.** El motor ensambla y enlaza shaders en ejecución con D3DX estático (ensamblador `0x127254c`, linker `0x126c9f4`; `CreateVertexShader` 11 y `CreatePixelShader` 3 sitios, media) y los **valida** con `ValidateDevice` + un triángulo (`0x6b730a`) o `ProcessVertices` de 1 vértice (`0x6b8506`); clave `skipValidateDevice`. Nuestro `ValidateDevice` da OK siempre y `DrawPrimitive` nunca falla: el motor jamás descarta un shader que no sabemos traducir | P1 | `bridge:2458-2470`, `3139-3146`, `2812-2819` (`ClassifyFallback`), `tr:632-634` (`Fail`) |
| SH-02 (**resuelta**) | Direccionamiento relativo solo en registros de constantes: `v[a0.x+n]` sobre **entradas** (vs_3_0) y relativo en destino fallan | Un vs_3_0 con entrada indexada (animación con arreglos de entradas) no traduce | general (por confirmar) | M | Por confirmar. Lote A resolvió las entradas relativas; queda el destino relativo | P3 | `tr:642`, `742` |
| SH-03 | **Vertex texture fetch**: `texld`/`texldl` en vertex shader falla ("vertex texture fetch") y las caps/`CheckDeviceFormat` dicen que no hay VTF | Displacement de vértices (agua, terreno) por textura no funciona; hoy lo evita el juego si consulta las caps (`VertexTextureFilterCaps = 0`) | general (por confirmar) | L | No encontrado: sin claves de VTF; el motor decide por `maxVertexProgramVersion*HW` | P3 | `tr:879`, `shims:1131`, `1017-1019` |
| SH-04 | Restricciones de salida de vs_3_0: más de 12 registros de salida, semántica declarada dos veces o uso no soportado (`oTexcoord` > 7 sin mapa, etc.) hacen `Fail`; entradas >= 16 | Shader válido en D3D9 que no traduce: se descarta | general (por confirmar) | M | Por confirmar (depende de los fragmentos que enlace D3DX; el log de descartes de Lote A lo dirá) | P3 | `tr:1195-1220` |
| SH-05 (**resuelta**) | Puntos con vertex shader (`D3DPT_POINTLIST` o `D3DFILL_POINT` + VS) y point sprites con pixel shader quedan en respaldo = **descarte** ("el VS traducido solo escribe `[[point_size]]` si usa `oPts`; el PS no lee la coordenada del sprite") | Partículas (chispas, humo, polvo) con shader propio desaparecen. El FFP con point sprites sí funciona | NFSU2 (partículas), ZT2, general (por confirmar) | M | Catálogo: `POINTSIZE_MIN` (155), `POINTSIZE_MAX` (166), `POINTSPRITEENABLE` (156). `PSIZE` solo aparece en el ensamblador D3DX. Partículas con shader: por confirmar | P2 | `bridge:2696-2712`, `3128-3141` |
| SH-06 | `D3DPT_TRIANGLEFAN` con `DrawIndexedPrimitiveUP`/`DrawPrimitiveUP` expande en CPU en cada draw (no hay primitiva Metal) | Solo costo; funciona | general | S | Por confirmar: `DrawPrimitiveUP` 2 sitios del TSV (`0x543a41`, `0x61dfa7`, media) | P3 | `bridge:2791-2810` |
| SH-07 | Draws por `DrawPrimitiveUP`/`DrawIndexedPrimitiveUP` con elementos en `stream > 0` quedan como respaldo ("UP draw on stream > 0") | Draw descartado. D3D9 solo usa el stream 0 en las variantes UP, así que el caso es una declaración inválida; poco probable | general (por confirmar) | S | No encontrado (las variantes UP son 2 sitios) | P3 | `bridge:2766`, `2774` |
| SH-08 (**resuelta**) | `D3DDECLTYPE_UDEC3` (13) y `D3DDECLTYPE_DEC3N` (14) no tienen formato Metal (`GpuFormatFromDecl` los devuelve `Invalid`) y la caps `DeclTypes = 0x3FF` los **anuncia** | Geometría con normales/tangentes comprimidas 10-10-10 se **descarta** ("vertex element type"); caps inflado | general | S | No encontrado: ningún rastro de UDEC3/DEC3N; solo `hasUByte4VertexType` (`0x12cf844`). Lote A ya recortó `DeclTypes` a 0x33F | P3 | `bridge:2027-2046`, `2426`, `2444`; `shims:1119` (`0x3FF` incluye `0x40`+`0x80`) |
| SH-09 (**resuelta**) | Shaders de tamaño/tipo no cubierto por el modelo de versiones: solo `vs_1_1`, `vs_2_0`, `vs_2_x`, `vs_3_0`, `ps_1_1`..`ps_1_4`, `ps_2_0`, `ps_2_x`, `ps_3_0`; el resto (`ps_2_a`/`ps_2_b` se mapean a `2_x`; `vs_1_0`) devuelve "unsupported shader model" | Un `ps_2_b` se acepta como `2_x`; solo `vs_1_0` o tokens raros fallan. **Por confirmar** `ps_2_a`/`ps_2_b` con límites de instrucciones | general | S | **Sí:** del vs_1_1 al vs_3_0 y del ps_1_1 al ps_3_0 por el ensamblador D3DX (`vs_1_0`/`ps_1_0` se suben a 1_1: `0xd9d214`). Además el motor lleva dos shaders propios: un vs_1_1 (`0x681844`) y un ps_1_1 con `tex t0..t3` + `dp3` + `mad` (`0xb31911`) | P2 | `tr:1029-1035` |

## 6. Pipeline fijo (FFP)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| FFP-01 (**parcial**) | ~~**Cubemap y volumen en un stage fijo**~~ **Cubo hecho (2026-12-01):** un cubo en un stage FFP se muestrea como cubo con el `.xyz` del texcoord (texgen `TCI_CAMERASPACEREFLECTIONVECTOR`/`NORMAL`/`POSITION` o set de 3 componentes; `basic.metal` liga el cubo del stage n en `texture(8+n)`). Queda: volumen en stage fijo (sigue blanco y cuenta como `non2d_tex`) | Reflejos de entorno por cubemap sin shader salían blancos | Sims 2 (la corrida de Riverblossom Hills cuenta `non2d_tex` 3–15 draws por cuadro en el barrio; el material tiene pases `fixedFunction` con `fromReflectionVector`, cadena `0x12d01b0`) | M | Sí: `envcube` (`0x12428a0`), `skymap-generic-day-highres-envcube` (`0x123ba7c`, `0xaa5490`) | P1 | `bridge` `GpuDraw` (stages), `metal_backend.mm` (`kFfCubeTextureBase`), `basic.metal` `ff_fragment_impl`; prueba `texfmt` en `test_d3d9_bridge.cpp` |
| FFP-02 | `D3DTOP_PREMODULATE` devuelve `Arg1` (no la lectura exacta de "modular con el siguiente stage") y los modos de bump dependen de la textura bump de 3 formatos | Efecto poco usado, entra en `PREMODULATE`; los demás `D3DTOP_*` están cubiertos | general | S | Por confirmar | P3 | `src/render_core/shaders/basic.metal:439-444` |
| FFP-03 | `MaxActiveLights = 8` y `MaxUserClipPlanes = 6` se cumplen, pero las luces 9+ activas se recortan por índice (`kGpuMaxLights`) sin aviso | Escena con más de 8 luces activas muestra solo las 8 de menor índice (igual a D3D9 en hardware real; sin log) | general | S | Sí: el motor valida "require %d lights of type %s" (`0xf3be90`) | P3 | `bridge:2579-2588` |

## 7. Queries

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| Q-01 | Solo cuenta un `OCCLUSION` a la vez (un `BeginQuery` termina el activo); los draws que caen a CPU o se descartan no suman | Varias consultas de oclusión intercaladas (lens flares, culling por consulta) devuelven recuentos incompletos o 0 | general (por confirmar) | M | Event query sí (`CreateQuery(8)` `0x6a68d8`, tolera `NOTAVAILABLE`). Oclusión: no encontrado | P3 | `rc:445-447` (comentario de `MetalBackend` Queries), `bridge:1153-1162` |
| Q-02 | `D3DQUERYTYPE_TIMESTAMP`, `TIMESTAMPDISJOINT`, `TIMESTAMPFREQ` devuelven valores inventados (`frames * 16666667`, frecuencia fija 1 GHz); no hay medición real | Perfiladores internos o escalado dinámico por tiempo de GPU reciben datos falsos; sin romper nada | general | M | No encontrado (sin `TIMESTAMP*`) | P3 | `bridge:1124-1131`, `1178-1189` |
| Q-03 (**resuelta**) | `VCACHE` (4), `RESOURCEMANAGER` (5), `VERTEXSTATS` (6), `BANDWIDTHTIMINGS`, `PIXELTIMINGS`, etc. devuelven `D3DERR_NOTAVAILABLE` | Coincide con la mayoría de los drivers reales; Wine contesta `VCACHE`. **Por confirmar** que D3DX (`OptimizeMesh`) lo necesite | general | S | **Sí (alta):** D3DX pide `CreateQuery(D3DQUERYTYPE_VCACHE=4)`, `Issue(END)`, `GetData(16 bytes, FLUSH)` en `0xd78028` y `0xd78c75`; si falla (`jl`) sigue sin él, así que `NOTAVAILABLE` es tolerado | P3 | `bridge:3899-3905` |

## 8. Presentación y swap chain

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| PRES-01 (**resuelta**) | `Reset` y `CreateDevice` no leen `Windowed` (pp[8]), `BackBufferCount` (pp[3]), `SwapEffect` (pp[6]), `hDeviceWindow` (pp[7]), `Flags` (pp[11]: `LOCKABLE_BACKBUFFER`, `DISCARD_DEPTHSTENCIL`) ni `FullScreen_RefreshRateInHz`; solo se imprime `windowed=` | El cambio ventana <-> pantalla completa desde las opciones del juego no cambia nada en el puente (si la ventana host lo gestiona otro módulo, **por confirmar** cuál); `BackBufferCount > 1` no crea más buffers | Sims 2 (opciones de pantalla), todos | M | **Sí, parcial.** Bucle sobre `BackBufferCount` (`GetBackBuffer` x N en `0x6a6788`; `Clear` `0xff404080` + `Present` N+1 veces tras `Reset`, `0x6a6c06`/`0x6a6c1e`), `substituteFlipForDiscardSwapEffect` (`0x6b316f`), `vsync`/`deviceVsynch`. No se halló un `CreateDevice`/`Reset` crudo (los 15 y 72 del TSV son objetos del juego): campos de `D3DPRESENT_PARAMETERS`: **por confirmar** con el log de `Reset` | P1 | `bridge:3233-3278` (log en `3277`), `shims:1392-1405` |
| PRES-02 | `Present` ignora `pSourceRect`, `pDestRect`, `hDestWindowOverride`, `pDirtyRegion` y `dwFlags` (`D3DPRESENT_DONOTWAIT` -> `D3DERR_WASSTILLDRAWING`); siempre presenta todo el back buffer | Presentación parcial (ventana con rects, vista previa en otra ventana) sale completa y escalada | general | S | `Present(NULL,NULL,NULL,NULL)` en `0x6a6c1e`; el wrapper `0x6aa0d0` reenvía 4 argumentos (llamadores con rects: por confirmar) | P3 | `bridge:3279`, swap chain `1458` |
| PRES-03 (**resuelta**) | `CreateAdditionalSwapChain` devuelve el swap chain 0 existente (sin back buffer propio); `GetBackBuffer(iBackBuffer, ...)` devuelve el mismo para cualquier índice; `GetNumberOfSwapChains` fija en 1 | Varias ventanas de render (editores internos) comparten un solo buffer | general | L | Sí: `GetBackBuffer(0, i)` en bucle (`0x6a6788`) y wrapper de `GetSwapChain` (`0x6a8170`); recibe el mismo surface N veces (inofensivo). `CreateAdditionalSwapChain`: por confirmar | P3 | `bridge:3226`, `3234`, `3281-3283`, `1455-1470` |
| PRES-04 | `GetFrontBufferData` es una copia del back buffer actual (desviación documentada), no hay front buffer real | Capturas tomadas antes de `Present` ven el cuadro en curso en vez del último mostrado | general | S | Sí: wrapper de `GetFrontBufferData(0, surf)` (`0x6aa100`) | P3 | `bridge:1339-1395` (`FrontBufferData`, comentario de desviación) |
| PRES-05 (**parcial**) | `SetCursorPosition` no mueve el cursor (el puntero de macOS sigue al ratón); `SetDialogBoxMode` solo responde `OK` | Juegos que reposicionan el cursor por código (modos tipo mira) no lo logran. **Por confirmar** | general | S | Sí: wrapper de `SetCursorPosition` (`0x6baeb0`); 51 sitios del TSV (ruido) | P3 | `bridge:3219`, `3288` |

## 9. Caps y `IDirect3D9`

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Sims 2 lo usa | Pri. | Evidencia |
|---|---|---|---|---|---|---|---|
| CAP-01 | `D3DCAPS9.DeclTypes = 0x3FF` anuncia `UDEC3` y `DEC3N` que no se dibujan (ver SH-08) y `PrimitiveMiscCaps` anuncia `PERSTAGECONSTANT` que no se cumple (ver ST-04) | Caps inflados: el juego elige una ruta que luego falla | general | S | Hecho en Lote A (`DeclTypes` 0x33F, sin `PERSTAGECONSTANT`) | P3 | `shims:1064`, `1119` |
| CAP-02 | `MaxTextureWidth/Height = 4096` está fijo en el `IDirect3D9` base (Metal acepta 16384); `MaxVertexBlendMatrices = 4`, `MaxPixelShaderValue = 65504` | Un juego que pide texturas de 8192 las recorta. En 2004–2008 casi ninguno pasa de 4096; fidelidad con una tarjeta de la época | general | S | Por confirmar (`GetDeviceCaps` 126 + 44 sitios del TSV, argumentos `?`) | P3 | `dev9:39-46` |
| CAP-03 | `GetAdapterIdentifier` devuelve siempre "NVIDIA GeForce 8800 GT (MackyCore Metal)" (`VendorId 0x10DE`) | El juego ve una GPU de 2007; los `Video Cards.sgr` de Sims 2 mapean por `VendorId`/`DeviceId` (ya contemplado). Si un juego elige ruta por driver/fecha, **por confirmar** | Sims 2 | S | Sí: el motor lee `GetAdapterIdentifier` (TSV 164, ruido) y decide por claves de caps (`hasProgrammableVPHW`, `numSimultaneousRTs`, `maxPixelProgramVersion*`) | P3 | `dev9:329-345` |

---

## Conteo por prioridad

Brechas listadas: **59** (P1: **2**, P2: **6**, P3: **51**). Cambiaron de prioridad **13**: una P1 -> P3, diez P2 -> P3 y dos P3 -> P2.

- **P1:** SH-01 (el motor valida shaders con `ValidateDevice` + un draw de prueba y nosotros siempre contestamos OK), PRES-01 (`Reset`/`CreateDevice`: ventana, `SwapEffect`, `BackBufferCount`; el motor sí los maneja, falta confirmar qué valores pasa).
- **P2:** DEV-06, DEV-07 (sube de P3: `ProcessVertices` de validación), DEV-11 (el motor alterna `SetSoftwareVertexProcessing`), FMT-01 (MSAA, opción de menú), SH-05, SH-09 (sube de P3: ps_1_1 y vs_1_1 propios del motor).
- **Bajan a P3 por ya estar hechas:** DEV-01, DEV-02, DEV-03 (Lote B), FMT-06 y CAP-01 (Lote A), SH-02 (Lote A resolvió las entradas).
- **Bajan a P3 por no encontrarse en el exe:** RES-01 (sin `ID3DXFont`), FMT-02 (sin HDR), SH-08 (sin UDEC3/DEC3N), ST-04 (`D3DTA_CONSTANT` solo en catálogo y caps honestas), FFP-01 (cubemaps con shader, no en stage fijo), PRES-02 (`Present` sin rects).
- **P3:** el resto.
- Con "por confirmar" en la columna *Sims 2 lo usa*: DEV-04 (parcial), DEV-05, DEV-10, RES-02, RES-03, RES-08, FMT-03, FMT-04, FMT-07, ST-01, ST-02, ST-03, ST-04, ST-05, ST-07, SH-02, SH-04, SH-05, SH-06, FFP-01, FFP-02, PRES-01 (parcial), PRES-02, PRES-03 (parcial), CAP-02. La forma de cerrarlos es una corrida con `MACKY_TRACE_DRAWS` y el volcado de estados (tabla de 89 render states del motor, ver más abajo).

## Lotes propuestos

A y B ya están en `main` (Kanban: Lote A descartes y caps honestas; Lote B copias de surface en GPU, `18dcb30`). Para *The Sims 2* las copias de surface solo las usa D3DX estático (`0xdd44d6`, `0xdd425b`), así que B no era el cuello que se pensaba. Lo que Sims 2 necesita primero es que **el motor pueda elegir bien sus rutas**: valida cada shader y consulta caps y cadena de presentación antes de dibujar.

1. **Lote C, validación del motor y device (SH-01 seguimiento, DEV-07, DEV-11, PRES-01, DEV-06). P1/P2, esfuerzo M.**
   - SH-01: que `ValidateDevice` y el draw de prueba (`DrawPrimitive` 4,0,1 y `DrawIndexedPrimitive` 4,0,0,1,0,1 de `0x6b730a`) devuelvan error cuando el shader enlazado no se tradujo, como lo haría una GPU que no lo soporta. Hoy `s[70]` responde OK siempre (`bridge:4172`) y el draw descartado devuelve `S_OK`. **Decisión para Esteban:** es una desviación del original (D3D9 real contesta lo que dice el driver) pero es la que permite que el motor use su ruta de respaldo; hay que decidirlo antes de implementarla.
   - DEV-07: `ProcessVertices` con VS enlazado (prueba de `0x6b8506`, 1 vértice, `Flags=0x800`) deja de devolver `INVALIDCALL` o falla de forma coherente con SH-01.
   - PRES-01: volcar `D3DPRESENT_PARAMETERS` en `CreateDevice` y `Reset` (el log de `Reset` ya imprime `windowed=`) y una corrida para ver `Windowed`, `SwapEffect`, `BackBufferCount`, `PresentationInterval`; después respetarlos. Sims 2 recorre `BackBufferCount` buffers y hace `Present` N+1 veces tras un `Reset` (`0x6a6c06`).
   - DEV-11: `SetSoftwareVertexProcessing` y los `BehaviorFlags` (MIXED, `FPU_PRESERVE`) coherentes con lo que el motor prueba (`0x6b25ba`); `GetDeviceCaps` tras `SetSoftwareVertexProcessing(TRUE)`.
   - DEV-06: `GetDisplayMode` del device coherente con el escritorio.
2. **Lote D, pendientes de A con uso en Sims 2 (SH-09, FMT-01, SH-05). P2, esfuerzo M-L.** Primero SH-09: una prueba que traduzca los dos shaders incrustados del motor (vs_1_1 `0x681844`, ps_1_1 con `tex t0..t3` `0xb31911`); luego FMT-01 (MSAA con resolve: Sims 2 ofrece la opción y consulta `enumerateMultisampleLevels`); SH-05 (puntos con VS) queda al final porque en Sims 2 solo hay catálogo, no uso confirmado. SH-08 se difiere a P3 (nadie lo pide).
3. **Lote E, estados de catálogo por confirmar con una corrida y casos raros (ST-02, ST-05, ST-07, ST-01, ST-04, RES-06, FFP-01 y los P3 restantes).** No se implementan a ciegas: primero volcar qué render states y TSS fija Sims 2 en una sesión (`WRAP`, `CLIPPING`, `DEPTHBIAS`/`SLOPESCALEDEPTHBIAS`, `SHADEMODE`, `D3DTSS_CONSTANT`) y actuar solo sobre los que salgan con valores no triviales. `D3DRS_CLIPPING` (136) es el único que el juego fija con literal (`0x6b54b6`), así que va primero.
   Después, y solo cuando el `analisis.md` de un juego lo pida, el contrato COM y los casos raros (P3: RES-02, RES-03, RES-05, DEV-08..10, FMT-03..05, FMT-07..09, ST-03, ST-06, ST-08, SH-03, SH-04, SH-06..08, Q-01..Q-03, PRES-02..05, CAP-02, CAP-03). Para Sims 2 ninguno tiene evidencia de uso.

Los lotes de los otros tres juegos (NFSU2, ZT2, PoP) no cambian por este cruce: no hay `analisis.md` suyo.

## Hallazgos de uso de Sims 2

Fuente: `Sims2EP9.exe` (rld-s2mg), direcciones virtuales; todo se leyó en el descompilado/desensamblado, sin código copiado.

- **Capa propia del juego sobre D3D9.** El motor envuelve el device en `GZGraphic4*DX` (cadenas `.\Win32\source\GZGraphic4DeviceStateDX.cpp` etc.) en `0x6a1000`..`0x6c2000`. Un wrapper por método (`Present` `0x6aa0d0`, `GetFrontBufferData` `0x6aa100`, `GetBackBuffer` `0x6aa120`, `GetRasterStatus` `0x6aa150`, `GetDisplayMode` `0x6aa170`, `GetSwapChain` `0x6a8170`, `TestCooperativeLevel` `0x6bb590`, `SetCursorPosition` `0x6baeb0`). Por eso el TSV muestra pocos sitios de `SetTexture`, `SetRenderState`, etc.
- **Catálogo de estados del motor, completo y recuperable.** Tablas en `.data` leídas del exe: **89 render states** (`0x13feba8`: 7, 8, 9, 14, 15, 16, 19, 20, 22..25, 27..29, 34..38, 48, 52..60, 128..135, 137, 140..143, 145..148, 152, 155, 156, 161..163, 166, 168, 171..173, 175, 178..195, 198..209), **18 texture stage states** (`0x13fefd8`: 1..11, 22, 23, 24, 26, 27, 28 y 32 = `D3DTSS_CONSTANT`) y **13 sampler states** (`0x13ff0b0`: 1..13). Es lo que el motor *puede* fijar, no lo que fija. No incluye `D3DRS_SCISSORTESTENABLE` (174) ni `CLIPPING` (136), que el juego fija aparte con literales (`0x6b5bc3`, `0x6b54b6`). Bucle de 8 stages (`0x6b5820`).
- **Validación de shaders por dibujo.** `0x6b730a`: `ValidateDevice` y luego `DrawPrimitive(TRIANGLELIST,0,1)` o `DrawIndexedPrimitive(4,0,0,1,0,1)`, con mensaje "Shader validation"; antes comprueba `D3DUSAGE_SOFTWAREPROCESSING` (bit 0x10) de VB/IB con `GetDesc`. `0x6b8370`: la variante con `ProcessVertices` de un vértice. La clave `skipValidateDevice` (`0x6b2f9d`) la apaga.
- **Shaders y D3DX estático.** D3DX 5.04.00.2904 (ensamblador `0x127254c`, linker `0x126c9f4`, desensamblador `0x126bf58`); el motor enlaza fragmentos y arma shaders en ejecución. Dos shaders propios incrustados: vs_1_1 (`0x681844`) y ps_1_1 (`0xb31911`).
- **Caps que el motor consulta (claves, `0x12cf830`..`0x12cf928`):** `hasCubeMapSupport`, `hasUByte4VertexType`, `hasProgrammableVPHW`, `hasFixedFunctionVPHW`, `maxSimultaneousTextures`, `numSimultaneousRTs`, `maxPixelProgramVersion{Major,Minor}`, `maxVertexProgramVersion{Major,Minor}HW`. Es decir, las caps que anunciamos deciden qué ruta de shader usa.
- **Presentación.** Tras `Reset` (`0x6a6739`) el juego recrea recursos, hace `CreateQuery(EVENT=8)` tolerando `D3DERR_NOTAVAILABLE` (`0x6a68d8`), `CreateRenderTarget` de 16x16 y `CreateTexture` DXT1 de 8x8 (`createNVidiaWorkaroundTexture`, `0x6a69b8`), y limpia con `0xff404080` y presenta N+1 veces. Claves: `substituteFlipForDiscardSwapEffect` (`0x6b316f`), `windowedModeFormatConversionOK` (`0x6b31d2`), `enumerateMultisampleLevels` (`0x6b324e`), `disableVSyncSupport`, `deviceVsynch`, `forceSoftwareVP`.
- **Lo que el exe no tiene.** Sin `ID3DXFont`, sin formatos flotantes ni HDR (solo RT para sombras), sin `UDEC3`/`DEC3N`, sin parches, sin `D3DQUERYTYPE_TIMESTAMP`, sin `GetRenderTargetData` ni `ColorFill` propios (los del TSV son objetos del juego). `Direct3DCreate9` se carga por `GetProcAddress` (`0x13b9ae2`).
- **Sin respuesta todavía.** No encontré un `CreateDevice` ni un `Reset` crudos (los 15 y 72 del TSV son falsos positivos o van por una clase que el análisis no tipó): los campos de `D3DPRESENT_PARAMETERS` (PRES-01) y los flags de `CreateDevice` (DEV-11) hay que sacarlos de una corrida.

## Métodos que Sims 2 llama y no tenemos o son stub

Solo filas de confianza alta/media del TSV, cruzadas con `bridge` (`src/x86_recomp/x86_d3d9_bridge.cpp`). "Sitios" es la cota del TSV (con ruido); "Verificado" marca lo que leí en la función.

| Método | Sitios TSV | Verificado en el exe | Estado en `bridge` | Consecuencia |
|---|---|---|---|---|
| `ValidateDevice` | 12 (media) | Sí, `0x6b730a` (con draw de prueba) | **Stub**: `passes=1`, siempre `OK` (`bridge:4172`) | El motor nunca rechaza un shader no traducible (SH-01) |
| `ProcessVertices` | 2 (media) | Sí, `0x6b8506`, `0x6a4929` | Implementado sin VS; con VS `INVALIDCALL` (`bridge:2228`) | Prueba de validación falla (DEV-07) |
| `SetSoftwareVertexProcessing` | 8 (media) | Sí, 9 funciones de la capa DX | Solo guarda el valor (`bridge:4190`); `GetDeviceCaps` no cambia | Las caps no distinguen HW/SW VP (DEV-11) |
| `TestCooperativeLevel` | 318 (media, ruido) | Wrapper `0x6bb590` | **Stub**: siempre `D3D_OK` (`bridge:3556`) | Ruta de pérdida de device inalcanzable (DEV-05, por diseño) |
| `GetBackBuffer` con `iBackBuffer > 0` | 4 (media) | Sí, bucle `0x6a6788` | Devuelve siempre el mismo surface (`bridge:3666`) | Inofensivo con 1 buffer; con `BackBufferCount > 1` no hay buffers distintos (PRES-01/03) |
| `GetSwapChain` / `CreateAdditionalSwapChain` | 27 / 27 (media) | Wrapper `GetSwapChain` `0x6a8170` | Ambos devuelven la cadena 0 (`bridge:3612`) | Cadenas adicionales sin buffer propio (PRES-03) |
| `GetFrontBufferData` | 9 (media) | Wrapper `0x6aa100` | Copia del back buffer (desviación documentada) | Captura ve el cuadro en curso (PRES-04) |
| `SetCursorPosition` | 51 (media, ruido) | Wrapper `0x6baeb0` | **No-op** (`bridge:3605`), por diseño: el puntero de macOS sigue al ratón | Juegos que reposicionan el cursor (PRES-05) |
| `CreateQuery(VCACHE)` | 4 (media) + `Issue`/`GetData` (alta) | Sí, D3DX `0xd78028`, `0xd78c75` | `NOTAVAILABLE` (`bridge:3899`) | D3DX lo tolera y sigue (Q-03) |
| `SetDialogBoxMode` | 92 (media, ruido) | No verificado | **Stub** `OK` (`bridge:3674`) | Ninguna conocida |
| `SetPaletteEntries` / `GetPaletteEntries` / `SetCurrentTexturePalette` | 20 / 7 / 3 (media) | No verificado | **Stub** / guarda índice (`bridge:4173`..`4181`) | Sin `A8P8` en caps; sin efecto conocido (DEV-10) |
| `SetNPatchMode` / `GetNPatchMode` | 6 / 6 (media) | No verificado | Solo guarda (`bridge:4192`) | Sin teselado; caps lo declaran apagado (DEV-08) |
| `SetClipStatus` | 5 (media) | No verificado | Solo guarda (`bridge:4126`) | `ClipUnion` siempre 0 (DEV-10) |
| `EvictManagedResources` | 331 (media, ruido) | No verificado | **Stub** `OK` (`bridge:3565`) | Ninguna (Metal no pierde recursos) |

Ya cubiertos y que Sims 2 sí llama: `UpdateSurface` y `StretchRect` (D3DX, `0xdd425b`, `0xdd44d6`; Lote B), `CreateQuery(EVENT)` (`0x6a68d8`), `GetRasterStatus` (wrapper `0x6aa150`), `SetScissorRect` (`0x6b5756`) y `SetIndices`/`SetPixelShader`/`SetVertexShader`/`SetTextureStageState`/`SetSamplerState` de la capa DX.

---

## Notas de método y límites

- No se ejecutó nada: todo sale de leer el código. Las filas marcadas "por confirmar" necesitan una corrida del juego con `MACKY_TRACE_DRAWS` y el log `[x86 D3D9 fallbacks]` para saberlo.
- Los comportamientos de Wine y DXVK se citan de memoria; donde se duda se escribió "por confirmar".
- Las reglas de [AGENTS.md](../AGENTS.md) mandan: ante un comportamiento dudoso, la autoridad es el ejecutable original (Sims 2 en `analisis.md`), después los datos del juego, el manual y por último Wine/DXVK. Ninguna fila de este documento justifica por sí sola un valor inventado.
- Cruce con `Sims2EP9.exe` (2026-11-30): el TSV de llamadas D3D9 tipa punteros por offset de campo, así que muchos "sitios" son métodos de clases COM del propio juego con el mismo offset. Solo cuenta como "Sí" lo verificado en la función; el resto queda como cota o "por confirmar". Las direcciones `0x…` son evidencia para reabrir el caso en Ghidra, no código del juego.
