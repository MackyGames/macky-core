# macOS Game Mode and native full screen

macOS turns on Game Mode (higher CPU and GPU priority, Bluetooth at twice the polling rate) only when two things hold: the `Info.plist` declares `LSSupportsGameMode` and the game is in **native full screen**, in its own Space. Context and sources: [juegos-mac-estudio.md §3](juegos-mac-estudio.md#3-modo-juego).

## How a game uses it

Two calls, nothing more:

```cmake
# The game's CMakeLists.txt, after MACOSX_BUNDLE_INFO_PLIST
macky_game_info_plist(MiJuego CATEGORY public.app-category.simulation-games)
```

It writes `LSMinimumSystemVersion` (`MACKY_MACOS_MIN`, 26.0 today), `LSApplicationCategoryType` and `LSSupportsGameMode = true` into the bundle's `Info.plist`. It runs at configure time, so the bundle has them from the first build and before any signing. The game's `Info.plist` does **not** repeat those keys. Test: `ctest -R game_info_plist`.

```cpp
// after SDL_CreateWindow
macky::EnableNativeFullscreen(window);   // macky/window_layer.hpp
```

With that, the green button, *Window > Toggle Full Screen* (Ctrl+Cmd+F, the menu SDL creates) and the system shortcut take the window to native full screen. SDL only allows it on resizable windows, so the window becomes resizable, but with a fixed aspect ratio (`contentAspectRatio`) and a minimum of half its size: stretching it never distorts the image.

The window size (which is also the game's virtual desktop and back buffer) comes from `macky::present::PickWindowSizeForDisplay` (`macky/window_size.hpp`) and has **the shape of the area full screen uses**, not that of the whole screen. On a MacBook Pro with a notch, macOS places the full-screen window **below** the notch: 1800×1131 pt on a 14" (1800×1169 minus `safeAreaInsets.top` = 38). Before, the window came out with the shape of the whole panel (1552×1008, 1.540) and in full screen there were leftover strips on the sides; now it comes out 1604×1008 (1.591), the same shape as the full-screen area, and the image fills it. In a window it still fits inside `visibleFrame` (below the menu bar, beside the Dock). On a screen without a notch the result is identical to before. Tests: `ctest -R window_size`.

### Starting in full screen

```cpp
// after EnableNativeFullscreen
macky::StartInNativeFullscreenIfWanted(window, state_dir, configured);   // configured: pantalla_completa= from launch.cfg, -1 if absent
// on normal exit, before destroying the window
macky::RememberFullscreen(window, state_dir);
```

The first one that says something wins:

1. `MACKY_PANTALLA_COMPLETA=1` (or `0`) in the environment;
2. `pantalla_completa=1` (or `0`) in the game's `launch.cfg`;
3. how the window was the last time the game closed cleanly (`<state_dir>/pantalla_completa.cfg`, written by `RememberFullscreen`; a crash exit leaves the previous value);
4. windowed.

Values: `1/true/yes/on/si` and `0/false/no/off`. The window enters as with the green button, on the next turn of the event loop. Tests: `ctest -R window_layer`.

## What happens to the image and the mouse

- **The game's resolution does not change.** The back buffer keeps the size it started with; only how it is presented changes.
- **In full screen** direct presentation (`MetalBackend::PresentRenderTargetToLayer`) scales the image on the GPU to the drawable, which has the screen's pixels. If the game's shape is that of the full-screen area (the normal case: the window is born that way), the image fills everything, with no bars. Shapes that differ only by rounding (up to 0.25 %, `SameShape`) count as the same: an invisible stretch is better than a 1 px black column. If the shape is really different (the player chose 16:10 on a 1.59 panel, or an external 16:9 monitor), it keeps the aspect ratio with black bars. It decides on its own: `DrawableSource` follows the `CAMetalLayer`'s window and knows whether it is in full screen. `SetPresentKeepAspect(0|1)` forces it (tests).
- **The mouse** goes through the same rectangle: `macky::present::MapWindowPointToGame(..., keep_aspect, gx, gy)` with `keep_aspect = macky::WindowInNativeFullscreen(window)`. It returns `false` over a bar; the game ignores clicks and the wheel there. `macky::present::ShownRect` gives the rectangle in points.
- **In a window** everything stays as before, pixel for pixel: the image is stretched over the whole drawable and the mouse is mapped the same way (`ctest -R "window_layer|d3d9_bridge"` checks it).
- **On leaving** full screen SDL returns the window to its size and position.

Rectangle: `macky/present_fit.hpp` (`AspectFitRect` in pixels for the backend, `ShownRect` in points for the mouse).

## Direct presentation to the screen ("Direct" in the HUD)

In full screen macOS can send the game's layer to the screen **without going through the compositor** (WindowServer): it is the closest thing to Windows exclusive full screen (one frame less latency, no extra copy). The Metal HUD says so on the presentation mode line: `Direct` or `Composited`. `CGDisplayCapture` is not needed (it breaks Cmd+Tab and it is unclear whether it coexists with Game Mode): it is enough for the layer to meet what macOS requires.

`DrawableSource` (`src/render_core/drawable_source.mm`) does it on the main thread when entering full screen, on a change of size, screen or scale, on returning from Cmd+Tab and every half second while it lasts:

| Condition | How |
|---|---|
| `drawableSize` = the layer's pixels (the screen's) | `convertSizeToBacking(view.bounds)`; the game is scaled on the GPU inside that drawable |
| `contentsScale` = the screen's scale | `window.backingScaleFactor` |
| Opaque content | `layer.opaque = YES` |
| No transform | `layer.transform = identity` |
| Nothing painted around it | AppKit fills the window frame's layer with the background color when SDL's content view is not opaque, and that alone already forces compositing. While the Metal view covers all the content, `backgroundColor` and `contents` are removed from the layers that contain it; on leaving full screen they are restored |

In a window nothing is touched: a window always goes through the compositor.

Sources for the "nothing painted around it" condition (developer reports, not Apple documentation): WoWSilicon issue #25 and mtld3d issue #1123 / PR #1150, which checked the HUD against the private property `-[CAMetalLayer displayCompositingInternalStatus]` (0 = direct). macky-core reads that property **for diagnostics only** (if it exists; otherwise the state stays "unknown"):

- `DrawableSource::DirectState()`: `1` Direct, `0` Composited, `-1` unknown or outside full screen.
- stderr, one line per change: `[present] pantalla completa: Direct (sin compositor)` or `... Composited (estado 0x...)`.
- Development console: counter `present.direct`.

### How to confirm `Direct`

Without opening the game, with the probe (it takes over the screen for a few seconds):

```bash
MTL_HUD_ENABLED=1 build/macky_sonda_pantalla 15
```

Every second it prints whether it is in full screen, the `drawableSize` against the layer's pixels, whether bars remain and `Direct`/`Composited`; at the end, in how many seconds it was `Direct`. The HUD must say the same. `build/macky_sonda_pantalla 10 ventana` is the control: in a window nothing is touched and the state comes out `desconocido` (unknown; it is only measured in full screen); the HUD says `Composited`.

In the game: `MTL_HUD_ENABLED=1`, enter full screen and look at the HUD's presentation mode line (`Direct`) and the log (`[present] pantalla completa: Direct`).

What could leave it `Composited` even if the layer complies (not verified here, it comes from the same reports or from how the compositor works): a window or a notice on top (notifications, the volume control), HDR or screen recording. With the screen locked the state is all ones and is reported as unknown.

## Live verification (Esteban does it)

The game is not opened without his yes. Steps with The Sims 2:

1. Open with the Metal HUD and the development console:
   ```bash
   MTL_HUD_ENABLED=1 MACKY_DEV_CONSOLE=1 build/TheSims2.app/Contents/MacOS/TheSims2 > /tmp/sims2_live.log 2>&1
   ```
   (`MACKY_DEV_CONSOLE=1` or *Help > Development console*.)
2. In a window, already in the game: the image and the mouse look and respond as before. The console shows `present.fullscreen 0` and `present.bars 0`.
3. Green button (or Ctrl+Cmd+F): the window moves to its own Space. The HUD says whether **Game Mode** is active (macOS also announces it with a notification the first time) and, on the presentation mode line, **`Direct`**. The console shows `present.fullscreen 1`, `present.direct 1` and `present.bars 0` (the window is born with the shape of the full-screen area, notch excluded: the image fills the screen). `present.bars 1` only on a screen with a different shape.
4. Click a button near each edge of the image: it must land where the pointer is. A click over a black bar does nothing.
5. Try on a screen with a different shape (an external 16:9 monitor if the Mac is 16:10): black bars on the sides or at top and bottom, never a distorted image.
6. Leave with the green button (it appears when moving the pointer to the top left) or Ctrl+Cmd+F; Esc does not leave, it is a game key. The window returns to its size and everything responds as in step 2.
7. Stretch the window from a corner: it keeps the aspect ratio.
8. Starting in full screen: quit the game while in full screen and open it again: it starts in full screen. With `pantalla_completa=0` in `launch.cfg` (or `MACKY_PANTALLA_COMPLETA=0`) it starts in a window even if it last exited in full screen.

## What it does not cover

- **The loading screen** ("Preparing the game…" (*Preparando el juego*), the boot one) is drawn by the D3D9 demo device (`d3d9_device.cpp`, frozen): in full screen it is stretched over the screen. With the same screen shape the difference is minimal.
- **The CPU path** (`MACKY_PRESENT_CPU=1`) already letterboxed with bars in sims2-mac (`GameViewport`); it did not change.
- **D3D12/DXGI** (`gpu_metal4.mm`) does not keep the aspect ratio yet. It does get the `Direct` adjustment if it presents with `DrawableSource`, but it has not been measured.
- **The notch strip** stays black in full screen: it belongs to macOS (the menu bar appears there when the pointer moves up), not to the game.
- **Verified:** `ctest` (sizes, rectangles, mouse, startup choice; the window outside full screen is not touched) and the probe on a MacBook Pro M4 Pro, macOS 27.3, on Dec 9: window 1604×1008, full screen with a 3600×2260 drawable equal to the layer, no bars, `Direct` in 13 of 14 seconds (the first one is the transition), according to the private property; the HUD was not read in that run. In The Sims 2, step 3 above is still pending.
- **The real area is one point shorter** than frame minus `safeAreaInsets`: 1800×1130 pt (3600×2260 px), not 1131. The shape difference (0.1 %) falls within `SameShape`, so it leaves no bars; that is why the tolerance exists.
- SDL's exclusive full screen (`SDL_SetWindowFullscreen`) is not used: the native one is what turns on Game Mode.
