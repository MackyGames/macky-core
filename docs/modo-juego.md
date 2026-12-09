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

## Qué pasa con la imagen y el mouse

- **La resolución del juego no cambia.** El back buffer sigue del tamaño con que arrancó; solo cambia cómo se presenta.
- **En pantalla completa** la presentación directa (`MetalBackend::PresentRenderTargetToLayer`) dibuja la imagen en el rectángulo más grande con su proporción, centrado, y pinta de negro lo que sobra (barras arriba y abajo o a los lados). Lo decide sola: `DrawableSource` sigue la ventana del `CAMetalLayer` y sabe si está en pantalla completa. `SetPresentKeepAspect(0|1)` lo fuerza (pruebas).
- **El mouse** pasa por el mismo rectángulo: `macky::present::MapWindowPointToGame(..., keep_aspect, gx, gy)` con `keep_aspect = macky::WindowInNativeFullscreen(window)`. Devuelve `false` sobre una barra; el juego ignora ahí los clics y la rueda. `macky::present::ShownRect` da el rectángulo en puntos.
- **En ventana** todo queda como antes, pixel por pixel: la imagen se estira sobre todo el drawable y el mouse se mapea igual (`ctest -R "window_layer|d3d9_bridge"` lo comprueba).
- **Al salir** de pantalla completa SDL devuelve la ventana a su tamaño y posición.

Rectángulo: `macky/present_fit.hpp` (`AspectFitRect` en píxeles para el backend, `ShownRect` en puntos para el mouse).

## Verificación en vivo (la hace Esteban)

No se abre el juego sin su sí. Pasos con The Sims 2:

1. Abrir con el HUD de Metal y la consola de desarrollo:
   ```bash
   MTL_HUD_ENABLED=1 MACKY_DEV_CONSOLE=1 build/TheSims2.app/Contents/MacOS/TheSims2 > /tmp/sims2_live.log 2>&1
   ```
   (`MACKY_DEV_CONSOLE=1` o *Ayuda > Consola de desarrollo*.)
2. En ventana, ya en el juego: la imagen y el mouse se ven y responden como antes. La consola muestra `present.fullscreen 0` y `present.bars 0`.
3. Botón verde (o Ctrl+Cmd+F): la ventana pasa a su propio Space. El HUD dice si el **Modo Juego** está activo (macOS también avisa con una notificación la primera vez). La consola muestra `present.fullscreen 1`; `present.bars 1` solo si la forma de la pantalla no coincide con la del juego (en la misma pantalla donde se abrió casi siempre coincide: la ventana nace con la forma de la pantalla).
4. Clic en un botón cerca de cada borde de la imagen: debe caer donde está el puntero. Un clic sobre una barra negra no hace nada.
5. Probar en una pantalla de otra forma (un monitor externo 16:9 si el Mac es 16:10): barras negras a los lados o arriba y abajo, nunca la imagen deformada.
6. Salir con el botón verde (aparece al llevar el puntero arriba a la izquierda) o Ctrl+Cmd+F; Esc no sale, es tecla del juego. La ventana vuelve a su tamaño y todo responde como en el paso 2.
7. Estirar la ventana desde una esquina: conserva la proporción.

## Qué no cubre

- **La pantalla de carga** ("Preparando el juego", la de arranque) la dibuja el dispositivo demo de D3D9 (`d3d9_device.cpp`, congelado): en pantalla completa se estira sobre la pantalla. Con la misma forma de pantalla la diferencia es mínima.
- **El camino por CPU** (`MACKY_PRESENT_CPU=1`) ya encajaba con barras en sims2-mac (`GameViewport`); no cambió.
- **D3D12/DXGI** (`gpu_metal4.mm`) no conserva la proporción todavía.
- La pantalla completa exclusiva de SDL (`SDL_SetWindowFullscreen`) no se usa: la nativa es la que activa el Modo Juego.
