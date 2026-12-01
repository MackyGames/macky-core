---
summary: How Wine's d3d8 maps Direct3D 8 onto wined3d: DWORD handle table for shaders and state blocks, FVF versus shader handles, D3DVSD declaration conversion, ZBIAS and RESZ render-state quirks, texture-stage versus sampler state, base vertex index from SetIndices, managed resource upload before draws, CopyRects checks, caps fixup
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: Wine (dlls/d3d8/device.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c
  - publisher: Wine (dlls/d3d8/vertexdeclaration.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/vertexdeclaration.c
  - publisher: Wine (dlls/d3d8/directx.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/directx.c
  - publisher: Wine (dlls/d3d8/d3d8_private.h)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/d3d8_private.h
---

# Wine d3d8: Direct3D 8 on top of the D3D9-class core

> Facts about Wine commit 23d161d8c6b7 (read-only). d3d8 is a thin translation layer; the stateful work lives in wined3d, which plays the role macky-core's D3D9 bridge would play.

## Handles for shaders and state blocks
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=d3d8, handle, vertex shader handle, pixel shader handle, state block, FVF, VS_HIGHESTFIXEDFXF, SetVertexShader, tabla de handles, shaders de vertice -->
- D3D8 shaders and state blocks are DWORD handles, not COM objects; Wine keeps a per-device table of typed entries (`D3D8_HANDLE_VS`, `PS`, `SB`, or free) and rejects a handle of the wrong type. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/d3d8_private.h#L72-L95]
- Handles are allocated from a growing table that reuses freed entries. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L471-L560]
- `SetVertexShader` takes either an FVF or a handle: any value up to `VS_HIGHESTFIXEDFXF` (0xF0000000) is an FVF and installs an FVF declaration with no shader; larger values have `VS_HIGHESTFIXEDFXF + 1` subtracted and are looked up in the table. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2936-L2975]
- A vertex shader handle installs both the shader and its vertex declaration in the same call. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2972-L2976]
- `CreateVertexShader` takes a `D3DVSD_*` token declaration plus bytecode and returns a handle; the declaration is converted to wined3d vertex elements and a stream map by `convert_to_wined3d_declaration`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2823-L2870] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/vertexdeclaration.c#L250-L262]
- `CreateStateBlock`, `BeginStateBlock` and `EndStateBlock` also return DWORD handles from the same table. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2077]

## Render and sampler state
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=D3DRS_ZBIAS, RESZ, texture stage state, sampler state, tss_lookup, depth bias, SetRenderState, GetRenderState, estados de render -->
- `D3DRS_ZBIAS` has no D3D9 equivalent and maps to the wined3d depth bias state in both Set and Get; the reported caps swap `WINED3DPRASTERCAPS_DEPTHBIAS` for `D3DPRASTERCAPS_ZBIAS`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L395] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L456] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2020]
- Setting `D3DRS_POINTSIZE` to `D3D8_RESZ_CODE` (0x7fa05000) triggers a depth buffer resolve (the RESZ hack), and `D3DFMT_RESZ` is accepted as a render-target format for surfaces. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L1992-L2005] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/directx.c#L300]
- `SetTextureStageState` routes through a lookup table: types that are sampler state in D3D9 (address modes, filters, mip LOD) call the sampler setter, the rest call the texture-stage setter; out-of-range types are ignored and return `D3D_OK`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2325-L2418]
- Unlike D3D9 draws, D3D8 `DrawIndexedPrimitive` has no base vertex argument: Wine uses the `base_vertex_index` saved by `SetIndices`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2617-L2660]
- `DrawIndexedPrimitive` with no index buffer set returns `D3D_OK` without drawing. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2630-L2640]

## Managed resources and copies
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=CopyRects, managed textures, sysmem vertex buffer, D3DPOOL_MANAGED, upload, CreateImageSurface, recursos gestionados -->
- Before each draw Wine uploads managed textures and system-memory vertex buffers (only the vertex range the draw reads) and, for indexed draws, the index range, because wined3d keeps those resources off the GPU. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2565-L2660]
- `CopyRects` returns `D3DERR_INVALIDCALL` when the source or destination is a depth-stencil surface or when the two formats differ. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L1395-L1440]
- `CopyRects` with no rect list and no points is a single full-surface blit with point filtering; otherwise it copies rect by rect. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L1440-L1480]
- `GetInfo` returns `E_FAIL` for info ids below 4 and `S_FALSE` otherwise; `SetPaletteEntries` and the other palette methods log a warning and return `D3D_OK` without doing anything, because palettized textures are not supported. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L2444-L2462]

## Caps
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=D3DCAPS8, GetDeviceCaps, caps, d3dcaps_from_wined3dcaps, capacidades -->
- D3D8 caps are derived from the same wined3d caps as D3D9 by `d3dcaps_from_wined3dcaps` and then masked so only D3D8-known bits remain (for example the primitive misc caps are ANDed with the D3D8 set). [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/device.c#L383-L395]
- `GetDeviceCaps` fails with `D3DERR_INVALIDCALL` for an adapter index past the output count or a NULL caps pointer. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/d3d8/directx.c#L371-L395]
