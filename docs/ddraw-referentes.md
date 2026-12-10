# DirectDraw: what to learn from cnc-ddraw and DDrawCompat

Study of two DirectDraw 1–7 compatibility reference projects to decide what to reimplement in `macky-core` (`x86_ddraw.cpp`, `ddraw_blit`, `ddraw_presenter`) for `sims1-mac` and `tarzan-mac`. The public code was read; nothing was run. This document **describes mechanisms**: no code is copied, and no constants without backing evidence.

Date: 2026-11-30. Commits read: `cnc-ddraw` `279a057` (2026-08-30), `DDrawCompat` `4143966` (2026-10-13).

## 0. Decision on one page

Five things to do, in order:

1. **Palette latch and coalesced presentation.** Today every `SetEntries`, `Blt`, `BltFast` and `Unlock` on the primary calls `PresentToLayer` immediately. A palette fade done entry by entry, or a game that draws straight to the primary, presents hundreds of half-drawn frames. Mark "dirty" and present on the next vblank of the virtual clock (`x86_ddraw.cpp: WaitVblank`/`PresentIfPrimary`). It is what both reference projects do, with a render thread (cnc-ddraw) or a "present delay" (DDrawCompat).
2. **Fix the color key.** Two concrete bugs in `ddraw_blit.cpp`/`x86_ddraw.cpp: Blt`: (a) at 32 bpp the alpha is compared (`PixelMask`), and both reference projects mask to `0x00FFFFFF`; (b) in `DDBLT_KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` the `[low, high]` range is not normalized: if the game only fills `low` and leaves `high = 0`, the range is empty and nothing is skipped. cnc-ddraw raises `high` to `low` when `high < low`.
3. **Implement `GetDC`/`ReleaseDC` for real (minimum viable).** Today they return `DDERR_UNSUPPORTED` and the GDI shims are stubs with a fake `HDC` (`0x6C30`). In the original DirectDraw, `GetDC` works on any surface. Both reference projects solve it with a real DC over the surface's memory and mark the primary as dirty in `ReleaseDC`. Recommended path: a table of virtual DCs + CoreGraphics/CoreText, round-trip conversion at P8/16/24 bpp (section 2). Priority depends on the import scan of the `.exe`s (Phase 0).
4. **Palette: reserve 0 and 255 without `DDPCAPS_ALLOW256`, and a consistent `GetEntries`.** cnc-ddraw forces index 0 to black and 255 to white when the palette was not created with `DDPCAPS_ALLOW256`. `macky-core` stores the 256 entries as they are. **Do not enable it without checking it against the original `.exe`** (fidelity rule): it is recorded as a candidate gap.
5. **Vsync and virtual mode are already well on track; close the details.** Honor `DDFLIP_INTERVAL2..4` (wait N−1 extra vblanks), complete `GetCaps` (`DDCAPS_CANCLIP`, `CANBLTSYSMEM`, `CANCLIPSTRETCHED`, `DDCKEYCAPS_SRCBLTCLRSPACE`, `DDPCAPS_PRIMARYSURFACE`), and keep stretch sampling at `floor` until there is a capture (the two reference projects **disagree**, see 4.4).

## 1. The reference projects: what they are and their licenses

| | cnc-ddraw | DDrawCompat |
|---|---|---|
| Repo | `FunkyFr3sh/cnc-ddraw` | `narzoul/DDrawCompat` |
| License | **MIT** (`LICENSE`). Includes third-party code with its own licenses (`lodepng`, `detours`, GLSL shaders) | **BSD Zero Clause** (`LICENSE.txt`, README). Binary releases before 0.3.0 had a different license, not relevant to reading the code |
| Approach | **Reimplements** all of `ddraw.dll`: surfaces in its own memory (DIB sections), a render thread with GDI/OpenGL/Direct3D 9, the palette is applied at render time | **Wraps** the real `ddraw.dll`: hooks the vtables and fixes things around it (Windows' HEL/driver do the work) |
| Closeness to `macky-core` | High: same model (surfaces in RAM, palette in a shader, own scaling) | Medium: its patches reflect the behavior of **modern Windows** `ddraw`, not that of Win9x/XP |
| Where to look | `src/ddsurface.c`, `dd.c`, `ddpalette.c`, `blt.c`, `render_d3d9.c`, `ddclipper.c` | `DDraw/Surfaces/PrimarySurfaceImpl.cpp`, `DDraw/RealPrimarySurface.cpp`, `DDraw/DirectDrawPalette.cpp`, `DDraw/Blitter.cpp`, `Gdi/Palette.cpp` |

**Be careful with authority.** The `AGENTS.md` rule says: original executable, then its data, then the manual, then reimplementations. Both reference projects are reimplementations/patches for modern Windows. When they disagree with each other or with what the `.exe` does, the `.exe` wins. Everything below is a candidate to verify, not truth.

## 2. 8-bit palettes

### What the reference projects do
- **cnc-ddraw** (`ddpalette.c: ddp_SetEntries`, `dd_CreatePalette`): the palette stores the 256 entries in two copies (BGR and RGB). If the palette was **not** created with `DDPCAPS_ALLOW256`, it forces `entry[0] = black` and `entry[255] = white` on every `SetEntries`. If the palette belongs to the active primary, it sets `palette_updated` and wakes the render thread. `ddp_GetEntries` returns `peFlags = 0`. The primary's palette is applied at presentation (a 256×1 palette texture in `render_d3d9.c`, uploaded only if `palette_updated`).
- **cnc-ddraw** (`ddsurface.c: dds_SetPalette`): `DDERR_INVALIDPIXELFORMAT` if the surface is not 8 bpp; the primary's palette change is done inside the global critical section.
- **DDrawCompat** (`DDraw/DirectDrawPalette.cpp: SetEntries`, `waitForNextUpdate`): if the palette belongs to the primary, it **limits updates to 5 per millisecond** (`Sleep(1)` when exceeded) and then calls `PrimarySurface::updatePalette()`, which schedules a presentation. Reason: games that animate the palette with one `SetEntries` per entry.
- **DDrawCompat** (`Gdi/Palette.cpp`): models the system palette (20 static colors: indices 0–9 and 246–255, `SYSPAL_STATIC`) for windowed mode. It only matters when emulating GDI with a palette in a window, which is not our case (always "virtual fullscreen" mode).

### What `macky-core` does today
- `x86_ddraw.cpp: CreatePalette`/`PaletteSlots`: stores `entries[256]` with their `peFlags` as they are; `GetEntries` returns them as they are; `DDPCAPS_8BITENTRIES` supported.
- `SetEntries` → `PresentPaletteOwners` → `PresentPaletteChange` → `SyncPresenterPalette(force)` + **immediate** `PresentToLayer`. The palette lives in a shared `MTLBuffer` (`ddraw_presenter.mm: SetPalette`), without re-uploading pixels. This is the right design.
- There is no `DDPCAPS_ALLOW256`, no rate limiting, no latch to the vblank.

### Gap
1. Every `SetEntries` presents a frame. A 256-call fade generates 256 presentations and one `nextDrawable` each (blocking at the Mac display's rate, not the game's virtual clock).
2. Reserving 0/255 without `ALLOW256`: not modeled (see below for why it is doubtful).
3. Palette on an 8 bpp surface that is not the primary (offscreen): storing a palette is valid, but `GetDC` (section 3) needs the primary's palette when the surface has none. cnc-ddraw does this in `dds_GetDC`.

### Recommendation
- **R-PAL-1 (P0): palette latch.** `SetEntries`/`SetPalette` only update the copy and set `palette_dirty`; presentation happens on the next virtual vblank (or on the next `Flip`/`Unlock`/`Blt`, whichever comes first). It is what the hardware does: the palette (RAMDAC) changes between frames. It covers fades and avoids DDrawCompat's artificial limit.
- **R-PAL-2 (P1): reserve 0/255.** Record it in `sintomas.md` as a candidate gap. Before implementing it, check in `sims1-mac` and `tarzan-mac` whether they create the palette with `DDPCAPS_ALLOW256`. If they do, it is not needed. If not, verify it in the `.exe` or with a capture before forcing anything.
- **R-PAL-3 (P1): effective palette for surfaces without a palette.** A function `EffectivePalette(surface)` = the surface's own, or the visible primary's, or gray. `GetDC` will use it, and a future 8→32 Blt if needed.
- Test: `test_ddraw_presenter` with 256 consecutive `SetEntries` and a `Stats().frames` counter ≤ 1 per vblank.

## 3. `GetDC`/`ReleaseDC` and GDI on surfaces

### What the reference projects do
- **cnc-ddraw** (`ddsurface.c: dds_GetDC`/`dds_ReleaseDC`): every surface is a **DIB section** with its own `HDC`. At 8 bpp, `GetDC` copies the palette into the DIB color table (`SetDIBColorTable`) using the surface's palette or, if it has none, the primary's. It saves the DC state with `SaveDC` and restores it with `RestoreDC` in `ReleaseDC` (except with `DDSCAPS_OWNDC`). `ReleaseDC` on the primary marks the surface as updated and wakes the renderer, unless there was a flip or blt less than 100 ms ago (`FLIP_REDRAW_TIMEOUT`) on a primary with a flip chain.
- **cnc-ddraw** (`dds_Blt`): when the format does not match (or it is 24 bpp, or a stretch onto the same surface) it falls back to GDI (`GdiTransparentBlt`/`StretchBlt` between the surfaces' DCs).
- **cnc-ddraw** (`dds_Unlock`): tricks for games that mix **child GDI windows** (Battle.net dialogs in Warcraft II/Diablo, one case in Star Trek Armada) with the primary: they copy the window's region to the primary with `GdiTransparentBlt`, using a palette index as the transparent color. These are game patches; we do not want them generic.
- **DDrawCompat** (`DDraw/Surfaces/SurfaceImpl.cpp: GetDC/ReleaseDC`): uses the real `GetDC`, **except at 24 bpp**: there it goes through an auxiliary 32 bpp surface (`m_dcSurface`): on `GetDC` it converts 24→32 and hands out that DC; on `ReleaseDC` it converts 32→24 and copies back. It also releases DirectDraw's "DDThreadLock" while the game holds the DC (so GDI does not block) and takes it back in `ReleaseDC`. Before `GetDC` and `Lock`, `waitForFlip` waits for a pending flip to finish.
- **DDrawCompat** (`Gdi/*`): emulates **all of GDI/USER32** for the window (title bar, scrollbars, cursors, carets, fonts) so that windows and menus coexist with a fullscreen primary. It is far more than we need.

### What `macky-core` does today
- `x86_ddraw.cpp` slot 17 `GetDC` → `DDERR_UNSUPPORTED` and writes `NULL`; slot 26 `ReleaseDC` → `DDERR_UNSUPPORTED`; `GetSurfaceFromDC` is also "PENDING".
- `x86_shims_win32_ui.cpp`: `GetDC` returns a constant handle, `CreateCompatibleDC` always returns `0x6C30`, `ReleaseDC` does nothing. `CreateCompatibleBitmap`, `CreateDIBSection`, `StretchBlt` and `SelectObject` exist but with no real DC behind them. `TextOut`, `SetDIBColorTable`, `BitBlt` and fonts are not registered.

### Gap
Any text or cursor the game paints with GDI on a surface (debug HUD, menu text in games that do it with `TextOut`, error messages) fails today or does not paint. In the original, `GetDC` on a system/video memory surface always works.

### Recommendation (P1, raise to P0 if the `.exe` import scan shows `TextOut*`/`GetDC`)
- **R-GDI-1: virtual DC per surface.** A table `HDC → {surface, DC state}` in `macky-core`. `GetDC` returns a real `HDC` from that table (never `NULL`); `ReleaseDC` marks the surface dirty and, if it is the visible primary, triggers `PresentIfPrimary` with the coalescing rule from section 4.1. Never use `DDERR_UNSUPPORTED` as the final answer: the original does not return it.
- **R-GDI-2: rasterizer.** Two options; I would choose **the first**:
  1. **CoreGraphics/CoreText on a 32 bpp `CGBitmapContext`.** In: convert the surface (P8 with the effective palette, RGB565/555, 24 bpp) to a temporary BGRA buffer; out: convert back (at P8 mapping to the nearest palette color, which is what GDI does with an 8 bpp DIB). It is exactly DDrawCompat's 24 bpp pattern, generalized.
  2. Our own mini-GDI (bitmap fonts). More control but much more code. No.
  Only the subset the `.exe`s import is implemented (`TextOutA`, `ExtTextOutA`, `SetTextColor`, `SetBkMode`, `SelectObject`, `CreateFontA`, `FillRect`, `BitBlt`/`StretchBlt`, `GetTextExtentPoint32A`).
- **R-GDI-3: cursors.** The game's mouse cursor is a system cursor: `SetCursor`/`ShowCursor` must end up in `NSCursor` (today they are stubs). Cursors the game draws by hand on the surface need nothing. Do not copy the emulation in `Gdi/Cursor.cpp`.
- **R-GDI-4 (do not do):** emulating child GDI windows on the primary (cnc-ddraw's `dds_Unlock` tricks). Only if a specific game asks for it, and as a patch for that game.
- Test: `test_ddraw` with `GetDC`→`SetPixel`/fill→`ReleaseDC` at P8 (the palette is respected) and 16 bpp; compare the resulting pixel.

## 4. Presentation, vsync, scaling and display mode

### 4.1 When to present (the most important gap)

**What the reference projects do**
- **cnc-ddraw**: `Blt`/`Unlock`/`ReleaseDC`/`Flip` on the primary set `surface_updated` and wake a **render thread** that presents at its own pace. If the primary has a flip chain (`DDSD_BACKBUFFERCOUNT`), `Blt`/`Unlock`/`ReleaseDC` do **not** redraw as long as there was a `Flip` in the last 100 ms (`FLIP_REDRAW_TIMEOUT`): that way a menu that mixes flips and direct blits does not flicker with half frames.
- **DDrawCompat** (`RealPrimarySurface.cpp: scheduleUpdate`, `scheduleUpdateWithPresentDelay`, `getMaxPresentDelay`): presentation is **delayed by up to N ms** (10 by default, up to 50) after a `Lock`/`GetDC`/`Blt` on the primary, so the game finishes drawing the frame before it is shown. `auto` mode: it only kicks in when accesses of this kind were detected in the last 500 ms. `Flip` presents immediately with `flip()` (`getFlipInterval` respects `DDFLIP_NOVSYNC` and `INTERVAL2..4`).
- Both: `WaitForVerticalBlank` flushes what is pending (DDrawCompat: `setUpdateReady` + `flush`) before waiting.

**What `macky-core` does**: `PresentIfPrimary` is called in `Blt`, `BltFast`, `Unlock`, `SetPalette` and `Flip`, and every call with a presenter ends in `PresentToLayer` (one `nextDrawable` + one command buffer). There is no coalescing, no distinction between a primary with a chain and a simple one, and no 100 ms rule.

**Gap**: a game that draws sprites straight to the primary with 200 `Blt`s presents 200 incomplete frames, and every `nextDrawable` blocks at the Mac's refresh rate.

**Recommendation R-PRES-1 (P0)**: presentation **on the virtual vblank**. `PresentIfPrimary` only sets `present_dirty`. A single point presents: on `Flip` (immediately, as today), on `WaitForVerticalBlank`/`GetVerticalBlankStatus`, and, for the "draw directly to primary" mode, when crossing the next vblank of the virtual clock (`kFrameMicros`). cnc-ddraw's rule for primaries with a chain: Blt/Unlock/ReleaseDC do not mark dirty if there was a Flip in the last 100 ms. Measure: `Stats().frames` per second ≤ 60 and zero intermediate frames.

### 4.2 Vsync, `Flip` and `WaitForVerticalBlank`

**Reference projects**
- cnc-ddraw (`dd.c: dd_WaitForVerticalBlank`) **does not wait for the real vblank**: it is a frame limiter (a `tick_length` timer), configurable. `dd_GetVerticalBlankStatus` fakes a vblank every ≥16 ms with `GetTickCount`. `dds_Flip` swaps the surface pointers in the chain (and optionally clears the buffer: `flipclear`) and waits for the vblank only with `DDFLIP_WAIT` and the right limiter. The renderer uses `D3DPRESENT_INTERVAL_ONE`/`IMMEDIATE` depending on `vsync`.
- DDrawCompat: `flip()` with `getFlipInterval`: `DDFLIP_NOVSYNC`→0; `DDFLIP_INTERVAL2..4`→ wait N−1 extra presentations before the flip; otherwise 1. It has its own FPS limiter (`FLIPSTART`/`FLIPEND`) that measures from a fullscreen Blt or a Flip. `Flip` fails with `DDERR_NOEXCLUSIVEMODE` if not fullscreen. If the primary is in system memory, the flip is emulated with a `Blt` from the back buffer to the primary and `NOVSYNC`.

**`macky-core`**: already models a **60 Hz virtual clock with 525 lines** (`kFrameMicros = 16667`, `kVisibleLines = 480`): `WaitVblank` sleeps until the start/end of the vblank, `GetScanLine` and `GetVerticalBlankStatus` use the same lines, `Flip` waits for the vblank unless `DDFLIP_NOVSYNC`. It is **better** than cnc-ddraw's `GetTickCount` (deterministic, independent of the Mac). `GetFlipStatus` is always `DD_OK`; `Flip` fails with `DDERR_SURFACEBUSY` if there are locks.

**Gap**
- `DDFLIP_INTERVAL2..4` ignored.
- `Flip` blocks after presenting; the original returns right away when `DDFLIP_WAIT` is absent. With a virtual clock the cost is only in time, acceptable. Document it as a deviation.
- The virtual clock and the Mac's real refresh rate (60/120 Hz ProMotion) are independent: `nextDrawable` may block at 120 Hz and drift. `CAMetalLayer.displaySyncEnabled`/`maximumDrawableCount` should be set and documented (today they are not touched in `ddraw_presenter.mm`).

**Recommendation**
- **R-VSYNC-1 (P2):** honor `DDFLIP_INTERVAL2..4` (vblank count in `WaitVblank`, N−1 extra rounds). It costs 5 lines.
- **R-VSYNC-2 (P1):** present through a queue of a single pending frame (latest-wins) toward the layer; the virtual clock drives the game and the layer follows the Mac. It is part of R-PRES-1.
- **R-VSYNC-3 (P2):** if a game uses neither vsync nor `Flip` (a `Lock`/`Unlock` loop with no wait), add a limiter at 60 presentations/s, not on the game logic. cnc-ddraw does it in `Unlock`/`Blt` (`util_limit_game_ticks`). Only enable it if Phase 0 shows this pattern.

### 4.3 Scaling, window and `SetDisplayMode`

**Reference projects**
- cnc-ddraw (`dd.c: dd_SetDisplayMode`): the game's resolution (`g_ddraw.width/height/bpp`) is **virtual**; the renderer uses another size (`render.width/height`). In real fullscreen it tries `ChangeDisplaySettings(CDS_TEST)` with the requested resolution, then without scaling, then 2×, then one with the same aspect ratio; that is, its resolution change is exactly what we do **not** want on the Mac. With `windowed`/`fullscreen` it does a "borderless window" that scales without changing the desktop resolution. It supports Alt+Enter, centering the window and adjusting the mouse (`adjmouse`) to the game's space.
- DDrawCompat: windowed/borderless/fullscreen mode (`FullscreenMode`), virtual screen resolution and scaling filters (`DisplayFilter`, `ResolutionScale`).

**`macky-core`**: the mode is **virtual**: `SetDisplayMode` accepts any size and 8/16/24/32 bpp (`x86_ddraw.cpp: set_mode`), the primary has the mode's size, and the presenter scales to the layer with `ScalingMode::{Nearest,Integer,Bilinear}`. `EnumDisplayModes` lists 640×480, 800×600 and 1024×768 at 8/16/32 plus the Mac's desktop. It matches what the reference projects do, without their real resolution change. `SetCooperativeLevel` validates `EXCLUSIVE`↔`FULLSCREEN` and stores `hwnd`/flags.

**Gap**
- The mouse: `GetCursorPos`/`ClipCursor` must answer in the virtual mode's space (cnc-ddraw: `adjmouse`). Today `GetCursorPos` is a `user32` shim of our own; we need to check that it already converts window → virtual mode.
- Alt+Tab / Cmd+Tab: in the original, losing focus in exclusive mode **loses the surfaces** (`DDERR_SURFACELOST`) and the game calls `Restore`. `macky-core` never loses surfaces (`IsLost`→`DD_OK`). It is simpler and safer; we only need to make sure the game receives `WM_ACTIVATEAPP`, which belongs in `user32`.
- Primary in "windowed" mode (`DDSCL_NORMAL`): in the original it is the whole desktop. Here `CurrentMode()` returns the Mac's desktop at 32 bpp before `SetDisplayMode`. For the two games (fullscreen with `SetDisplayMode`) it does not matter.

**Recommendation**
- **R-MODE-1 (P1):** document the deviations in each game's `AGENTS.md` (virtual mode, blocking `Flip`, surfaces never lost).
- **R-MODE-2 (P1):** `Integer` as the default scaling when the integer factor fits in the window (640×480 → ×2 on Retina) and `Bilinear` only as a user option; it is cnc-ddraw's and DDrawCompat's choice to keep pixels crisp for 8-bit games.
- **R-MODE-3 (P1):** verify the mouse coordinate conversion (window, scale, black bars) with a test that draws its own cursor.

### 4.4 Stretch sampling (contradictory evidence)

- cnc-ddraw (`blt.c: blt_stretch`): `src = floor(i * src_w / dst_w)` (corner). **Same as `macky-core`** (`ddraw_blit.cpp: MapAxis`).
- DDrawCompat (`DDraw/Blitter.cpp: blt`): 16.16 fixed point with `offset = delta/2`, i.e. **pixel center** `floor((i + 0.5) * src_w / dst_w)`.
- For an integer ×2 **it makes no difference**; it differs in reductions (×0.5 takes even vs odd columns) and in non-integer factors. The `PENDING` comment in `ddraw_blit.cpp` already anticipates it.
- **Recommendation R-BLIT-1 (P2): do not change.** Keep `floor` and the `PENDING`. If `sims1-mac` or `tarzan-mac` do not stretch outside ×1 or ×2, the issue does not exist. Resolve it with a capture of the original if it shows up.

## 5. Blt/BltFast: color key, ROPs, mirroring, clipping, memory and pitch

### What the reference projects do
| Topic | cnc-ddraw | DDrawCompat | `macky-core` today |
|---|---|---|---|
| 32 bpp color key | compares `& 0x00FFFFFF` (`blt.c: blt_colorkey`) | mask `0x00FFFFFF` (`Blitter.cpp: blt`) | compares all 32 bits (`PixelMask`) |
| Color key as a range | yes (`low..high`), and if `high < low`, `high = low` (`dds_Blt`) | a single value (`srcCk`, `dstCk`) | range; in `KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` it does not normalize `high` |
| 24 bpp | not implemented in Blt/ColorFill (falls back to GDI) | `UInt24` in `colorFill` | rejects 24 bpp (`ValidView`) |
| ROPs | not handled (assumes SRCCOPY) | delegated to the real `ddraw` | `BLACKNESS`, `WHITENESS` and `SRCCOPY`; the rest `DDERR_UNSUPPORTED` |
| Mirroring | `DDBLTFX_MIRROR*` in `blt_colorkey_mirror_stretch` | negative sign in `srcWidth/srcHeight` | yes, both axes |
| Clipper with a list | walks `GetClipList` and does one Blt per rectangle; scales the source rectangle per rectangle (`dds_Blt`) | passes to the real `ddraw` | region per rectangle in `BlitSurface` (`DestRegions`) |
| Clipper with an `HWND` | ignores it (no clipping) | converts the window's region | no list → no clipping |
| Rectangle outside the surface without a clipper | **clips silently** (clamp) | decided by the real `ddraw` | `DDERR_INVALIDRECT` (same as the original, according to the SDK) |
| Overlap (scroll) | `blt_overlap` | `doOverlappingBlt` | prior copy of the source, regardless of order |
| Pitch | aligned to 8 bytes (`(w*bpp+63)&~63`) | the driver's | aligned to 4 bytes (`PitchFor`, `PENDING`) |
| User surface (`DDSD_LPSURFACE`) | yes (`custom_buf`) | yes | yes (`SetSurfaceDesc`) |
| `Lock` | ignores flags, optional lock per surface; `GetSurfaceDesc` + pointer to the rectangle | waits for a pending flip (`waitForFlip`) and delegates | lock count, validated rectangle, `Flip` fails with `SURFACEBUSY` |

### Gaps
1. **32 bpp color key with alpha** (both reference projects mask out the alpha). If a 32 bpp sprite carries non-zero alpha in the key color, today it is not skipped. It is safe and cheap to fix, and the evidence comes from both reference projects.
2. **`high` not normalized** in the `DDBLTFX` overrides.
3. **Incomplete caps**: `WriteCaps` advertises `BLT`, `BLTSTRETCH`, `PALETTE`, `COLORKEY`, `BLTCOLORFILL` and only `SRCBLT|DESTBLT` for color keys. Missing are `DDCAPS_CANCLIP`, `CANCLIPSTRETCHED`, `CANBLTSYSMEM`, `DDCKEYCAPS_SRCBLTCLRSPACE` and `DDPCAPS_PRIMARYSURFACE`, which cnc-ddraw (`dd.c: dd_GetCaps`) does advertise (`dwPalCaps` and `dwCaps2 = NOPAGELOCKREQUIRED|WIDESURFACES` too). A game that queries caps before using a clipper or a clipped stretch may take another path.
4. **Lock/`Flip` without `DDERR_WASSTILLDRAWING`**: not needed; the flip is synchronous.
5. **ROPs other than SRCCOPY**: neither reference project implements them in its blitter. Keep `DDERR_UNSUPPORTED` until an `.exe` uses them (rule: do not invent).
6. **Blt between different formats**: `macky-core` fails with `DDERR_INVALIDPARAMS`; cnc-ddraw falls back to GDI (conversion). Verify with the original which code it returns when the conversion does not exist before touching it.

### Recommendation
- **R-BLT-1 (P0):** mask `0x00FFFFFF` in 32 bpp color key comparisons (source and destination) in `ddraw_blit.cpp`, and the same in the presenter's color key (`src/render_core/shaders/ddraw_present.metal: ddraw_keyed`, which today compares the full raw value).
- **R-BLT-2 (P0):** normalize `high = max(high, low)` in `Blt`'s `KEYSRCOVERRIDE`/`KEYDESTOVERRIDE` and in the surface's `GetColorKey`/`SetColorKey`. Test: `DDCOLORKEY{low=5, high=0}`.
- **R-BLT-3 (P1):** complete `WriteCaps` with the caps above, only those the code actually supports (clipper, clipped stretch, blit from system memory yes; no overlays).
- **R-BLT-4 (P2):** 24 bpp in `BlitSurface`/`ColorFill` if some game asks for it (DDrawCompat covers it with a 3-byte type). `SetDisplayMode` and the presenter accept 24 bpp (`ValidBpp`), but `ValidView` in `BlitSurface` rejects it: a minor inconsistency.
- **R-BLT-5 (P2):** keep rejecting rectangles outside the surface without a clipper (SDK behavior) but **log the first failure** (`stderr`), as is already done with the presenter's rejection; the reference projects clip silently, so if a game "works with cnc-ddraw and fails here" because of this, the log shows it.

## 6. Known quirks of the era

A list of what the reference projects fix with game patches or options. It notes **which ones concern our two games**: until Phase 0 confirms, none is enabled.

| Quirk | Source | Applies to macky | Decision |
|---|---|---|---|
| The game asks for system memory surfaces and then requires `DDSCAPS_VIDEOMEMORY` in `GetCaps`/`GetSurfaceDesc` | cnc-ddraw `tshack` (`ddsurface.c: dd_CreateSurface`) | `macky-core` already adds `VIDEOMEMORY|LOCALVIDMEM` unless `SYSTEMMEMORY` is explicit (`x86_ddraw.cpp: CreateSurface`) | Nothing |
| The game color-fills the primary but draws into the back buffer | cnc-ddraw (KKND Xtreme patch in `dds_Blt`) | Only if Phase 0 shows a `COLORFILL` to a primary with a chain | No |
| The game asks for a mode the driver does not list, or with a width not a multiple of 8 | cnc-ddraw `stronghold_hack`, `dd_EnumDisplayModes` | `EnumDisplayModes` already lists the classic modes; `SetDisplayMode` accepts everything | Nothing |
| `SetCooperativeLevel` returns `DDERR_NOEXCLUSIVEMODE` per game | cnc-ddraw `tlc_hack` | No | No |
| GDI windows on top of the primary (Battle.net dialogs, Armada) | cnc-ddraw `dds_Unlock` | No | No (section 3, R-GDI-4) |
| Alt+Tab loses the surface and the game does not restore it | DDrawCompat `AltTabFix`, `RestoreAllSurfaces`; cnc-ddraw `noactivateapp` | `macky-core` never loses surfaces | Nothing |
| Games that call `SetEntries` thousands of times per second | DDrawCompat `waitForNextUpdate` | Yes, see R-PAL-1 | Do it |
| Games without vsync that use 100 % of the CPU | cnc-ddraw limiter (`util_limit_game_ticks`) | Possible | R-VSYNC-3 |
| Unaligned surfaces / pitch different from expected | DDrawCompat `unalignedsurfaces`; cnc-ddraw pitch at 8 bytes | `PENDING` in `PitchFor` (4 bytes) | Look at the original driver's real pitch in a capture before changing; games read `lPitch` |
| `GetDC` at 24 bpp not supported by the backend | DDrawCompat `m_dcSurface` | Yes if there is 24 bpp | Part of R-GDI-2 |
| `DDSCAPS_OWNDC`: DC persistent across `GetDC`/`ReleaseDC` | both reference projects (`SaveDC`/`RestoreDC` depending on the flag) | With R-GDI-1 | Respect it: do not save/restore DC state if the surface has `OWNDC` |

## 7. What to leave out

- **Full emulation of USER32/GDI windows** (DDrawCompat `Gdi/*`): it is not DirectDraw.
- **cnc-ddraw's OpenGL/D3D9/GDI renderers and libretro shaders**: we already have Metal with the palette in a shader and scaling.
- **Real change of the desktop resolution** (`ChangeDisplaySettings`): never on the Mac.
- **Overlays, `GetGammaRamp` and `IDirectDrawGammaControl`**: they do not appear in the target games; `macky-core` returns `DDERR_NOTAOVERLAYSURFACE`. Revisit if Phase 0 finds them.
- **Per-game patches** (Warcraft II, KKND, MGS, Stronghold, Carmageddon…): not imported. One of our games with a similar problem is studied with its own `.exe`.

## 8. Suggested work plan

| Priority | Item | File(s) | Test |
|---|---|---|---|
| P0 | R-PAL-1 palette latch and R-PRES-1 presentation on virtual vblank | `x86_ddraw.cpp` (`PresentIfPrimary`, `PresentPaletteOwners`, `WaitVblank`) | `test_ddraw_presenter`: 256 `SetEntries` ⇒ ≤ 1 frame; 200 `Blt`s to the primary ⇒ ≤ 1 frame per vblank |
| P0 | R-BLT-1 and R-BLT-2 color key | `ddraw_blit.cpp`, `x86_ddraw.cpp: Blt`, `shaders/ddraw_present.metal` | `test_ddraw_blit`: 32 bpp with different alpha; `DDCOLORKEY{5,0}` |
| P1 | R-GDI-1/2 `GetDC`/`ReleaseDC` with a virtual DC | `x86_ddraw.cpp`, `x86_shims_win32_ui.cpp` (+ possible new DC module) | `test_ddraw`: `GetDC`→fill→`ReleaseDC` at P8 and 16 bpp; text with CoreText |
| P1 | R-BLT-3 caps; R-MODE-1/2/3 | `WriteCaps`; each game's docs; presenter | `test_ddraw` (caps); mouse test in virtual mode |
| P1 | R-PAL-2/3 effective palette and 0/255 reservation | `x86_ddraw.cpp` | After verifying against the `.exe` |
| P2 | R-VSYNC-1/3, R-BLT-4/5, R-BLIT-1 | `WaitVblank`, `ddraw_blit.cpp` | When Phase 0 asks for it |

## 9. What still lacks evidence (questions for the `.exe`)

Until there is a Phase 0 analysis of `sims1-mac` (`docs/analisis.md` is empty in the API/resolutions row) and of `tarzan-mac`, these questions remain **open** and are not answered by the reference projects:
1. Do the two games create palettes with `DDPCAPS_ALLOW256`? Do they use 8 bpp or 16 bpp in game? Do they animate the palette?
2. Do they import `GetDC`, `TextOutA` or `CreateFontA` (or call `IDirectDrawSurface::GetDC`)?
3. Do they draw directly to the primary or with a flip chain? Do they wait for the vblank?
4. Do they `Blt` with a non-integer stretch, `BltFast` with a color key, ROPs other than SRCCOPY, or mirroring?
5. `Lock` with specific `DDLOCK_*` flags? Do they read `lPitch` or assume `width × bpp`?
6. Does the game expect lost surfaces (`DDERR_SURFACELOST`) in any flow?

Each answer must be recorded with evidence (a `0x…` address or a capture) in the game's `docs/analisis.md`, as `AGENTS.md` requires.
