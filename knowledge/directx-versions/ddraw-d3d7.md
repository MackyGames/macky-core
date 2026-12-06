---
summary: DirectDraw 1-7 and Direct3D 1-7 in macky-core: porting checklist, what x86_ddraw and the Metal presenter implement, known gaps (GetDC, FOURCC, ROPs, no Direct3D 1-7 at all), traps, games using it (sims1-mac, tarzan-mac)
tier: advisory
last_verified: 2026-12-06
review_by: 2027-06-06
sources:
  - publisher: macky-core (src/x86_recomp/x86_ddraw.cpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp
  - publisher: macky-core (include/macky/ddraw_presenter.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp
  - publisher: macky-core (docs/directx-cobertura.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md
  - publisher: macky-core (docs/ddraw-referentes.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md
  - publisher: macky-core (docs/directx-arquitectura.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md
  - publisher: macky-core (KANBAN.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md
  - publisher: macky-core (tools/README.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tools/README.md
  - publisher: tarzan-mac (PLAN.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/tarzan-mac/PLAN.md
  - publisher: sims1-mac (AGENTS.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/sims1-mac/AGENTS.md
  - publisher: sims1-mac (PLAN.md)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/sims1-mac/PLAN.md
---

# DirectDraw and Direct3D 1-7 in macky-core

> Describes macky-core main on 2026-12-06. DirectDraw 2D is real; Direct3D 1-7 (immediate mode) does not exist. The Wine behaviour these rules are compared against is in `knowledge/directx/wine-ddraw.md`. Counts come from `docs/directx-cobertura.md` (2026-11-30); the PENDING comments in `x86_ddraw.cpp` were re-read on main.

## Porting checklist
<!-- tags: topic=graphics,reverse-engineering; platform=macos,windows; concern=compatibility; keywords=checklist, primer paso, nuevo juego, ddraw, direct3d 6, direct3d 7, imports, macky brechas, macky analizar, LoadLibrary, CoCreateInstance -->
- Start with `macky analizar <exe>` and `macky brechas <exe>`; "Implemented" in `brechas` only means a handler exists, and the tool does not see COM calls or `GetProcAddress`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tools/README.md]
- Do not trust the import table for DirectDraw: Sims 1 requests DirectDraw at run time (`CoCreateInstance`, `LoadLibrary`/`GetProcAddress`), so it is absent from the IAT; Tarzan loads `ddraw.dll` dynamically. [sims1-mac: file:///Users/eloboguerrero/GitHub/MackyGames/sims1-mac/AGENTS.md] [tarzan-mac: file:///Users/eloboguerrero/GitHub/MackyGames/tarzan-mac/PLAN.md]
- First decide whether the game is 2D only or also creates a Direct3D device: DirectDraw 2D does not serve a DX6/7 3D game even though its surfaces are real. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- If the game also uses 3dfx Glide, make `glide2x.dll` fail so the game falls back to its DirectDraw / Direct3D 6 path (what Tarzan's plan does). [tarzan-mac: file:///Users/eloboguerrero/GitHub/MackyGames/tarzan-mac/PLAN.md]
- Run the game's surface creation, `SetCooperativeLevel` and `SetDisplayMode` sequence first and read the `PENDING` returns it hits; those are the known gaps listed below. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- When cnc-ddraw, DDrawCompat and Wine disagree with each other or with the game's `.exe`, the `.exe` wins; both referentes target modern Windows, not Win9x/XP behaviour. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]

## What macky-core implements
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=x86_ddraw, DirectDrawSlots, SurfaceSlots, PaletteSlots, ClipperSlots, ddraw_presenter, ddraw_blit, P8, color key, virtual vblank, modo virtual, implementado -->
- DirectDraw, surface, palette and clipper each have one slot-table builder in `src/x86_recomp/x86_ddraw.cpp` (`DirectDrawSlots`, `SurfaceSlots`, `PaletteSlots`, `ClipperSlots`); later versions only append slots, so a method's status holds for every version that has it. `IDirectDraw3` is not implemented. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- Of 100 unique DirectDraw methods (2026-11-30): 55 real, 16 partial, 9 stub that returns OK, 15 stub that returns an error, 5 not registered (71 % real or partial). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- The 2D blitter runs exactly on the CPU (`ddraw_blit.cpp`) and the GPU only composes the final frame. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md]
- Surface memory stays in guest memory; the presenter wraps it as a Metal buffer without copying when pointer and size are page aligned, and copies once into a reusable shared buffer otherwise. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]
- The presenter decodes P8 through a palette, 16-bit surfaces through the `DDPIXELFORMAT` masks and 24/32-bit surfaces, and applies the optional source color key. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]
- The palette lives in its own shared buffer, so `SetEntries` animates colours on the next frame without re-uploading the surface. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]
- Display modes are virtual (any size at 8/16/24/32 bpp), vblank comes from a virtual 60 Hz clock, and `WaitForVerticalBlank` blocks until that clock's vblank. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- Surfaces are never lost: `IsLost` is always false, `TestCooperativeLevel` is always `DD_OK`, and `RestoreAllSurfaces` has nothing to restore. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- `Flip` rotates the chain memory and presents at the virtual vblank, but does not return `DDERR_NOEXCLUSIVEMODE` or `DDERR_SURFACELOST`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]

## Known gaps
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=gaps, brechas, missing, pending, GetDC, ReleaseDC, GDI, FOURCC, DXT, ROP, overlay, IDirect3D, E_NOINTERFACE, direct3d 6, direct3d 7, faltantes -->
- `GetDC` and `ReleaseDC` return `DDERR_UNSUPPORTED` and `GetSurfaceFromDC` returns `DDERR_NOTFOUND`; the GDI shims are stubs, so a game that draws text with GDI on a surface shows nothing. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- `CreateSurface` with a FOURCC pixel format returns `DDERR_INVALIDPIXELFORMAT` and `GetFourCCCodes` reports zero codes, so DXTn surfaces cannot be created. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- `Blt` with a raster operation other than SRCCOPY, BLACKNESS or WHITENESS returns `DDERR_UNSUPPORTED`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- `QueryInterface` on the DirectDraw object answers `E_NOINTERFACE` for `IDirect3D`, 2, 3 and 7, and on a surface for `IDirect3DTexture`/2 and `IDirect3DDevice`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- All 148 unique Direct3D 1-7 methods (devices, viewports, materials, lights, execute buffers, textures, vertex buffers) are "not present" (0 %); a D3D6 game needs the whole path from `CreateDevice` to `DrawPrimitive`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- Direct3D 6/7 is planned directly on `GpuDrawDesc` and is blocked until Phase 0 of `tarzan-mac` and `sims1-mac` closes (Backlog in KANBAN). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/KANBAN.md]
- `DuplicateSurface`, `EnumSurfaces`, `BltBatch`, `StartModeTest`, `EvaluateMode` and every overlay method return `DDERR_UNSUPPORTED`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x86_recomp/x86_ddraw.cpp]
- `Lock` ignores the `DDLOCK_*` flags and never returns `DDERR_SURFACELOST`; `SetCooperativeLevel` does not enforce the Wine flag combinations and has no effect on the window. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- Gamma and colour-control interfaces are not offered by `QueryInterface`, so `IDirectDrawGammaControl` fails. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]

## Traps and symptoms
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility,performance; keywords=presentacion, present, vblank, palette fade, color key, alpha, 32 bpp, pitch, paleta, parpadeo, flicker -->
- `PresentIfPrimary` runs after `Blt`, `BltFast`, `Unlock`, `SetPalette` and `Flip`, and each one ends in a Metal present; a game that draws 200 sprites straight onto the primary presents 200 half-drawn frames. The recommended fix is to mark the primary dirty and present on the next virtual vblank. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- A palette fade done entry by entry presents once per `SetEntries`; cnc-ddraw and DDrawCompat both delay or coalesce that presentation. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- Colour key in 32 bpp must ignore the alpha byte (both referentes mask to `0x00FFFFFF`), and a key override with `high` left at 0 must be normalised to `low`, or nothing is skipped. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- Do not copy the referentes' palette rule (index 0 black and 255 white without `DDPCAPS_ALLOW256`) without checking the original `.exe`; macky-core stores all 256 entries as given. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- Keep stretch sampling at `floor` until a capture of the original exists; the two referentes disagree. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- Surface pitch is computed with 4-byte alignment (a `PENDING` in `PitchFor`); games read `lPitch`, so compare with the original driver's pitch before changing it. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]

## Shaders
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=ddraw_present.metal, metallib, shader lookup, MACKY_DDRAW_METALLIB_PATH, sin shaders -->
- DirectDraw has no game shaders; the only Metal shader is `ddraw_present.metal`, looked up in this order: `$MACKY_DDRAW_METALLIB_PATH`, the compile-time definition of the same name, `macky_ddraw_present.metallib` in the main bundle, then runtime compilation of `$MACKY_DDRAW_METAL_SOURCE`, the source next to `ddraw_presenter.mm` or the embedded copy. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]
- Scaling modes Nearest, Integer and Bilinear only change how the finished frame fits the Mac window; Nearest matches what DirectDraw does when it stretches. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]

## Performance notes
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=nextDrawable, zero copy, bytesNoCopy, presentacion sin copia -->
- Zero-copy presentation needs page-aligned surface pointer and size; otherwise every present copies the surface once. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/ddraw_presenter.hpp]
- Each `PresentToLayer` takes a `nextDrawable` plus a command buffer, and `nextDrawable` blocks to the Mac's refresh rate, so present count is the cost to watch in 2D games. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]

## Further reading
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=referentes, wine ddraw, cnc-ddraw, DDrawCompat, lecturas -->
- Wine's DirectDraw and Direct3D 1-7 behaviour, version by version: `knowledge/directx/wine-ddraw.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- Method-by-method status table for DirectDraw (3.1-3.5) and Direct3D 5-7 (4.1-4.8): `docs/directx-cobertura.md`; cnc-ddraw and DDrawCompat study with a work plan: `docs/ddraw-referentes.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/ddraw-referentes.md]
- Metal side of the same ideas: `knowledge/metal/metal-translation-layers.md`; pipelines and prewarm if a D3D6/7 path is ever built on `GpuDrawDesc`: `knowledge/nx2apple/pipelines-and-prewarm.md`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-arquitectura.md]

## Games using it in MackyGames
<!-- tags: topic=graphics; platform=macos,windows; concern=compatibility; keywords=sims1-mac, tarzan-mac, The Sims 1, Tarzan, Sims.exe, TARZAN.EXE -->
- `sims1-mac` (The Sims 1): DirectDraw; the DirectDraw window and primary surface are step 2 of its plan (milestone: the loading screen shows), and whether it also uses Direct3D is not filled in its analysis (to confirm). [sims1-mac: file:///Users/eloboguerrero/GitHub/MackyGames/sims1-mac/PLAN.md] [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/docs/directx-cobertura.md]
- `tarzan-mac` (Disney's Tarzan, 1999): DirectDraw plus Direct3D 6; it is the test bed for the DirectDraw / DX6 layer. [tarzan-mac: file:///Users/eloboguerrero/GitHub/MackyGames/tarzan-mac/PLAN.md]
