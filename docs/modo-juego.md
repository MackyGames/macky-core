# Modo Juego de macOS y pantalla completa nativa

macOS activa el Modo Juego (más prioridad de CPU y GPU, Bluetooth al doble de frecuencia) solo cuando se cumplen dos cosas: el `Info.plist` declara `LSSupportsGameMode` y el juego está en **pantalla completa nativa**, en su propio Space. Contexto y fuentes: [juegos-mac-estudio.md §3](juegos-mac-estudio.md#3-modo-juego).

## Cómo lo usa un juego

Dos llamadas, nada más:

```cmake
# CMakeLists.txt del juego, después de MACOSX_BUNDLE_INFO_PLIST
macky_game_info_plist(MiJuego CATEGORY public.app-category.simulation-games)
```

Escribe en el `Info.plist` del bundle `LSMinimumSystemVersion` (`MACKY_MACOS_MIN`, hoy 26.0), `LSApplicationCategoryType` y `LSSupportsGameMode = true`. Corre al configurar, así el bundle las tiene desde la primera compilación y antes de cualquier firma. El `Info.plist` del juego **no** repite esas claves. Prueba: `ctest -R game_info_plist`.

```cpp
// después de SDL_CreateWindow
macky::EnableNativeFullscreen(window);   // macky/window_layer.hpp
```

Con eso el botón verde, *Window > Toggle Full Screen* (Ctrl+Cmd+F, el menú que crea SDL) y el atajo del sistema llevan la ventana a pantalla completa nativa. SDL solo lo permite en ventanas redimensionables, así que la ventana pasa a serlo, pero con la proporción fija (`contentAspectRatio`) y un mínimo de la mitad de su tamaño: al estirarla nunca se deforma la imagen.

El tamaño de la ventana (que es también el escritorio virtual y el back buffer del juego) sale de `macky::present::PickWindowSizeForDisplay` (`macky/window_size.hpp`) y tiene **la forma del área que usa la pantalla completa**, no la de la pantalla entera. En un MacBook Pro con notch, macOS pone la ventana en pantalla completa **debajo** del notch: 1800×1131 pt en un 14" (1800×1169 menos `safeAreaInsets.top` = 38). Antes la ventana salía con la forma del panel entero (1552×1008, 1,540) y en pantalla completa sobraban franjas a los lados; ahora sale 1604×1008 (1,591), la misma forma del área de pantalla completa, y la imagen la llena. En ventana sigue cabiendo en `visibleFrame` (debajo de la barra de menús, al lado del Dock). En una pantalla sin notch el resultado es idéntico al de antes. Pruebas: `ctest -R window_size`.

### Arrancar en pantalla completa

```cpp
// después de EnableNativeFullscreen
macky::StartInNativeFullscreenIfWanted(window, state_dir, configured);   // configured: pantalla_completa= de launch.cfg, -1 si no está
// en la salida normal, antes de destruir la ventana
macky::RememberFullscreen(window, state_dir);
```

Gana el primero que diga algo:

1. `MACKY_PANTALLA_COMPLETA=1` (o `0`) en el entorno;
2. `pantalla_completa=1` (o `0`) en el `launch.cfg` del juego;
3. cómo estaba la ventana la última vez que el juego cerró bien (`<state_dir>/pantalla_completa.cfg`, lo escribe `RememberFullscreen`; un cierre por caída deja el valor anterior);
4. en ventana.

Valores: `1/true/yes/on/si` y `0/false/no/off`. La ventana entra como con el botón verde, en la siguiente vuelta del bucle de eventos. Pruebas: `ctest -R window_layer`.

## Qué pasa con la imagen y el mouse

- **La resolución del juego no cambia.** El back buffer sigue del tamaño con que arrancó; solo cambia cómo se presenta.
- **En pantalla completa** la presentación directa (`MetalBackend::PresentRenderTargetToLayer`) escala la imagen en la GPU al drawable, que tiene los píxeles de la pantalla. Si la forma del juego es la del área de pantalla completa (lo normal: la ventana nace así), la imagen llena todo, sin barras. Formas que difieren solo por redondeo (hasta 0,25 %, `SameShape`) cuentan como la misma: mejor un estiramiento invisible que una columna negra de 1 px. Si la forma es otra de verdad (el jugador eligió 16:10 en un panel de 1,59, o un monitor externo 16:9), conserva la proporción con barras negras. Lo decide sola: `DrawableSource` sigue la ventana del `CAMetalLayer` y sabe si está en pantalla completa. `SetPresentKeepAspect(0|1)` lo fuerza (pruebas).
- **El mouse** pasa por el mismo rectángulo: `macky::present::MapWindowPointToGame(..., keep_aspect, gx, gy)` con `keep_aspect = macky::WindowInNativeFullscreen(window)`. Devuelve `false` sobre una barra; el juego ignora ahí los clics y la rueda. `macky::present::ShownRect` da el rectángulo en puntos.
- **En ventana** todo queda como antes, pixel por pixel: la imagen se estira sobre todo el drawable y el mouse se mapea igual (`ctest -R "window_layer|d3d9_bridge"` lo comprueba).
- **Al salir** de pantalla completa SDL devuelve la ventana a su tamaño y posición.

Rectángulo: `macky/present_fit.hpp` (`AspectFitRect` en píxeles para el backend, `ShownRect` en puntos para el mouse).

## Presentación directa a la pantalla ("Direct" en el HUD)

En pantalla completa macOS puede mandar la capa del juego a la pantalla **sin pasar por el compositor** (WindowServer): es lo más parecido a la pantalla completa exclusiva de Windows (un cuadro menos de latencia, sin copia extra). El HUD de Metal lo dice en la línea del modo de presentación: `Direct` o `Composited`. No hace falta `CGDisplayCapture` (rompe Cmd+Tab y no está claro que conviva con el Modo Juego): basta con que la capa cumpla lo que macOS exige.

`DrawableSource` (`src/render_core/drawable_source.mm`) lo hace en el hilo principal al entrar a pantalla completa, al cambiar de tamaño, de pantalla o de escala, al volver de Cmd+Tab y cada medio segundo mientras dure:

| Condición | Cómo |
|---|---|
| `drawableSize` = los píxeles de la capa (los de la pantalla) | `convertSizeToBacking(view.bounds)`; el juego se escala en la GPU dentro de ese drawable |
| `contentsScale` = la escala de la pantalla | `window.backingScaleFactor` |
| Contenido opaco | `layer.opaque = YES` |
| Sin transformación | `layer.transform = identity` |
| Nada pintado alrededor | AppKit llena la capa del marco de la ventana con el color de fondo cuando la vista de contenido de SDL no es opaca, y eso solo ya obliga a componer. Mientras la vista Metal cubre todo el contenido, se quitan `backgroundColor` y `contents` de las capas que la contienen; al salir de pantalla completa se devuelven |

En ventana no se toca nada: una ventana siempre pasa por el compositor.

Fuentes de la condición de "nada pintado alrededor" (reportes de desarrolladores, no documentación de Apple): WoWSilicon issue #25 y mtld3d issue #1123 / PR #1150, que comprobaron el HUD contra la propiedad privada `-[CAMetalLayer displayCompositingInternalStatus]` (0 = directo). macky-core lee esa propiedad **solo para diagnóstico** (si existe; si no, el estado queda "desconocido"):

- `DrawableSource::DirectState()`: `1` Direct, `0` Composited, `-1` desconocido o fuera de pantalla completa.
- stderr, una línea por cambio: `[present] pantalla completa: Direct (sin compositor)` o `... Composited (estado 0x...)`.
- Consola de desarrollo: contador `present.direct`.

### Cómo confirmar `Direct`

Sin abrir el juego, con la sonda (toma la pantalla unos segundos):

```bash
MTL_HUD_ENABLED=1 build/macky_sonda_pantalla 15
```

Cada segundo imprime si está en pantalla completa, el `drawableSize` contra los píxeles de la capa, si quedan barras y `Direct`/`Composited`; al final, en cuántos segundos fue `Direct`. El HUD debe decir lo mismo. `build/macky_sonda_pantalla 10 ventana` es el control: en ventana no se toca nada y el estado sale `desconocido` (solo se mide en pantalla completa); el HUD dice `Composited`.

En el juego: `MTL_HUD_ENABLED=1`, entrar a pantalla completa y mirar la línea del modo de presentación del HUD (`Direct`) y el log (`[present] pantalla completa: Direct`).

Lo que podría dejarlo en `Composited` aunque la capa cumpla (no verificado aquí, viene de los mismos reportes o de cómo funciona el compositor): una ventana o un aviso encima (notificaciones, el control de volumen), el HDR o grabar la pantalla. Con la pantalla bloqueada el estado es todo unos y se reporta como desconocido.

## Verificación en vivo (la hace Esteban)

No se abre el juego sin su sí. Pasos con The Sims 2:

1. Abrir con el HUD de Metal y la consola de desarrollo:
   ```bash
   MTL_HUD_ENABLED=1 MACKY_DEV_CONSOLE=1 build/TheSims2.app/Contents/MacOS/TheSims2 > /tmp/sims2_live.log 2>&1
   ```
   (`MACKY_DEV_CONSOLE=1` o *Ayuda > Consola de desarrollo*.)
2. En ventana, ya en el juego: la imagen y el mouse se ven y responden como antes. La consola muestra `present.fullscreen 0` y `present.bars 0`.
3. Botón verde (o Ctrl+Cmd+F): la ventana pasa a su propio Space. El HUD dice si el **Modo Juego** está activo (macOS también avisa con una notificación la primera vez) y, en la línea del modo de presentación, **`Direct`**. La consola muestra `present.fullscreen 1`, `present.direct 1` y `present.bars 0` (la ventana nace con la forma del área de pantalla completa, notch descontado: la imagen llena la pantalla). `present.bars 1` solo en una pantalla de otra forma.
4. Clic en un botón cerca de cada borde de la imagen: debe caer donde está el puntero. Un clic sobre una barra negra no hace nada.
5. Probar en una pantalla de otra forma (un monitor externo 16:9 si el Mac es 16:10): barras negras a los lados o arriba y abajo, nunca la imagen deformada.
6. Salir con el botón verde (aparece al llevar el puntero arriba a la izquierda) o Ctrl+Cmd+F; Esc no sale, es tecla del juego. La ventana vuelve a su tamaño y todo responde como en el paso 2.
7. Estirar la ventana desde una esquina: conserva la proporción.
8. Arranque en pantalla completa: salir del juego estando en pantalla completa y volver a abrirlo: arranca en pantalla completa. Con `pantalla_completa=0` en `launch.cfg` (o `MACKY_PANTALLA_COMPLETA=0`) arranca en ventana aunque la última vez saliera en pantalla completa.

## Qué no cubre

- **La pantalla de carga** ("Preparando el juego", la de arranque) la dibuja el dispositivo demo de D3D9 (`d3d9_device.cpp`, congelado): en pantalla completa se estira sobre la pantalla. Con la misma forma de pantalla la diferencia es mínima.
- **El camino por CPU** (`MACKY_PRESENT_CPU=1`) ya encajaba con barras en sims2-mac (`GameViewport`); no cambió.
- **D3D12/DXGI** (`gpu_metal4.mm`) no conserva la proporción todavía. Sí recibe el ajuste para `Direct` si presenta con `DrawableSource`, pero no se ha medido.
- **La franja del notch** queda negra en pantalla completa: es de macOS (ahí aparece la barra de menús al subir el puntero), no del juego.
- **Verificado:** `ctest` (tamaños, rectángulos, mouse, elección de arranque; la ventana fuera de pantalla completa no se toca) y la sonda en un MacBook Pro M4 Pro, macOS 27.3, el 9-dic: ventana 1604×1008, pantalla completa con drawable 3600×2260 igual a la capa, sin barras, `Direct` en 13 de 14 segundos (el primero es la transición), según la propiedad privada; el HUD no se leyó en esa corrida. En The Sims 2 falta el paso 3 de arriba.
- **El área real es un punto más baja** que marco menos `safeAreaInsets`: 1800×1130 pt (3600×2260 px), no 1131. La diferencia de forma (0,1 %) cae dentro de `SameShape`, así que no deja barras; por eso existe la tolerancia.
- La pantalla completa exclusiva de SDL (`SDL_SetWindowFullscreen`) no se usa: la nativa es la que activa el Modo Juego.
