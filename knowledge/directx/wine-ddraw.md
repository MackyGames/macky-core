---
summary: How Wine's ddraw implements DirectDraw 1-7 and Direct3D 1-7 immediate mode: per-version vtables over one object, Flip as texture renaming, Blt and clipper walk, color fill as clear, GetDC and front-buffer update, cooperative level rules, vblank stubs, D3D device creation rules and FPU control word
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: Wine (dlls/ddraw/ddraw.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c
  - publisher: Wine (dlls/ddraw/surface.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c
  - publisher: Wine (dlls/ddraw/device.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c
  - publisher: Wine (dlls/ddraw/palette.c and clipper.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/clipper.c
  - publisher: Wine (include/ddraw.h)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/include/ddraw.h
---

# Wine ddraw: DirectDraw and Direct3D immediate mode

> Facts about Wine commit 23d161d8c6b7 (read-only). What macky-core lacks relative to it is in `docs/directx-cobertura.md`, not here.

## Object model and versions
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=ddraw, directdraw, versiones, vtable, IDirectDraw7, IDirectDraw3, interfaces, hilos delgados, thunks -->
- Wine gives each DirectDraw version its own vtable over one shared object: `ddraw7_vtbl`, `ddraw4_vtbl`, `ddraw2_vtbl`, `ddraw1_vtbl`, and there is no `IDirectDraw3` vtable. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L4727-L4836]
- IDirectDraw7 does not derive from IDirectDraw4 and the header documents it as not interchangeable with earlier interfaces. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/include/ddraw.h#L1796-L1800]
- Surface versions 1, 2, 3, 4 and 7 each have a vtable in surface.c. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L5813-L6024]
- Older-version methods forward to the newest or oldest shared implementation instead of duplicating logic: `ddraw_surface2/3/4/7_Flip` all call `ddraw_surface1_Flip`, because FRAPS hooks the version 1 method and expects it to run. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1409-L1415]
- Surface `Lock` checks the `DDSURFACEDESC` size for the interface version (108 or 124 bytes) and returns `DDERR_INVALIDPARAMS` when it does not match. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1196-L1210]
- `Lock` on a lost surface returns `DDERR_SURFACELOST` before touching memory. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1210-L1217]

## Flip and the front buffer
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=flip, front buffer, primary surface, cadena de flipping, GDI, exclusive mode, DDERR_NOEXCLUSIVEMODE, update_frontbuffer -->
- `Flip` fails with `DDERR_NOTFLIPPABLE` unless the surface is `DDSCAPS_FRONTBUFFER` or overlay and also `DDSCAPS_FLIP`, or when the target is the surface itself. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1409-L1425]
- `Flip` on a lost surface returns `DDERR_SURFACELOST`; on the primary it requires `DDSCL_EXCLUSIVE` and otherwise returns `DDERR_NOEXCLUSIVEMODE`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1425-L1440]
- `Flip` swaps the underlying textures along the chain found with `GetAttachedSurface(DDSCAPS_FLIP)` (the COM objects stay put); an explicit target must be on the same chain or the call returns `DDERR_NOTFLIPPABLE`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1441-L1520]
- Flip flags other than `NOVSYNC` and `INTERVAL2..4` are ignored with a FIXME; the swap interval comes from those flags. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1500-L1518]
- Only a flip of the primary surface presents; the other surfaces return `DD_OK` after swapping. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1514-L1520]
- `ddraw_surface_update_frontbuffer` pushes primary-surface contents to the window and is called after Flip, Unlock, palette `SetEntries` and a Blt whose destination is the primary; with `read = TRUE` it first pulls the window contents (before `GetDC` or a Blt that reads the primary). [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L73-L100]
- Wine documents that in exclusive mode GDI draws go to the original front buffer while DirectDraw draws go to the current one, so the swap chain cannot be presented through the window when a popup covers it (Deer Hunter). [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L100-L130]
- `Unlock` unmaps the texture and, on the primary, updates the front buffer for the rect saved at `Lock`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1297-L1312]

## Blt, BltFast and fills
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=blt, bltfast, color fill, color key, clipper, DDBLT, stretch, relleno de color, recorte -->
- A `DDBLT_COLORFILL` or `DDBLT_DEPTHFILL` blit is not a blit: it becomes a clear of the render target or the Z buffer (a sysmem clear for `DDSCAPS_SYSTEMMEMORY` surfaces), after converting the fill value with the surface pixel format and palette. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1571-L1596]
- Other `Blt` flags are passed to the wined3d blitter; any flag outside `WINED3D_BLT_MASK` returns `E_NOTIMPL` with a FIXME, and blits are synchronous unless `DDBLT_ASYNC`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1598-L1627]
- `Blt` with an empty destination or source rect returns `DDERR_INVALIDRECT`; a NULL rect means the whole surface. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1629-L1665]
- Without a clipper, `Blt` reads the front buffer first when the source is the primary, blits, then updates the front buffer when the destination is the primary. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1667-L1678]
- With a clipper, `Blt` asks the clipper for the clip list intersected with the destination rect and blits one piece per clip rect, scaling the source rect by the destination-to-source ratio on each axis. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1680-L1720]
- A clipper with an invalid state makes `Blt` return `DDERR_INVALIDPARAMS`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L1674-L1678]
- `BltFast` maps `DDBLTFAST_SRCCOLORKEY` and `DESTCOLORKEY` to `WINED3D_BLT_SRC_CKEY` and `DST_CKEY`, and `WAIT` or `DONOTWAIT` to the matching wait flags. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L4563-L4602]

## Palettes, clippers and GetDC
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=palette, paleta, clipper, GetDC, ReleaseDC, GDI, DCALREADYCREATED, 8 bit, P8 -->
- `IDirectDrawPalette::SetEntries` updates the wined3d palette and, when the palette carries `DDPCAPS_PRIMARYSURFACE`, refreshes the whole front buffer. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/palette.c#L160-L180]
- `IDirectDrawClipper::GetClipList` returns the window's visible region when the clipper has an HWND, otherwise the stored region, otherwise `DDERR_NOCLIPLIST`; the optional rect is intersected with it. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/clipper.c#L198-L260]
- `GetDC` returns `DDERR_DCALREADYCREATED` when a DC is already out, reads the front buffer first on the primary, and maps a wined3d invalid call to `DDERR_CANTCREATEDC`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L2509-L2556]
- For palettized surfaces `GetDC` applies the surface palette, or the primary's palette when the surface has none, to the DC. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/surface.c#L2530-L2548]

## Cooperative level, display mode and vblank
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=cooperative level, SetCooperativeLevel, DDSCL, modo de pantalla, vblank, WaitForVerticalBlank, GetScanLine, CreateSurface, nivel cooperativo -->
- `SetCooperativeLevel` needs at least one of `SETFOCUSWINDOW`, `NORMAL` or `EXCLUSIVE`, else `DDERR_INVALIDPARAMS`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L791-L830]
- `DDSCL_EXCLUSIVE` requires `DDSCL_FULLSCREEN` and a window (or `CREATEDEVICEWINDOW`); `CREATEDEVICEWINDOW` requires `EXCLUSIVE`; `SETFOCUSWINDOW` alone is incompatible with `NORMAL`, `EXCLUSIVE`, `FULLSCREEN`, `FPUSETUP`, `FPUPRESERVE` and others. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L830-L900]
- Setting a cooperative level while D3D devices exist saves and restores their stateblocks around the swap chain recreation. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L900-L1000]
- `CreateSurface` returns `DDERR_NOCOOPERATIVELEVELSET` when no cooperative level was set, and `DDERR_INVALIDCAPS` when the caller asks for an explicit front or back buffer. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L2873-L2925]
- `SetDisplayMode` of every version forwards to `ddraw7_SetDisplayMode`, which sets the mode on the wined3d output. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L1087-L1190]
- `WaitForVerticalBlank` is a stub: it logs a FIXME once and returns `DD_OK` without waiting, except that `DDWAITVB_BLOCKBEGINEVENT` returns `DDERR_UNSUPPORTED`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L2209-L2232]
- `GetScanLine` reads the raster status of the output and returns `DDERR_VERTICALBLANKINPROGRESS` while in vblank. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/ddraw.c#L2256-L2280]

## Direct3D device creation
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=IDirect3DDevice, CreateDevice, render target, DDSCAPS_3DDEVICE, z-buffer, HAL, FPU, DDSCL_FPUPRESERVE, d3d6, d3d7, d3d5, dispositivo 3d -->
- `d3d_device_create` rejects a render target without `DDSCAPS_3DDEVICE` or with `DDSCAPS_ZBUFFER` (`DDERR_INVALIDCAPS`) and an indexed (P8) target without a palette (`DDERR_NOPALETTEATTACHED`). [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L6959-L6985]
- A hardware device GUID (HAL or TnLHal) requires the render target to be in video memory, else `D3DERR_SURFACENOTINVIDMEM`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L6858-L6885]
- One device object serves `IDirect3DDevice`, 2, 3 and 7 with separate vtables; the version used at creation decides initial state. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L6858-L6900]
- A version 1 device starts with color keying enabled and a version 2 device with specular enabled; versions below 7 start with normalized normals and `D3DRENDERSTATE_TEXTUREMAPBLEND = D3DTBLEND_MODULATE`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L6935-L6955]
- The device7 vtable is the FPU-preserving one when the DirectDraw object has `DDSCL_FPUPRESERVE`, otherwise the FPU-setup one, which sets the x87 control word to 0x37f (extended precision) around each call and restores it afterwards. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L52-L72, L6557-L6667]
- Devices keep a handle table (64 entries to start) for the legacy matrix, texture and material handles of D3D versions below 7. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L6890-L6900]
- `D3DDEVICEDESC` exists in three sizes (172, 204 and 252 bytes) and the caller's `dwSize` picks which one is filled. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/ddraw/device.c#L471-L490]
