# DirectDraw: qué aprender de cnc-ddraw y DDrawCompat

Estudio de dos referentes de compatibilidad de DirectDraw 1–7 para decidir qué reimplementar en `macky-core` (`x86_ddraw.cpp`, `ddraw_blit`, `ddraw_presenter`) con destino a `sims1-mac` y `tarzan-mac`. Se leyó el código público; no se ejecutó nada. Aquí se **describen mecanismos**: no se copia código ni constantes sin respaldo.

Fecha: 2026-11-30. Commits leídos: `cnc-ddraw` `279a057` (2026-08-30), `DDrawCompat` `4143966` (2026-10-13).

## 0. Decisión en una página

Cinco cosas para hacer, en orden:

1. **Latch de paleta y presentación coalescida.** Hoy cada `SetEntries`, `Blt`, `BltFast` y `Unlock` sobre la primaria llama a `PresentToLayer` al instante. Un fundido de paleta hecho entrada por entrada, o un juego que dibuja directo a la primaria, presenta cientos de cuadros a medio dibujar. Marcar "sucio" y presentar en el próximo vblank del reloj virtual (`x86_ddraw.cpp: WaitVblank`/`PresentIfPrimary`). Es lo que hacen ambos referentes con un hilo de render (cnc-ddraw) o un "present delay" (DDrawCompat).
2. **Arreglar el color key.** Dos fallos concretos en `ddraw_blit.cpp`/`x86_ddraw.cpp: Blt`: (a) en 32 bpp se compara el alfa (`PixelMask`), y ambos referentes enmascaran a `0x00FFFFFF`; (b) en el `DDBLT_KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` el rango `[low, high]` no se normaliza: si el juego solo llena `low` y deja `high = 0`, el rango queda vacío y nada se salta. cnc-ddraw sube `high` a `low` cuando `high < low`.
3. **Implementar `GetDC`/`ReleaseDC` de verdad (mínimo viable).** Hoy devuelven `DDERR_UNSUPPORTED` y los shims de GDI son stubs con un `HDC` falso (`0x6C30`). En el DirectDraw original `GetDC` funciona sobre cualquier superficie. Ambos referentes lo resuelven con un DC real sobre la memoria de la superficie y marcan la primaria como sucia en `ReleaseDC`. Camino recomendado: tabla de DCs virtuales + CoreGraphics/CoreText, conversión de ida y vuelta en P8/16/24 bpp (sección 2). Prioridad sujeta al escaneo de imports de los `.exe` (Fase 0).
4. **Paleta: reservar 0 y 255 sin `DDPCAPS_ALLOW256`, y `GetEntries` consistente.** cnc-ddraw fuerza índice 0 a negro y 255 a blanco cuando la paleta no se creó con `DDPCAPS_ALLOW256`. `macky-core` guarda las 256 entradas tal cual. **No activarlo sin comprobarlo en el `.exe` original** (regla de fidelidad): se anota como brecha candidata.
5. **Vsync y modo virtual ya van bien encaminados; cerrar detalles.** Honrar `DDFLIP_INTERVAL2..4` (esperar N−1 vblanks extra), completar `GetCaps` (`DDCAPS_CANCLIP`, `CANBLTSYSMEM`, `CANCLIPSTRETCHED`, `DDCKEYCAPS_SRCBLTCLRSPACE`, `DDPCAPS_PRIMARYSURFACE`), y mantener el muestreo del stretch en `floor` hasta tener una captura (los dos referentes **discrepan**, ver 4.4).

## 1. Los referentes: qué son y qué licencia tienen

| | cnc-ddraw | DDrawCompat |
|---|---|---|
| Repo | `FunkyFr3sh/cnc-ddraw` | `narzoul/DDrawCompat` |
| Licencia | **MIT** (`LICENSE`). Trae código de terceros con licencia propia (`lodepng`, `detours`, shaders GLSL) | **BSD Zero Clause** (`LICENSE.txt`, README). Las versiones binarias anteriores a 0.3.0 tenían otra licencia, no relevante para leer el código |
| Enfoque | **Reimplementa** `ddraw.dll` entero: superficies en memoria propia (DIB sections), hilo de render con GDI/OpenGL/Direct3D 9, la paleta se aplica en el render | **Envuelve** el `ddraw.dll` real: engancha las vtables y corrige alrededor (HEL/driver de Windows hacen el trabajo) |
| Cercanía a `macky-core` | Alta: mismo modelo (superficies en RAM, paleta en shader, escalado propio) | Media: sus parches reflejan el comportamiento del `ddraw` de **Windows moderno**, no el de Win9x/XP |
| Dónde mirar | `src/ddsurface.c`, `dd.c`, `ddpalette.c`, `blt.c`, `render_d3d9.c`, `ddclipper.c` | `DDraw/Surfaces/PrimarySurfaceImpl.cpp`, `DDraw/RealPrimarySurface.cpp`, `DDraw/DirectDrawPalette.cpp`, `DDraw/Blitter.cpp`, `Gdi/Palette.cpp` |

**Cuidado con la autoridad.** La regla de `AGENTS.md` dice: ejecutable original, luego sus datos, luego manual, luego reimplementaciones. Los dos referentes son reimplementaciones/parches para Windows moderno. Cuando discrepan entre ellos o con lo que haga el `.exe`, gana el `.exe`. Todo lo de abajo es candidato a verificar, no verdad.

## 2. Paletas de 8 bits

### Qué hacen los referentes
- **cnc-ddraw** (`ddpalette.c: ddp_SetEntries`, `dd_CreatePalette`): la paleta guarda las 256 entradas en dos copias (BGR y RGB). Si la paleta **no** fue creada con `DDPCAPS_ALLOW256`, fuerza `entrada[0] = negro` y `entrada[255] = blanco` en cada `SetEntries`. Si la paleta pertenece a la primaria activa, marca `palette_updated` y despierta el hilo de render. `ddp_GetEntries` devuelve `peFlags = 0`. La paleta de la primaria se aplica en la presentación (textura de paleta 256×1 en `render_d3d9.c`, subida solo si `palette_updated`).
- **cnc-ddraw** (`ddsurface.c: dds_SetPalette`): `DDERR_INVALIDPIXELFORMAT` si la superficie no es de 8 bpp; el cambio de paleta de la primaria se hace dentro de la sección crítica global.
- **DDrawCompat** (`DDraw/DirectDrawPalette.cpp: SetEntries`, `waitForNextUpdate`): si la paleta pertenece a la primaria, **limita a 5 actualizaciones por milisegundo** (`Sleep(1)` al pasarse) y luego llama a `PrimarySurface::updatePalette()`, que programa una presentación. Motivo: juegos que animan la paleta con un `SetEntries` por entrada.
- **DDrawCompat** (`Gdi/Palette.cpp`): modela la paleta del sistema (20 colores estáticos: índices 0–9 y 246–255, `SYSPAL_STATIC`) para el modo ventana. Solo importa si se emula GDI con paleta en ventana, que no es nuestro caso (siempre modo "pantalla completa virtual").

### Qué hace `macky-core` hoy
- `x86_ddraw.cpp: CreatePalette`/`PaletteSlots`: guarda `entries[256]` con sus `peFlags` tal cual; `GetEntries` los devuelve tal cual; `DDPCAPS_8BITENTRIES` soportado.
- `SetEntries` → `PresentPaletteOwners` → `PresentPaletteChange` → `SyncPresenterPalette(force)` + `PresentToLayer` **inmediato**. La paleta vive en un `MTLBuffer` compartido (`ddraw_presenter.mm: SetPalette`), sin resubir píxeles. Esto es el diseño correcto.
- No existe `DDPCAPS_ALLOW256`, no hay limitación de tasa, no hay latch al vblank.

### Brecha
1. Cada `SetEntries` presenta un cuadro. Un fundido de 256 llamadas genera 256 presentaciones y un `nextDrawable` por cada una (bloquea al ritmo del display del Mac, no del reloj virtual del juego).
2. Reserva de 0/255 sin `ALLOW256`: no modelada (ver abajo por qué es dudosa).
3. Paleta sobre superficie 8 bpp que no es primaria (offscreen): válido guardar paleta, pero `GetDC` (sección 3) necesita la paleta de la primaria cuando la superficie no tiene una. cnc-ddraw lo hace en `dds_GetDC`.

### Recomendación
- **R-PAL-1 (P0): latch de paleta.** `SetEntries`/`SetPalette` solo actualizan la copia y marcan `palette_dirty`; la presentación ocurre en el próximo vblank virtual (o en el siguiente `Flip`/`Unlock`/`Blt`, lo que llegue primero). Es lo que hace el hardware: la paleta (RAMDAC) cambia entre cuadros. Cubre los fundidos y evita el límite artificial de DDrawCompat.
- **R-PAL-2 (P1): reserva 0/255.** Registrar en `sintomas.md` como brecha candidata. Antes de implementarlo, mirar en `sims1-mac` y `tarzan-mac` si crean la paleta con `DDPCAPS_ALLOW256`. Si la crean, no hace falta. Si no, se verifica en el `.exe` o con una captura antes de forzar nada.
- **R-PAL-3 (P1): paleta efectiva para superficies sin paleta.** Función `EffectivePalette(surface)` = la de la superficie, o la de la primaria visible, o gris. La usarán `GetDC`, y un futuro Blt 8→32 si hiciera falta.
- Prueba: `test_ddraw_presenter` con 256 `SetEntries` seguidos y contador de `Stats().frames` ≤ 1 por vblank.

## 3. `GetDC`/`ReleaseDC` y GDI sobre superficies

### Qué hacen los referentes
- **cnc-ddraw** (`ddsurface.c: dds_GetDC`/`dds_ReleaseDC`): cada superficie es una **DIB section** con su propio `HDC`. En 8 bpp, `GetDC` copia la paleta a la tabla de colores del DIB (`SetDIBColorTable`) usando la paleta de la superficie o, si no tiene, la de la primaria. Guarda el estado del DC con `SaveDC` y lo restaura con `RestoreDC` en `ReleaseDC` (salvo `DDSCAPS_OWNDC`). `ReleaseDC` sobre la primaria marca la superficie como actualizada y despierta el render, salvo que haya habido un flip o blt hace menos de 100 ms (`FLIP_REDRAW_TIMEOUT`) en una primaria con cadena de flip.
- **cnc-ddraw** (`dds_Blt`): cuando el formato no coincide (o hay 24 bpp, o stretch sobre la misma superficie) cae a GDI (`GdiTransparentBlt`/`StretchBlt` entre los DCs de las superficies).
- **cnc-ddraw** (`dds_Unlock`): trucos para juegos que mezclan **ventanas GDI hijas** (diálogos de Battle.net de Warcraft II/Diablo, un caso de Star Trek Armada) con la primaria: copian la región de la ventana a la primaria con `GdiTransparentBlt` usando un índice de paleta como color transparente. Son parches de juego, no los queremos genéricos.
- **DDrawCompat** (`DDraw/Surfaces/SurfaceImpl.cpp: GetDC/ReleaseDC`): usa el `GetDC` real, **salvo en 24 bpp**: ahí pasa por una superficie auxiliar de 32 bpp (`m_dcSurface`): al `GetDC` convierte 24→32 y entrega ese DC; al `ReleaseDC` convierte 32→24 y copia de vuelta. Además suelta el "DDThreadLock" de DirectDraw mientras el juego tiene el DC (para que GDI no se bloquee) y lo recupera en `ReleaseDC`. Antes de `GetDC` y `Lock`, `waitForFlip` espera a que termine un flip pendiente.
- **DDrawCompat** (`Gdi/*`): emula **todo el GDI/USER32** de la ventana (barra de título, scrollbars, cursores, carets, fuentes) para que ventanas y menús convivan con una primaria a pantalla completa. Es muchísimo más de lo que necesitamos.

### Qué hace `macky-core` hoy
- `x86_ddraw.cpp` slot 17 `GetDC` → `DDERR_UNSUPPORTED` y escribe `NULL`; slot 26 `ReleaseDC` → `DDERR_UNSUPPORTED`; `GetSurfaceFromDC` también "PENDING".
- `x86_shims_win32_ui.cpp`: `GetDC` devuelve un handle constante, `CreateCompatibleDC` devuelve `0x6C30` siempre, `ReleaseDC` no hace nada. `CreateCompatibleBitmap`, `CreateDIBSection`, `StretchBlt` y `SelectObject` existen pero sin DC real detrás. No hay `TextOut`, `SetDIBColorTable`, `BitBlt` ni fuentes registrados.

### Brecha
Todo texto o cursor que el juego pinte con GDI sobre una superficie (HUD de depuración, texto de menús en juegos que lo hacen con `TextOut`, mensajes de error) hoy falla o no pinta. En el original `GetDC` sobre una superficie de sistema/video funciona siempre.

### Recomendación (P1, subir a P0 si el escaneo de imports de los `.exe` muestra `TextOut*`/`GetDC`)
- **R-GDI-1: DC virtual por superficie.** Una tabla `HDC → {superficie, estado de DC}` en `macky-core`. `GetDC` devuelve un `HDC` real de esa tabla (nunca `NULL`); `ReleaseDC` marca sucia la superficie y, si es la primaria visible, dispara `PresentIfPrimary` con la regla de coalescencia de la sección 4.1. Nunca uses `DDERR_UNSUPPORTED` como respuesta final: el original no lo devuelve.
- **R-GDI-2: rasterizador.** Dos opciones; elegiría **la primera**:
  1. **CoreGraphics/CoreText sobre un `CGBitmapContext`** de 32 bpp. Entrada: convertir la superficie (P8 con la paleta efectiva, RGB565/555, 24 bpp) a un buffer BGRA temporal; salida: convertir de vuelta (en P8 mapeando al color más cercano de la paleta, que es lo que hace GDI con un DIB de 8 bpp). Es exactamente el patrón de DDrawCompat para 24 bpp, generalizado.
  2. Mini-GDI propio (fuentes de mapa de bits). Más control pero mucho más código. No.
  Solo se implementa el subconjunto que los `.exe` importen (`TextOutA`, `ExtTextOutA`, `SetTextColor`, `SetBkMode`, `SelectObject`, `CreateFontA`, `FillRect`, `BitBlt`/`StretchBlt`, `GetTextExtentPoint32A`).
- **R-GDI-3: cursores.** El cursor de ratón del juego es del sistema: `SetCursor`/`ShowCursor` deben terminar en `NSCursor` (hoy son stubs). Los cursores que el juego dibuja a mano en la superficie no necesitan nada. No copiar la emulación de `Gdi/Cursor.cpp`.
- **R-GDI-4 (no hacer):** emulación de ventanas hijas GDI sobre la primaria (los trucos de `dds_Unlock` de cnc-ddraw). Solo si un juego concreto lo pide, y como parche de ese juego.
- Prueba: `test_ddraw` con `GetDC`→`SetPixel`/relleno→`ReleaseDC` en P8 (la paleta se respeta) y 16 bpp; comparar el píxel resultante.

## 4. Presentación, vsync, escalado y modo de pantalla

### 4.1 Cuándo se presenta (la brecha más importante)

**Qué hacen los referentes**
- **cnc-ddraw**: `Blt`/`Unlock`/`ReleaseDC`/`Flip` sobre la primaria marcan `surface_updated` y despiertan un **hilo de render** que presenta en su propio ritmo. Si la primaria tiene cadena de flip (`DDSD_BACKBUFFERCOUNT`), `Blt`/`Unlock`/`ReleaseDC` **no** redibujan mientras haya habido un `Flip` en los últimos 100 ms (`FLIP_REDRAW_TIMEOUT`): así un menú que mezcla flips y blits directos no parpadea con medios cuadros.
- **DDrawCompat** (`RealPrimarySurface.cpp: scheduleUpdate`, `scheduleUpdateWithPresentDelay`, `getMaxPresentDelay`): la presentación se **retrasa hasta N ms** (por defecto 10, hasta 50) tras un `Lock`/`GetDC`/`Blt` a la primaria, para que el juego termine de dibujar el cuadro antes de que se muestre. Modo `auto`: se activa solo cuando se detectan accesos de este tipo en los últimos 500 ms. `Flip` presenta de inmediato con `flip()` (`getFlipInterval` respeta `DDFLIP_NOVSYNC` e `INTERVAL2..4`).
- Ambos: `WaitForVerticalBlank` descarga lo pendiente (DDrawCompat: `setUpdateReady` + `flush`) antes de esperar.

**Qué hace `macky-core`**: `PresentIfPrimary` se llama en `Blt`, `BltFast`, `Unlock`, `SetPalette` y `Flip`, y cada llamada con presenter acaba en `PresentToLayer` (un `nextDrawable` + un command buffer). No hay coalescencia, ni distinción primaria-con-cadena-vs-simple, ni regla de los 100 ms.

**Brecha**: un juego que dibuja sprites directo a la primaria con 200 `Blt` presenta 200 cuadros incompletos y cada `nextDrawable` bloquea al refresco del Mac.

**Recomendación R-PRES-1 (P0)**: presentación **en el vblank virtual**. `PresentIfPrimary` solo marca `present_dirty`. Un único punto presenta: en `Flip` (inmediato, como hoy), en `WaitForVerticalBlank`/`GetVerticalBlankStatus`, y, para el modo "dibujo directo a primaria", al cruzar el siguiente vblank del reloj virtual (`kFrameMicros`). Regla de cnc-ddraw para primarias con cadena: Blt/Unlock/ReleaseDC no marcan sucio si hubo Flip en los últimos 100 ms. Medir: `Stats().frames` por segundo ≤ 60 y cero cuadros intermedios.

### 4.2 Vsync, `Flip` y `WaitForVerticalBlank`

**Referentes**
- cnc-ddraw (`dd.c: dd_WaitForVerticalBlank`) **no espera el vblank real**: es un limitador de cuadros (temporizador de `tick_length`), configurable. `dd_GetVerticalBlankStatus` finge un vblank cada ≥16 ms con `GetTickCount`. `dds_Flip` intercambia los punteros de superficie de la cadena (y opcionalmente limpia el buffer: `flipclear`) y espera el vblank solo con `DDFLIP_WAIT` y el limitador adecuado. El render usa `D3DPRESENT_INTERVAL_ONE`/`IMMEDIATE` según `vsync`.
- DDrawCompat: `flip()` con `getFlipInterval`: `DDFLIP_NOVSYNC`→0; `DDFLIP_INTERVAL2..4`→ esperar N−1 presentaciones extra antes del flip; si no, 1. Tiene limitador de FPS propio (`FLIPSTART`/`FLIPEND`) que mide desde Blt a pantalla completa o Flip. `Flip` falla con `DDERR_NOEXCLUSIVEMODE` si no hay pantalla completa. Si la primaria está en memoria de sistema, el flip se emula con `Blt` del back buffer a la primaria y `NOVSYNC`.

**`macky-core`**: ya modela un **reloj virtual de 60 Hz con 525 líneas** (`kFrameMicros = 16667`, `kVisibleLines = 480`): `WaitVblank` duerme hasta el inicio/fin del vblank, `GetScanLine` y `GetVerticalBlankStatus` usan las mismas líneas, `Flip` espera el vblank salvo `DDFLIP_NOVSYNC`. Es **mejor** que el `GetTickCount` de cnc-ddraw (determinista, sin depender del Mac). `GetFlipStatus` siempre `DD_OK`; `Flip` falla con `DDERR_SURFACEBUSY` si hay locks.

**Brecha**
- `DDFLIP_INTERVAL2..4` ignorados.
- `Flip` bloquea tras presentar; el original devuelve enseguida con `DDFLIP_WAIT` ausente. Con reloj virtual el costo es solo temporal, aceptable. Documentarlo como desviación.
- El reloj virtual y el refresco real del Mac (60/120 Hz ProMotion) son independientes: `nextDrawable` puede bloquear a 120 Hz y desfasar. Conviene que `CAMetalLayer.displaySyncEnabled`/`maximumDrawableCount` estén fijados y documentados (hoy no se tocan en `ddraw_presenter.mm`).

**Recomendación**
- **R-VSYNC-1 (P2):** honrar `DDFLIP_INTERVAL2..4` (cuenta de vblanks en `WaitVblank`, N−1 vueltas adicionales). Cuesta 5 líneas.
- **R-VSYNC-2 (P1):** presentar por una cola de un solo cuadro pendiente (latest-wins) hacia el layer; el reloj virtual manda sobre el juego y el layer sigue al Mac. Es parte de R-PRES-1.
- **R-VSYNC-3 (P2):** si un juego no usa vsync ni `Flip` (bucle `Lock`/`Unlock` sin esperar), añadir limitador a 60 presentaciones/s, no a la lógica del juego. cnc-ddraw lo hace en `Unlock`/`Blt` (`util_limit_game_ticks`). Solo activarlo si Fase 0 muestra este patrón.

### 4.3 Escalado, ventana y `SetDisplayMode`

**Referentes**
- cnc-ddraw (`dd.c: dd_SetDisplayMode`): la resolución del juego (`g_ddraw.width/height/bpp`) es **virtual**; el render usa otro tamaño (`render.width/height`). En pantalla completa real intenta `ChangeDisplaySettings(CDS_TEST)` con la resolución pedida, luego sin escalado, luego 2×, luego una con la misma proporción; es decir, su cambio de resolución es lo que **no** queremos en el Mac. Con `windowed`/`fullscreen` hace "ventana sin bordes" que escala sin cambiar la resolución del escritorio. Soporta Alt+Enter, centrar ventana y ajustar el ratón (`adjmouse`) al espacio del juego.
- DDrawCompat: modo ventana/sin bordes/pantalla completa (`FullscreenMode`), resolución de pantalla virtual y filtros de escalado (`DisplayFilter`, `ResolutionScale`).

**`macky-core`**: el modo es **virtual**: `SetDisplayMode` acepta cualquier tamaño y 8/16/24/32 bpp (`x86_ddraw.cpp: set_mode`), la primaria tiene el tamaño del modo, y el presenter escala a la capa con `ScalingMode::{Nearest,Integer,Bilinear}`. `EnumDisplayModes` lista 640×480, 800×600 y 1024×768 en 8/16/32 más el escritorio del Mac. Coincide con lo que hacen los referentes sin su parte de cambio real de resolución. `SetCooperativeLevel` valida `EXCLUSIVE`↔`FULLSCREEN` y guarda `hwnd`/flags.

**Brecha**
- El ratón: `GetCursorPos`/`ClipCursor` deben responder en el espacio del modo virtual (cnc-ddraw: `adjmouse`). Hoy `GetCursorPos` es un shim propio de `user32`; hay que comprobar que ya convierte ventana→modo virtual.
- Alt+Tab / Cmd+Tab: en el original, perder el foco en modo exclusivo **pierde las superficies** (`DDERR_SURFACELOST`) y el juego llama `Restore`. `macky-core` nunca pierde superficies (`IsLost`→`DD_OK`). Es más simple y más seguro; solo hay que asegurar que el juego reciba `WM_ACTIVATEAPP`, lo que va en `user32`.
- Primaria en modo "ventana" (`DDSCL_NORMAL`): en el original es todo el escritorio. Aquí `CurrentMode()` devuelve el escritorio del Mac a 32 bpp antes de `SetDisplayMode`. Para los dos juegos (pantalla completa con `SetDisplayMode`) no importa.

**Recomendación**
- **R-MODE-1 (P1):** documentar en `AGENTS.md` de cada juego las desviaciones (modo virtual, `Flip` bloqueante, superficies nunca perdidas).
- **R-MODE-2 (P1):** `Integer` como escalado por defecto cuando el factor entero entra en la ventana (640×480 → ×2 en Retina) y `Bilinear` solo como opción del usuario; es la elección de cnc-ddraw y DDrawCompat de mantener los píxeles nítidos para juegos de 8 bits.
- **R-MODE-3 (P1):** verificar la conversión de coordenadas del ratón (ventana, escala, barras negras) con una prueba que dibuje un cursor propio.

### 4.4 Muestreo del stretch (evidencia contradictoria)

- cnc-ddraw (`blt.c: blt_stretch`): `src = floor(i * src_w / dst_w)` (esquina). **Igual que `macky-core`** (`ddraw_blit.cpp: MapAxis`).
- DDrawCompat (`DDraw/Blitter.cpp: blt`): punto fijo 16.16 con `offset = delta/2`, o sea **centro del píxel** `floor((i + 0.5) * src_w / dst_w)`.
- Para ×2 entero **da lo mismo**; difiere en reducciones (×0,5 toma columnas pares vs impares) y en factores no enteros. El comentario `PENDING` de `ddraw_blit.cpp` ya lo anticipa.
- **Recomendación R-BLIT-1 (P2): no cambiar.** Dejar `floor` y el `PENDING`. Si `sims1-mac` o `tarzan-mac` no hacen stretch fuera de ×1 o ×2, el tema no existe. Resolver con una captura del original si aparece.

## 5. Blt/BltFast: color key, ROPs, espejos, clipping, memoria y pitch

### Qué hacen los referentes
| Tema | cnc-ddraw | DDrawCompat | `macky-core` hoy |
|---|---|---|---|
| Color key 32 bpp | compara `& 0x00FFFFFF` (`blt.c: blt_colorkey`) | máscara `0x00FFFFFF` (`Blitter.cpp: blt`) | compara los 32 bits (`PixelMask`) |
| Color key como rango | sí (`low..high`), y si `high < low`, `high = low` (`dds_Blt`) | un único valor (`srcCk`, `dstCk`) | rango; en `KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` no normaliza `high` |
| 24 bpp | no implementado en Blt/ColorFill (cae a GDI) | `UInt24` en `colorFill` | rechaza 24 bpp (`ValidView`) |
| ROPs | no los trata (asume SRCCOPY) | los delega al `ddraw` real | `BLACKNESS`, `WHITENESS` y `SRCCOPY`; el resto `DDERR_UNSUPPORTED` |
| Espejos | `DDBLTFX_MIRROR*` en `blt_colorkey_mirror_stretch` | signo negativo en `srcWidth/srcHeight` | sí, ambos ejes |
| Clipper con lista | recorre `GetClipList` y hace un Blt por rectángulo; escala el rectángulo de origen por rectángulo (`dds_Blt`) | pasa al `ddraw` real | región por rectángulo en `BlitSurface` (`DestRegions`) |
| Clipper con `HWND` | lo ignora (no recorta) | convierte la región de la ventana | sin lista → no recorta |
| Rectángulo fuera de la superficie sin clipper | **recorta en silencio** (clamp) | lo decide el `ddraw` real | `DDERR_INVALIDRECT` (igual que el original, según el SDK) |
| Solape (scroll) | `blt_overlap` | `doOverlappingBlt` | copia previa del origen, sin importar el orden |
| Pitch | alineado a 8 bytes (`(w*bpp+63)&~63`) | el del driver | alineado a 4 bytes (`PitchFor`, `PENDING`) |
| Superficie de usuario (`DDSD_LPSURFACE`) | sí (`custom_buf`) | sí | sí (`SetSurfaceDesc`) |
| `Lock` | ignora flags, lock opcional por superficie; `GetSurfaceDesc` + puntero al rectángulo | espera un flip pendiente (`waitForFlip`) y delega | cuenta de locks, rectángulo validado, `Flip` falla con `SURFACEBUSY` |

### Brechas
1. **Color key 32 bpp con alfa** (ambos referentes enmascaran el alfa). Si un sprite 32 bpp trae alfa distinto de 0 en el color clave, hoy no se salta. Es seguro y barato arreglarlo, y es evidencia de los dos referentes.
2. **`high` sin normalizar** en los overrides del `DDBLTFX`.
3. **Caps incompletos**: `WriteCaps` anuncia `BLT`, `BLTSTRETCH`, `PALETTE`, `COLORKEY`, `BLTCOLORFILL` y solo `SRCBLT|DESTBLT` en colorkey. Faltan `DDCAPS_CANCLIP`, `CANCLIPSTRETCHED`, `CANBLTSYSMEM`, `DDCKEYCAPS_SRCBLTCLRSPACE` y `DDPCAPS_PRIMARYSURFACE`, que cnc-ddraw (`dd.c: dd_GetCaps`) sí anuncia (`dwPalCaps` y `dwCaps2 = NOPAGELOCKREQUIRED|WIDESURFACES` también). Un juego que consulta caps antes de usar un clipper o un stretch con clip puede tomar otra ruta.
4. **Lock/`Flip` sin `DDERR_WASSTILLDRAWING`**: no hace falta; el flip es síncrono.
5. **ROPs distintos de SRCCOPY**: ninguno de los referentes los implementa en su blitter. Dejar `DDERR_UNSUPPORTED` hasta que un `.exe` los use (regla: no inventar).
6. **Blt entre formatos distintos**: `macky-core` falla con `DDERR_INVALIDPARAMS`; cnc-ddraw cae a GDI (conversión). Verificar con el original qué código devuelve cuando la conversión no existe antes de tocar.

### Recomendación
- **R-BLT-1 (P0):** máscara `0x00FFFFFF` en comparaciones de color key a 32 bpp (origen y destino) en `ddraw_blit.cpp`, y lo mismo en el color key del presenter (`src/render_core/shaders/ddraw_present.metal: ddraw_keyed`, que hoy compara el valor crudo completo).
- **R-BLT-2 (P0):** normalizar `high = max(high, low)` en `KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` de `Blt` y en `GetColorKey`/`SetColorKey` de superficie. Test: `DDCOLORKEY{low=5, high=0}`.
- **R-BLT-3 (P1):** completar `WriteCaps` con los caps de arriba, solo los que realmente soporte el código (clipper, stretch con clip, blit desde memoria de sistema sí; nada de overlays).
- **R-BLT-4 (P2):** 24 bpp en `BlitSurface`/`ColorFill` si algún juego lo pide (DDrawCompat lo cubre con un tipo de 3 bytes). `SetDisplayMode` y el presenter aceptan 24 bpp (`ValidBpp`), pero `ValidView` en `BlitSurface` lo rechaza: incoherencia menor.
- **R-BLT-5 (P2):** mantener el rechazo de rectángulos fuera de la superficie sin clipper (comportamiento del SDK) pero **registrar el primer fallo** (`stderr`) como ya se hace con el rechazo del presenter; los referentes recortan en silencio, así que si un juego "funciona con cnc-ddraw y falla aquí" por esto, el log lo muestra.

## 6. Quirks conocidos de la época

Lista de lo que los referentes arreglan con parches de juego o con opciones. Se anota **cuál toca a nuestros dos juegos**: hasta Fase 0 sin confirmar, ninguno se activa.

| Quirk | Fuente | Aplica a macky | Decisión |
|---|---|---|---|
| El juego pide superficies de sistema y luego exige `DDSCAPS_VIDEOMEMORY` en `GetCaps`/`GetSurfaceDesc` | cnc-ddraw `tshack` (`ddsurface.c: dd_CreateSurface`) | `macky-core` ya añade `VIDEOMEMORY|LOCALVIDMEM` salvo `SYSTEMMEMORY` explícito (`x86_ddraw.cpp: CreateSurface`) | Nada |
| El juego rellena con color la primaria pero dibuja en el back buffer | cnc-ddraw (parche de KKND Xtreme en `dds_Blt`) | Solo si Fase 0 muestra `COLORFILL` a la primaria con cadena | No |
| El juego pide un modo que el driver no lista, o con ancho no múltiplo de 8 | cnc-ddraw `stronghold_hack`, `dd_EnumDisplayModes` | `EnumDisplayModes` ya lista lo clásico; `SetDisplayMode` acepta todo | Nada |
| `SetCooperativeLevel` devuelve `DDERR_NOEXCLUSIVEMODE` por juego | cnc-ddraw `tlc_hack` | No | No |
| Ventanas GDI sobre la primaria (diálogos de Battle.net, Armada) | cnc-ddraw `dds_Unlock` | No | No (sección 3, R-GDI-4) |
| Alt+Tab pierde la superficie y el juego no la restaura | DDrawCompat `AltTabFix`, `RestoreAllSurfaces`; cnc-ddraw `noactivateapp` | `macky-core` nunca pierde superficies | Nada |
| Juegos que llaman a `SetEntries` miles de veces por segundo | DDrawCompat `waitForNextUpdate` | Sí, ver R-PAL-1 | Hacer |
| Juegos sin vsync que consumen el 100 % de CPU | cnc-ddraw limitador (`util_limit_game_ticks`) | Posible | R-VSYNC-3 |
| Superficies sin alinear / pitch distinto al esperado | DDrawCompat `unalignedsurfaces`; cnc-ddraw pitch a 8 bytes | `PENDING` en `PitchFor` (4 bytes) | Mirar el pitch real del driver original en una captura antes de cambiar; los juegos leen `lPitch` |
| `GetDC` en 24 bpp no soportado por el backend | DDrawCompat `m_dcSurface` | Sí si hay 24 bpp | Entra en R-GDI-2 |
| `DDSCAPS_OWNDC`: DC persistente entre `GetDC`/`ReleaseDC` | ambos referentes (`SaveDC`/`RestoreDC` según el flag) | Con R-GDI-1 | Respetar: no guardar/restaurar estado de DC si la superficie tiene `OWNDC` |

## 7. Qué dejar fuera

- **Emulación completa de USER32/GDI de ventanas** (DDrawCompat `Gdi/*`): no es DirectDraw.
- **Renderizadores OpenGL/D3D9/GDI de cnc-ddraw y shaders libretro**: ya tenemos Metal con paleta en shader y escalado.
- **Cambio real de resolución del escritorio** (`ChangeDisplaySettings`): nunca en el Mac.
- **Overlays, `GetGammaRamp` y `IDirectDrawGammaControl`**: no aparecen en los juegos objetivo; `macky-core` devuelve `DDERR_NOTAOVERLAYSURFACE`. Revisar si Fase 0 los encuentra.
- **Parches por juego** (Warcraft II, KKND, MGS, Stronghold, Carmageddon…): no se importan. Un juego nuestro con un problema parecido se estudia con su propio `.exe`.

## 8. Plan de trabajo sugerido

| Prioridad | Ítem | Archivo(s) | Prueba |
|---|---|---|---|
| P0 | R-PAL-1 latch de paleta y R-PRES-1 presentación en vblank virtual | `x86_ddraw.cpp` (`PresentIfPrimary`, `PresentPaletteOwners`, `WaitVblank`) | `test_ddraw_presenter`: 256 `SetEntries` ⇒ ≤ 1 cuadro; 200 `Blt` a primaria ⇒ ≤ 1 cuadro por vblank |
| P0 | R-BLT-1 y R-BLT-2 color key | `ddraw_blit.cpp`, `x86_ddraw.cpp: Blt`, `shaders/ddraw_present.metal` | `test_ddraw_blit`: 32 bpp con alfa distinto; `DDCOLORKEY{5,0}` |
| P1 | R-GDI-1/2 `GetDC`/`ReleaseDC` con DC virtual | `x86_ddraw.cpp`, `x86_shims_win32_ui.cpp` (+ posible nuevo módulo de DC) | `test_ddraw`: `GetDC`→relleno→`ReleaseDC` en P8 y 16 bpp; texto con CoreText |
| P1 | R-BLT-3 caps; R-MODE-1/2/3 | `WriteCaps`; docs de cada juego; presenter | `test_ddraw` (caps); prueba de ratón en modo virtual |
| P1 | R-PAL-2/3 paleta efectiva y reserva 0/255 | `x86_ddraw.cpp` | Después de verificar contra el `.exe` |
| P2 | R-VSYNC-1/3, R-BLT-4/5, R-BLIT-1 | `WaitVblank`, `ddraw_blit.cpp` | Cuando Fase 0 lo pida |

## 9. Lo que sigue sin respaldo (preguntas para el `.exe`)

Hasta tener el análisis de Fase 0 de `sims1-mac` (`docs/analisis.md` está vacío en la fila de API/resoluciones) y de `tarzan-mac`, estas preguntas quedan **abiertas** y no se resuelven con los referentes:
1. ¿Los dos juegos crean paletas con `DDPCAPS_ALLOW256`? ¿Usan 8 bpp o 16 bpp en juego? ¿Animan la paleta?
2. ¿Importan `GetDC`, `TextOutA` o `CreateFontA` (o llaman `IDirectDrawSurface::GetDC`)?
3. ¿Dibujan directo a la primaria o con cadena de flip? ¿Esperan el vblank?
4. ¿Hacen `Blt` con stretch no entero, `BltFast` con color key, ROPs distintos de SRCCOPY o espejos?
5. ¿`Lock` con `DDLOCK_*` específicos? ¿Leen `lPitch` o asumen `ancho × bpp`?
6. ¿El juego espera superficies perdidas (`DDERR_SURFACELOST`) en algún flujo?

Cada respuesta debe quedar con evidencia (dirección `0x…` o captura) en `docs/analisis.md` del juego, como pide `AGENTS.md`.
