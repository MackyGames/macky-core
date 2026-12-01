# Brechas de Direct3D 9 en `macky-core`

Inventario de lo que falta en nuestra implementación de D3D9 (puente `x86_d3d9_bridge.cpp` + `MetalBackend` + traductor de shaders) para la fidelidad de *The Sims 2* (primero), *NFS Underground 2*, *Zoo Tycoon 2* y *Prince of Persia*. Sirve para pasar los lotes al [KANBAN.md](../KANBAN.md); este documento no cambia código.

## Cómo leerlo

- **Fuentes:** código leído en esta rama (sin ejecutar nada), `KANBAN.md` (Lotes 1–13, FFP restante, IR) y [sintomas.md](sintomas.md) para no repetir lo resuelto; comportamiento de referencia: documentación de D3D9 de MSDN y, como comparación, Wine (`wined3d`) y DXVK (`d3d9`), de memoria. No se clonó nada.
- **Prioridad:** **P1** = probable que afecte a *The Sims 2* (según [sims2-mac/docs/analisis.md](../../sims2-mac/docs/analisis.md): D3DX9 estático, `ID3DXFragmentLinker`, `vs_1_1`..`vs_3_0` / `ps_2_0`..`ps_3_0`, FFP, render a textura). **P2** = probable en alguno de los otros tres o de impacto visible general. **P3** = raro, solo por completitud o por fidelidad de contrato COM.
- **Esfuerzo:** S (horas, un archivo), M (1–2 días, backend + puente + prueba), L (varios días o toca el diseño).
- **Juego:** el que lo necesitaría si se sabe. "general" = parte del contrato de D3D9 sin un juego identificado. Los planes de `nfsu2-mac`, `zootycoon2-mac` y `pop-trilogy-mac` aún no tienen `analisis.md`, así que para ellos casi todo es "por confirmar".
- **"Por confirmar"** = la brecha existe en el código, pero no sé si el juego llega a ese camino. No se inventó ninguna brecha: cada fila tiene `archivo:línea`.
- **Cómo se manifiesta:** *descarte* = el draw no se dibuja (fuera de cuadros de captura, un draw que cae a respaldo se descarta: `x86_d3d9_bridge.cpp:3145`, solo queda el conteo `dropped=` del log de `[x86 D3D9 fallbacks]`); *silencioso* = devuelve `S_OK` sin hacer el trabajo; *error* = devuelve `D3DERR_*`; *cap* = el valor reportado no coincide con lo implementado.

Rutas abreviadas: `bridge` = `src/x86_recomp/x86_d3d9_bridge.cpp`, `shims` = `src/x86_recomp/x86_shims_dx.cpp`, `rc` = `include/macky/render_core.hpp`, `mb` = `src/render_core/metal_backend.mm`, `tr` = `src/render_core/d3d9_shader_translator.cpp`, `dev9` = `src/render_core/d3d9_device.cpp`.

## Lo que ya está resuelto (no se repite abajo)

FFP completo (8 luces, fog, clip planes, texgen, blending indexado, tweening, `D3DFILL_POINT`/wireframe), 8 stages de textura, MRT de 4 RT + RT flotantes + `A2R10G10B10`, stencil de dos caras, depth bias, instancing (`SetStreamSourceFreq`), cube/volume/autogen mipmaps en GPU, estados de sampler (lod bias, border, sRGB), state blocks reales, queries `EVENT`/`OCCLUSION` reales, `ProcessVertices` FFP, `GetRasterStatus`, `Reset` completo, presupuesto de VRAM, traductor de shaders SM1–3 sobre `macky::ir`, `SetGammaRamp`, `SetCursorProperties`. Pendientes que ya están en el Kanban y no se duplican: exponer `macky::ir` al manifiesto AOT / migrar `TranslateAsm`, hover blanco solo en Metal 4, medición contra CrossOver/Sikarugir, D3D8 sobre el puente.

---

## 1. Device (`IDirect3DDevice9`)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| DEV-01 | `StretchRect`, `ColorFill`, `UpdateSurface`, `GetRenderTargetData` pasan por el espejo de CPU (`SubHost` -> `SyncToCpu` -> `ReadRenderTarget` espera a la GPU) en vez de un blit en GPU | Cada copia entre render targets o hacia un surface es una **espera de GPU**; en post-proceso por cuadro (bloom, blur, copia del back buffer a textura) baja los FPS. Con RT flotante o de 16 bits, `SubHost` no tiene los bytes reales (la lectura convierte a `0xAARRGGBB`) y la copia sale mal o vacía | Sims 2 (por confirmar), NFSU2 y PoP (post-proceso), general | L | P1 | `bridge:1670-1696` (`SubHost`/`SubCommit`), `bridge:1698` (`CopyRect`), `bridge:3365`, `3396`, `3406`, `3434` |
| DEV-02 | `StretchRect` solo hace vecino más cercano y solo escala 32 bits; `D3DTEXF_LINEAR` se ignora; formatos distintos de A8R8G8B8/X8R8G8B8 no se convierten | Reducción/ampliación con bordes dentados donde D3D9 filtra en lineal; con formato no 32 bits devuelve `S_OK` y **no copia** (silencioso). El espejado por rect invertido tampoco se hace | general | M | P2 | `bridge:3406-3432` (`if (!c32) return kOk` en `3421`), `shims:1041-1050` (lo que `CheckDeviceFormatConversion` declara) |
| DEV-03 | Copias con formato distinto no devuelven error: `CopyRect` sale sin hacer nada y el método responde `S_OK`; `UpdateSurface` no valida pools (`SYSTEMMEM` -> `DEFAULT`), `StretchRect` no valida combinaciones prohibidas (depth, mismo surface con rects que se solapan, `Lockable`) | Un juego que depende de `D3DERR_INVALIDCALL` para elegir otra ruta nunca la recibe; el fallo se ve como imagen vacía | general | S | P3 | `bridge:1698-1701`, `3365-3375`, `3406-3412` |
| DEV-04 | `Clear` recorta al viewport pero ignora `D3DRS_SCISSORTESTENABLE` | Con scissor activo, `Clear` pinta fuera del rectángulo (Wine intersecta con el scissor). **Por confirmar** si D3D9 nativo lo hace en el hardware de la época | general | S | P3 | `bridge:3054-3081` (`ClearRects`, solo viewport) |
| DEV-05 | `TestCooperativeLevel` siempre `D3D_OK`: nunca `D3DERR_DEVICELOST` / `D3DERR_DEVICENOTRESET`; `Reset` no comprueba objetos `D3DPOOL_DEFAULT` vivos | Los juegos que perderían el device al hacer Cmd-Tab / suspender pantalla no ejercitan su ruta de recuperación (por diseño: Metal no pierde recursos). Un `Reset` con DEFAULT vivos no da `INVALIDCALL` | general | S | P3 | `bridge:3170`, `3233-3278` |
| DEV-06 | `GetDisplayMode` del device devuelve el tamaño del back buffer y siempre `X8R8G8B8`, no el del escritorio; `IDirect3D9::GetAdapterDisplayMode` sí usa el escritorio | Incoherencia entre las dos llamadas; en ventana un juego que calcula la resolución máxima con `GetDisplayMode` ve el tamaño de su propia ventana | Sims 2 (por confirmar) | S | P2 | `bridge:3191`, `1450-1453` (`WriteDisplayMode`); `shims:1264-1280` |
| DEV-07 | `ProcessVertices` con vertex shader enlazado devuelve `D3DERR_INVALIDCALL`; no calcula iluminación de los colores copiados ni transformaciones/generación de texcoords | Salida de `ProcessVertices` incompleta para quien lo use con luces o `D3DTSS_TEXCOORDINDEX`. **Por confirmar** que algún juego lo llame | general | M | P3 | `bridge:2228`, comentario `2113-2115` |
| DEV-08 | `DrawRectPatch`, `DrawTriPatch` y `DeletePatch` devuelven `S_OK` sin dibujar; `SetNPatchMode` guarda el valor sin teselar; `GetNPatchMode` devuelve un entero en `EAX` (un llamador x87 lee `ST(0)`) | Superficies de parche desaparecen. Las caps no los anuncian (`NPATCHES`/`RTPATCHES` apagados), así que un juego bien escrito no los usa | general | L | P3 | `bridge:3895-3897`, `3699-3701` |
| DEV-09 | Vertex samplers (`D3DVERTEXTEXTURESAMPLER0..3` = 257..260) se mapean sobre los stages 0..3 de pixel (`SetTexture`) y sobre los samplers 12..15 (`SetSamplerState`) | Si un juego liga una textura de vértice **sobrescribe** la textura del stage 0..3. Latente: caps y `CheckDeviceFormat` dicen que no hay vertex texture fetch | general | S | P3 | `bridge:3643-3645`, `3666`, `3671` |
| DEV-10 | `SetClipStatus`/`GetClipStatus` solo guardan el valor; `SetPaletteEntries`/`GetPaletteEntries` no hacen nada; `SetSoftwareVertexProcessing` solo guarda | Coherente con las caps (sin paletas ni `D3DCLIPSTATUS`), pero un juego que lee `ClipUnion` tras un draw ve siempre 0 | general | S | P3 | `bridge:3633-3634` (`s[62]`,`s[63]`), `3680-3697` |
| DEV-11 | `CreateDevice` ignora `BehaviorFlags` (`D3DCREATE_FPU_PRESERVE`, `MULTITHREADED`, `PUREDEVICE`, `SOFTWARE_VERTEXPROCESSING`) | D3D9 nativo pone el x87 en precisión de 24 bits si **no** se pasa `FPU_PRESERVE`; no sé si el ejecutor lo modela. Relevante por el uso intensivo de x87 de Sims 2. **Por confirmar** (toca `x86_hybrid`, no solo el puente) | Sims 2 | M | P2 | `shims:1392-1397` (se guardan en `init.behavior_flags`, sin uso); `sims2-mac/docs/analisis.md` sección 2 |

## 2. Recursos (superficies, texturas, volúmenes, cubos, buffers)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| RES-01 | `IDirect3DSurface9::GetDC` devuelve `D3DERR_INVALIDCALL` (y `ReleaseDC` no hace nada) | Todo texto/dibujo GDI sobre un surface falla. D3DX `ID3DXFont` y algunos *splash/loading* lo usan. **Por confirmar**: Sims 2 importa `CreateDIBSection` pero no sabemos si lo cruza con `GetDC` | Sims 2 (por confirmar) | M | P2 | `bridge:913-914` |
| RES-02 | `SetPrivateData`/`FreePrivateData` no guardan nada y `GetPrivateData` devuelve `D3DERR_NOTFOUND` siempre | Quien guarda un puntero o GUID en un recurso (D3DX lo hace en algunos objetos) no lo recupera | general | S | P3 | `bridge:789-791`, `922-925` |
| RES-03 | `GenerateMipSubLevels` y `SetAutoGenFilterType` no hacen nada; `GetAutoGenFilterType` siempre `D3DTEXF_LINEAR` (el filtro real de `GenerateMipmaps` es fijo) | Texturas **no** `AUTOGENMIPMAP` cuyo juego llama `GenerateMipSubLevels` (RT con mips) se quedan sin niveles inferiores; el filtro pedido se ignora | general | M | P3 | `bridge:970-972` |
| RES-04 | `AddDirtyRect` no hace nada y `UpdateTexture` copia todos los niveles completos (ignora el rect sucio) | Solo costo: sube más bytes de los necesarios en cada actualización de textura grande (lightmaps, atlas) | general | S | P3 | `bridge:1003`, `1034`, `3376-3395` |
| RES-05 | `LockBox` ignora `pBox` (devuelve el inicio del nivel y no el offset de la caja) | Un bloqueo parcial de un volumen escribe en el lugar equivocado | general | S | P3 | `bridge:1081-1092`, `938-950` |
| RES-06 | Render target con cadena de mips (`CreateTexture` con `RENDERTARGET` y `Levels > 1`): solo el nivel 0 se muestrea en sitio; los demás niveles no siguen a la GPU. Tampoco hay RT cubo ni de volumen | Reflejos/sombras que dibujan en niveles > 0 o en caras de cubo salen vacíos. **Por confirmar** que algún juego lo haga (`CheckDeviceFormat` ya rechaza RT cubo/volumen) | general | L | P3 | `bridge:1901-1910` (`GpuTextureFor`, solo `children[0]`), `shims:1002-1007` |
| RES-07 | Formatos de 16 bits, luminancia, `A8`, bump y R8G8B8 se **decodifican en CPU** a BGRA8 en cada cambio de la textura (no hay formato Metal nativo) | Costo de CPU y de ancho de banda en texturas dinámicas de 16 bits (UI, lightmaps). Funciona | general | M | P3 | `bridge:1930-1965` (`decode`), `src/render_core/d3d9_softraster.cpp:87-133` |
| RES-08 | Los buffers dinámicos sin `D3DLOCK_NOOVERWRITE`/`DISCARD` dependen de la heurística `Preserve`; el espejo `host` duplica cada buffer en CPU | Memoria y copias extra en vértices grandes; sin brecha de corrección conocida | general | M | P3 | `bridge:534-620` (`LockSub`/`LockBuffer`) |

## 3. Formatos (`D3DFMT_*`) y `CheckDevice*`

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| FMT-01 | **Sin MSAA**: `CheckDeviceMultiSampleType` solo acepta `D3DMULTISAMPLE_NONE`; `CreateRenderTarget`/`CreateDevice`/`Reset` guardan `MultiSampleType` pero el render es de una muestra, sin resolve | El juego no ofrece suavizado de bordes (Sims 2 tiene la opción) o, si lo pide sin consultar, no se aplica. `StretchRect` MSAA->no MSAA no resuelve | Sims 2 (por confirmar), NFSU2, ZT2 | L | P2 | `shims:1314-1330`, `bridge:3250` (`multisample` solo se copia), `3353-3363`, `rc:405` (`CreateRenderTarget` sin parámetro de muestras) |
| FMT-02 | Texturas flotantes **muestreables con carga desde CPU** (`R16F`, `G16R16F`, `A16B16G16R16F`, `R32F`, `G32R32F`, `A32B32G32R32F`) con `usage` 0: `CheckDeviceFormat` las rechaza y `DecodeTexture` no las decodifica | Ruta HDR por tabla de datos (LUT, gradientes) sale blanca o sin elegir esa ruta. Como RT sí existen (menos `G32R32F`/`A32B32G32R32F`) | general (por confirmar) | M | P2 | `shims:980-988` (`kD3d9TextureFormats`), `src/render_core/d3d9_softraster.cpp:99-133` |
| FMT-03 | **Texturas de profundidad** (`INTZ`, `RAWZ`, `DF16`, `DF24`, `D24X8`/`D16` como textura): `CheckDeviceFormat` las rechaza ("hasta P1.3") | Sombras por mapa de profundidad y efectos de profundidad (SSAO, niebla suave) no se pueden usar. En 2004–2006 era raro; más probable en NFSU2/PoP | NFSU2, PoP (por confirmar) | L | P3 | `shims:975-976`, `1004-1007` |
| FMT-04 | Formatos de display y de superficie no listados: `R8G8B8` (20), `A8R3G3B2` (29), `R3G3B2` (27), `A4L4` (52), `L16` (81), `G16R16` (34), `A16B16G16R16` (36), `A2B10G10R10` (31), `Q8W8V8U8` (63), `V16U16` (64), `A2W10V10U10`, `UYVY`/`YUY2`, `R8G8_B8G8`, `G8R8_G8B8`, `MULTI2_ARGB8`, `A1` | `CheckDeviceFormat` -> `D3DERR_NOTAVAILABLE`; el juego elige otro formato o falla. `GetFormatInfo` ya conoce algunos tamaños, pero sin decodificador/subida | general | M | P3 | `shims:980-988`, `bridge:66-82` |
| FMT-05 | **Bump maps** (`V8U8` 60, `L6V5U5` 61, `X8L8V8U8` 62) tienen decodificador y `D3DTOP_BUMPENVMAP` está en el FFP, pero `CheckDeviceFormat` no los acepta | Un juego que consulta antes de crear no usa el bump; uno que no consulta sí lo usa. Incoherencia de caps | general | S | P3 | `shims:980-988` vs `src/render_core/d3d9_softraster.cpp:117-132` |
| FMT-06 | `D3DUSAGE_QUERY_SRGBREAD` y `QUERY_SRGBWRITE` se rechazan, pero el backend **sí** implementa `D3DSAMP_SRGBTEXTURE` y `D3DRS_SRGBWRITEENABLE` | Un juego que consulta antes de activar sRGB cae a la ruta lineal (colores distintos a una GPU real); uno que no consulta lo usa y funciona | NFSU2, ZT2, PoP (por confirmar) | S | P2 | `shims:1017-1019` (`kUnsupportedUsage`), `bridge:1987`, `2536` |
| FMT-07 | Formatos de profundidad no listados: `D16_LOCKABLE` (70), `D15S1` (73), `D24X4S4` (79), `D32F_LOCKABLE` (82), `D24FS8` (83). Todos los que sí se aceptan se guardan como `Depth32Float_Stencil8`; **no hay profundidad lockable** | Un juego que bloquea el depth buffer (picking por Z, lectura de profundidad) no puede. La precisión de 32 bits difiere de D16/D24 (z-fighting distinto) | general | M | P3 | `shims:988`, `rc:411` (`CreateDepthStencil` solo D32F_S8) |
| FMT-08 | `CheckDeviceType` ignora formatos (siempre `OK` si adaptador 0 y HAL); `GetAdapterModeCount`/`EnumAdapterModes` solo para `X8R8G8B8`/`A8R8G8B8` (0 modos para `R5G6B5`, `X1R5G5B5`, `A2R10G10B10`) | Juegos que enumeran modos de 16 bits no ven ninguno | general | S | P3 | `shims:1238-1295` |
| FMT-09 | `Direct3DCreate9Ex` / `IDirect3D9Ex` / `IDirect3DDevice9Ex` no existen; `RegisterSoftwareDevice` devuelve `INVALIDCALL` | No aplica a los 4 juegos objetivo (son de la era D3D9 puro). Solo por completitud | general | L | P3 | `shims:1196-1201`; no hay registro de `Direct3DCreate9Ex` en `src/x86_recomp` |

## 4. Estados (render, sampler y texture stage)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| ST-01 | `D3DRS_SHADEMODE = D3DSHADE_FLAT` no se aplica (el backend siempre interpola) | Caras planas (depuración, algunas UI o geometría con normales por cara) salen con Gouraud | general | S | P3 | `bridge:1432` (solo el default `GOURAUD`); ningún `RsOr(d, 9, ...)`; `src/render_core/shaders/basic.metal` sin `flat` |
| ST-02 | `D3DRS_WRAP0..7` (128..135) y `WRAP8..15` (198..205) no se leen: no hay envoltura cilíndrica de texcoords | Texturas que cruzan el borde (esferas, cielos, agua cilíndrica) muestran una costura. Pocos juegos lo usan | general | M | P3 | `bridge:2530-2600` (`RefreshDrawCache` no lee 128..135 ni 198..205); `rc:176` (`GpuTexCoordGen` sin campo wrap) |
| ST-03 | `D3DRS_ZENABLE = D3DZB_USEW` (2) se trata como `TRUE`: no hay W-buffer | Para la mayoría solo cambia la precisión; con proyecciones muy lejanas puede cambiar el orden de profundidad | general | S | P3 | `bridge:2554` |
| ST-04 | `D3DTA_CONSTANT` (6) y `D3DTSS_CONSTANT` (32) no se usan: el argumento `CONSTANT` sale **blanco** (`default` de `ff_arg`) | Mezclas por color constante por stage salen mal. **Las caps anuncian `D3DPMISCCAPS_PERSTAGECONSTANT`**, así que un juego puede usarlo | general (por confirmar) | S | P2 | `shims:1064` (`0x000FCEF2` incluye `0x8000`), `src/render_core/shaders/basic.metal:424-435` (`ff_arg` sin caso 6), `rc:162` (`GpuTextureStage` sin `constant`), `bridge:2500-2510` |
| ST-05 | Estados de render sin efecto: `D3DRS_MULTISAMPLEANTIALIAS`/`MULTISAMPLEMASK` (161/162), `ANTIALIASEDLINEENABLE` (176), `DITHERENABLE` (26), `LASTPIXEL` (16), `POSITIONDEGREE`/`NORMALDEGREE` (172/173), `PATCHEDGESTYLE` (163), `ADAPTIVETESS_*` (181–184), `ENABLEADAPTIVETESSELLATION`, `DEBUGMONITORTOKEN` (165), `CLIPPING` (136) solo gobierna los clip planes | Se guardan y se devuelven con `GetRenderState`, pero no cambian el dibujo. `CLIPPING = FALSE` no apaga el recorte del frustum | general | S | P3 | `bridge:3594-3601` (guarda sin interpretar); lista de `RsOr(d, N, ...)` en `bridge:2500-2600`; `2599` |
| ST-06 | `D3DSAMP_ELEMENTINDEX` (12) y `D3DSAMP_DMAPOFFSET` (13) se guardan pero no se usan | Sin efecto; DMAP/N-patches no están en las caps | general | S | P3 | `bridge:1503-1510`, `FillSamplerState` en `bridge:1976-1990` |
| ST-07 | `D3DRS_DEPTHBIAS` se escala por 2^24 siempre, sin mirar el formato del depth buffer | Con un depth de 16 bits el sesgo real queda 256 veces más pequeño que el pedido. **Por confirmar** contra DXVK, que escala según el formato | general | S | P3 | `rc:255` (comentario de `depth_bias`: "scales it by 2^24"), `bridge:2534-2535` |
| ST-08 | Cada texture stage > 7 y `D3DTSS_TEXCOORDINDEX` con índice >= 8 deja la draw como `stage_err` ("texcoord index > 7") | Draw **descartado** (D3D9 también lo considera inválido, pero el nativo no descarta) | general | S | P3 | `bridge:2504`, `2714` |

## 5. Shaders (traductor SM1–3 sobre `macky::ir`)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| SH-01 | Un shader que no se traduce deja el **draw descartado** (no hay reintento ni respaldo). El log lo cuenta como `shader_fail` y `dropped`, pero no dice qué instrucción falló en el resumen por cuadro | Objetos sin dibujar. Sims 2 enlaza fragmentos de `vs_1_1`..`vs_3_0` / `ps_2_0`..`ps_3_0` en ejecución (`ID3DXFragmentLinker`), así que el conjunto de combinaciones es amplio y desconocido. Hay que medir cuántas fallan | Sims 2 (la mayor incertidumbre), todos | M | P1 | `bridge:2458-2470`, `3139-3146`, `2812-2819` (`ClassifyFallback`), `tr:632-634` (`Fail`) |
| SH-02 | Direccionamiento relativo solo en registros de constantes: `v[a0.x+n]` sobre **entradas** (vs_3_0) y relativo en destino fallan | Un vs_3_0 con entrada indexada (animación con arreglos de entradas) no traduce | general (por confirmar) | M | P2 | `tr:642`, `742` |
| SH-03 | **Vertex texture fetch**: `texld`/`texldl` en vertex shader falla ("vertex texture fetch") y las caps/`CheckDeviceFormat` dicen que no hay VTF | Displacement de vértices (agua, terreno) por textura no funciona; hoy lo evita el juego si consulta las caps (`VertexTextureFilterCaps = 0`) | general (por confirmar) | L | P3 | `tr:879`, `shims:1131`, `1017-1019` |
| SH-04 | Restricciones de salida de vs_3_0: más de 12 registros de salida, semántica declarada dos veces o uso no soportado (`oTexcoord` > 7 sin mapa, etc.) hacen `Fail`; entradas >= 16 | Shader válido en D3D9 que no traduce: se descarta | general (por confirmar) | M | P3 | `tr:1195-1220` |
| SH-05 | Puntos con vertex shader (`D3DPT_POINTLIST` o `D3DFILL_POINT` + VS) y point sprites con pixel shader quedan en respaldo = **descarte** ("el VS traducido solo escribe `[[point_size]]` si usa `oPts`; el PS no lee la coordenada del sprite") | Partículas (chispas, humo, polvo) con shader propio desaparecen. El FFP con point sprites sí funciona | NFSU2 (partículas), ZT2, general (por confirmar) | M | P2 | `bridge:2696-2712`, `3128-3141` |
| SH-06 | `D3DPT_TRIANGLEFAN` con `DrawIndexedPrimitiveUP`/`DrawPrimitiveUP` expande en CPU en cada draw (no hay primitiva Metal) | Solo costo; funciona | general | S | P3 | `bridge:2791-2810` |
| SH-07 | Draws por `DrawPrimitiveUP`/`DrawIndexedPrimitiveUP` con elementos en `stream > 0` quedan como respaldo ("UP draw on stream > 0") | Draw descartado. D3D9 solo usa el stream 0 en las variantes UP, así que el caso es una declaración inválida; poco probable | general (por confirmar) | S | P3 | `bridge:2766`, `2774` |
| SH-08 | `D3DDECLTYPE_UDEC3` (13) y `D3DDECLTYPE_DEC3N` (14) no tienen formato Metal (`GpuFormatFromDecl` los devuelve `Invalid`) y la caps `DeclTypes = 0x3FF` los **anuncia** | Geometría con normales/tangentes comprimidas 10-10-10 se **descarta** ("vertex element type"); caps inflado | general | S | P2 | `bridge:2027-2046`, `2426`, `2444`; `shims:1119` (`0x3FF` incluye `0x40`+`0x80`) |
| SH-09 | Shaders de tamaño/tipo no cubierto por el modelo de versiones: solo `vs_1_1`, `vs_2_0`, `vs_2_x`, `vs_3_0`, `ps_1_1`..`ps_1_4`, `ps_2_0`, `ps_2_x`, `ps_3_0`; el resto (`ps_2_a`/`ps_2_b` se mapean a `2_x`; `vs_1_0`) devuelve "unsupported shader model" | Un `ps_2_b` se acepta como `2_x`; solo `vs_1_0` o tokens raros fallan. **Por confirmar** `ps_2_a`/`ps_2_b` con límites de instrucciones | general | S | P3 | `tr:1029-1035` |

## 6. Pipeline fijo (FFP)

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| FFP-01 | **Cubemap y volumen en un stage fijo**: el stage solo muestrea 2D; una textura cubo/volumen ligada a un stage FFP muestrea blanco (cuenta como `non2d_tex` en el log) y no hay `TCI_CAMERASPACEREFLECTIONVECTOR` hacia cubo | Reflejos de entorno por cubemap sin shader (autos, agua, cristales con FFP) salen blancos | NFSU2 (autos), ZT2, Sims 2 (por confirmar) | M | P2 | `bridge:2821-2832` (comentario: "cube texgen is pending"), `2867`; `rc:167` (`GpuTextureStage::texture`: "2D only") |
| FFP-02 | `D3DTOP_PREMODULATE` devuelve `Arg1` (no la lectura exacta de "modular con el siguiente stage") y los modos de bump dependen de la textura bump de 3 formatos | Efecto poco usado, entra en `PREMODULATE`; los demás `D3DTOP_*` están cubiertos | general | S | P3 | `src/render_core/shaders/basic.metal:439-444` |
| FFP-03 | `MaxActiveLights = 8` y `MaxUserClipPlanes = 6` se cumplen, pero las luces 9+ activas se recortan por índice (`kGpuMaxLights`) sin aviso | Escena con más de 8 luces activas muestra solo las 8 de menor índice (igual a D3D9 en hardware real; sin log) | general | S | P3 | `bridge:2579-2588` |

## 7. Queries

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| Q-01 | Solo cuenta un `OCCLUSION` a la vez (un `BeginQuery` termina el activo); los draws que caen a CPU o se descartan no suman | Varias consultas de oclusión intercaladas (lens flares, culling por consulta) devuelven recuentos incompletos o 0 | general (por confirmar) | M | P3 | `rc:445-447` (comentario de `MetalBackend` Queries), `bridge:1153-1162` |
| Q-02 | `D3DQUERYTYPE_TIMESTAMP`, `TIMESTAMPDISJOINT`, `TIMESTAMPFREQ` devuelven valores inventados (`frames * 16666667`, frecuencia fija 1 GHz); no hay medición real | Perfiladores internos o escalado dinámico por tiempo de GPU reciben datos falsos; sin romper nada | general | M | P3 | `bridge:1124-1131`, `1178-1189` |
| Q-03 | `VCACHE` (4), `RESOURCEMANAGER` (5), `VERTEXSTATS` (6), `BANDWIDTHTIMINGS`, `PIXELTIMINGS`, etc. devuelven `D3DERR_NOTAVAILABLE` | Coincide con la mayoría de los drivers reales; Wine contesta `VCACHE`. **Por confirmar** que D3DX (`OptimizeMesh`) lo necesite | general | S | P3 | `bridge:3899-3905` |

## 8. Presentación y swap chain

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| PRES-01 | `Reset` y `CreateDevice` no leen `Windowed` (pp[8]), `BackBufferCount` (pp[3]), `SwapEffect` (pp[6]), `hDeviceWindow` (pp[7]), `Flags` (pp[11]: `LOCKABLE_BACKBUFFER`, `DISCARD_DEPTHSTENCIL`) ni `FullScreen_RefreshRateInHz`; solo se imprime `windowed=` | El cambio ventana <-> pantalla completa desde las opciones del juego no cambia nada en el puente (si la ventana host lo gestiona otro módulo, **por confirmar** cuál); `BackBufferCount > 1` no crea más buffers | Sims 2 (opciones de pantalla), todos | M | P1 | `bridge:3233-3278` (log en `3277`), `shims:1392-1405` |
| PRES-02 | `Present` ignora `pSourceRect`, `pDestRect`, `hDestWindowOverride`, `pDirtyRegion` y `dwFlags` (`D3DPRESENT_DONOTWAIT` -> `D3DERR_WASSTILLDRAWING`); siempre presenta todo el back buffer | Presentación parcial (ventana con rects, vista previa en otra ventana) sale completa y escalada | general | S | P2 | `bridge:3279`, swap chain `1458` |
| PRES-03 | `CreateAdditionalSwapChain` devuelve el swap chain 0 existente (sin back buffer propio); `GetBackBuffer(iBackBuffer, ...)` devuelve el mismo para cualquier índice; `GetNumberOfSwapChains` fija en 1 | Varias ventanas de render (editores internos) comparten un solo buffer | general | L | P3 | `bridge:3226`, `3234`, `3281-3283`, `1455-1470` |
| PRES-04 | `GetFrontBufferData` es una copia del back buffer actual (desviación documentada), no hay front buffer real | Capturas tomadas antes de `Present` ven el cuadro en curso en vez del último mostrado | general | S | P3 | `bridge:1339-1395` (`FrontBufferData`, comentario de desviación) |
| PRES-05 | `SetCursorPosition` no mueve el cursor (el puntero de macOS sigue al ratón); `SetDialogBoxMode` solo responde `OK` | Juegos que reposicionan el cursor por código (modos tipo mira) no lo logran. **Por confirmar** | general | S | P3 | `bridge:3219`, `3288` |

## 9. Caps y `IDirect3D9`

| ID | Qué falta | Cómo se manifiesta | Juego | Esf. | Pri. | Evidencia |
|---|---|---|---|---|---|---|
| CAP-01 | `D3DCAPS9.DeclTypes = 0x3FF` anuncia `UDEC3` y `DEC3N` que no se dibujan (ver SH-08) y `PrimitiveMiscCaps` anuncia `PERSTAGECONSTANT` que no se cumple (ver ST-04) | Caps inflados: el juego elige una ruta que luego falla | general | S | P2 | `shims:1064`, `1119` |
| CAP-02 | `MaxTextureWidth/Height = 4096` está fijo en el `IDirect3D9` base (Metal acepta 16384); `MaxVertexBlendMatrices = 4`, `MaxPixelShaderValue = 65504` | Un juego que pide texturas de 8192 las recorta. En 2004–2008 casi ninguno pasa de 4096; fidelidad con una tarjeta de la época | general | S | P3 | `dev9:39-46` |
| CAP-03 | `GetAdapterIdentifier` devuelve siempre "NVIDIA GeForce 8800 GT (MackyCore Metal)" (`VendorId 0x10DE`) | El juego ve una GPU de 2007; los `Video Cards.sgr` de Sims 2 mapean por `VendorId`/`DeviceId` (ya contemplado). Si un juego elige ruta por driver/fecha, **por confirmar** | Sims 2 | S | P3 | `dev9:329-345` |

---

## Conteo por prioridad

Brechas listadas: **59** (P1: **3**, P2: **14**, P3: **42**).

- **P1:** DEV-01 (copias de superficie por CPU con espera de GPU), SH-01 (shader no traducible = draw descartado, sin saber cuáles fallan en Sims 2), PRES-01 (`Reset`/`CreateDevice` ignoran ventana/pantalla completa, `SwapEffect` y `BackBufferCount`).
- **P2:** DEV-02, DEV-06, DEV-11, RES-01, FMT-01, FMT-02, FMT-06, ST-04, SH-02, SH-05, SH-08, FFP-01, PRES-02, CAP-01.
- **P3:** el resto.
- Con "por confirmar" en la columna *Juego* o *Cómo se manifiesta*: DEV-04, DEV-06, DEV-07, DEV-11, RES-01, RES-06, FMT-01, FMT-02, FMT-03, FMT-06, ST-04, ST-07, SH-01 (parcial), SH-02, SH-03, SH-04, SH-05, SH-07, SH-09, FFP-01, Q-01, Q-03, PRES-01 (parcial), PRES-05, CAP-03.

## Lotes propuestos

Orden por riesgo para *The Sims 2* primero, después lo que comparten NFSU2/ZT2/PoP.

1. **Lote A, medir y cerrar descartes (SH-01, SH-02, SH-05, SH-08, CAP-01).** Primero poner en el log por cuadro **qué instrucción o elemento** hizo fallar cada shader/draw (hoy solo se ve `shader_fail`/`dropped`) y correr Sims 2 para saber cuáles de las filas de shaders pegan de verdad. Luego cerrar los más baratos: `UDEC3`/`DEC3N` (formatos Metal nativos), direccionamiento relativo de entradas y quitar de las caps lo que no se cumpla. Esfuerzo total M; evita imagen faltante, que es el peor síntoma.
2. **Lote B, copias de superficie en GPU (DEV-01, DEV-02, DEV-03, FMT-02 parte RT).** `StretchRect` (con filtro lineal y escalado), `ColorFill` y `UpdateSurface`/`GetRenderTargetData` con `MTLBlitCommandEncoder` o un pase de dibujo, sin pasar por `SubHost`; errores `INVALIDCALL` donde D3D9 los da. Es la brecha de rendimiento más probable (post-proceso, copias de back buffer) y la que más pesa en la medición contra CrossOver/Sikarugir. Esfuerzo L.
3. **Lote C, presentación y ventana (PRES-01, PRES-02, DEV-06, DEV-11).** Que `Reset` y `CreateDevice` respeten `Windowed`, `BackBufferCount`, `SwapEffect` y refresco; `Present` con rects; `GetDisplayMode` coherente con el escritorio; y decidir qué hace el puente con la precisión x87 (`FPU_PRESERVE`). Aquí hay que confirmar qué módulo gobierna hoy la ventana host. Esfuerzo M.
4. **Lote D, texturas y fidelidad de formato (FFP-01, ST-04, FMT-01, FMT-02, FMT-05, FMT-06).** Cubemap y volumen en stages fijos con texgen por reflexión, `D3DTA_CONSTANT`, texturas flotantes muestreables, sRGB coherente con `CheckDeviceFormat`, y MSAA (con resolve) si Sims 2 / NFSU2 lo piden en sus opciones. Esfuerzo L, ordenado por probabilidad de uso.
5. **Lote E, contrato COM y casos raros (P3 restantes).** `GetDC`, `GetPrivateData`/`SetPrivateData`, `LockBox` con caja, estados sin efecto (flat, wrap, W-buffer), texturas de profundidad y depth lockable, queries con timestamp real, swap chains adicionales y parches. Solo se atacan cuando el `analisis.md` de un juego las pida. Esfuerzo M-L en total.

---

## Notas de método y límites

- No se ejecutó nada: todo sale de leer el código. Las filas marcadas "por confirmar" necesitan una corrida del juego con `MACKY_TRACE_DRAWS` y el log `[x86 D3D9 fallbacks]` para saberlo.
- Los comportamientos de Wine y DXVK se citan de memoria; donde se duda se escribió "por confirmar".
- Las reglas de [AGENTS.md](../AGENTS.md) mandan: ante un comportamiento dudoso, la autoridad es el ejecutable original (Sims 2 en `analisis.md`), después los datos del juego, el manual y por último Wine/DXVK. Ninguna fila de este documento justifica por sí sola un valor inventado.
