---
summary: How DXVK implements Direct3D 9 on Vulkan - ordered command stream, StretchRect and surface copies, render-target/texture feedback hazards, fixed-function ubershader, pipeline libraries and background optimized pipelines, IR shader cache, depth bias scale, float emulation, per-game config (The Sims 2, Prince of Persia), license
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: DXVK (src/d3d9/d3d9_device.cpp)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp
  - publisher: DXVK (src/d3d9/d3d9_fixed_function.h, shaders/d3d9_fixed_function_common.glsl)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_fixed_function.h
  - publisher: DXVK (src/dxvk/dxvk_graphics.h, dxvk_pipemanager.h, dxvk_shader_cache.h)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_graphics.h
  - publisher: DXVK (src/util/config/config.cpp)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/util/config/config.cpp
  - publisher: DXVK (src/d3d9/d3d9_options.h, d3d9_options.cpp)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_options.h
  - publisher: DXVK (dxvk.conf, LICENSE)
    url: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/dxvk.conf
---

# DXVK: Direct3D 9 on Vulkan

> Facts only, read from DXVK at commit a541938 (master, 2026-11-30). What macky-core
> decides from them is in `docs/vulkan-proton-referentes.md`.

## Ordered command stream
<!-- tags: topic=graphics; platform=windows; concern=performance,quality; keywords=cs thread, command stream, emitcs, chunk, ordering, orden de comandos, hilo de comandos, flujo de comandos -->
- Every D3D9 call that touches the GPU (draws, clears, copies, binds) is recorded as a lambda into a chunk with `EmitCs` and replayed in order by one worker thread (`DxvkCsThread`), so copies can never run out of order with draws. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L5877-L5891]
- The game thread only waits for that worker on explicit synchronization points such as readbacks or device teardown (`SynchronizeCsThread`). [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L5905-L5915]

## StretchRect and surface copies
<!-- tags: topic=graphics; platform=windows; concern=performance,quality,compatibility; keywords=stretchrect, copyimage, blitimage, resolve, getrendertargetdata, colorfill, copia de superficie, blit, copia de render target -->
- `StretchRect` rejects surfaces outside `D3DPOOL_DEFAULT` and filters other than NONE/POINT/LINEAR with `D3DERR_INVALIDCALL`. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1246-L1281]
- It takes a GPU image copy when extents match, formats are similar, samples match and rects are block aligned; it resolves when the source is multisampled; otherwise it does a filtered GPU blit. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1393-L1492]
- The blit filter is the requested one only when stretching; a same-size blit always uses nearest. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1481-L1492]
- After the copy the destination is marked as needing readback and, if it has automatic mipmaps, its mips are marked dirty. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1495-L1500]
- `GetRenderTargetData` is a GPU `copyImageToBuffer` recorded in the same stream, not a CPU-side copy. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1155-L1225]

## Render target sampled as a texture (feedback hazards)
<!-- tags: topic=graphics; platform=windows; concern=quality; keywords=hazard, feedback loop, render target as texture, rt sampling, attachment feedback loop, bucle de realimentación, render target muestreado, peligro -->
- DXVK tracks which bound textures are also the current render target (mip 0 of the same texture) and recomputes hazards on RT, texture, shader and colour-write changes. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L6263-L6320]
- Rendering from mip 0 into another mip of the same texture is deliberately not treated as a hazard, because blur chains do it. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L6282-L6288]
- If the draw does not write the render target (colour write mask 0 or the pixel shader has no output for it), the RT is simply left unbound for that draw. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L6750-L6772]
- If the draw both samples and writes the RT, DXVK uses the feedback-loop layout and emits a colour-attachment-write to fragment-shader-read barrier before each such draw. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L6377-L6420]
- The same tracking exists for the depth-stencil surface bound as a texture (`UpdateActiveHazardsDS`). [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L7325-L7332]

## Fixed-function pipeline
<!-- tags: topic=graphics; platform=windows; concern=performance,quality; keywords=ffp, fixed function, ubershader, texture stage, spec constants, función fija, pipeline fijo, ubershader -->
- Fixed function is one prebuilt vertex ubershader and one fragment ubershader (GLSL compiled at build time), bound once for every FFP draw. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L7594-L7604]
- The FFP state (alpha test, fog modes, per-stage ops and args, sampler types) is packed into 20 32-bit words read from a "spec data" uniform block. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/shaders/d3d9_fixed_function_common.glsl#L65-L86]
- The spec data block is the fallback used by unoptimized pipelines; optimized pipelines bake the same values as specialization constants. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_context_state.h#L52]

## Pipelines and caches
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=graphics pipeline library, gpl, base pipeline, fast pipeline, async compile, shader cache, state cache, stutter, compilación asíncrona, caché de shaders, tirones -->
- A draw uses the optimized ("fast") pipeline if it exists and otherwise a base pipeline linked from precompiled libraries, while the optimized one compiles in the background. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_graphics.h#L360-L415]
- Background compiles run on worker threads with High/Normal/Low priority. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_pipemanager.h#L40-L60]
- `dxvk.enableGraphicsPipelineLibrary = True` keeps the base pipelines and skips the optimized ones; `Auto` compiles optimized ones in the background. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/dxvk.conf#L425-L436]
- The old on-disk state cache (`.dxvk-cache`) is gone; the disk cache now stores DXVK's internal shader IR in an append-only `.dxvk.bin` plus a `.dxvk.lut` lookup table under `DXVK_SHADER_CACHE_PATH`. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_shader_cache.h#L20-L27]
- Cache files are named after the executable and written asynchronously. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/dxvk/dxvk_shader_cache.cpp#L613-L666]

## Numeric fidelity
<!-- tags: topic=graphics; platform=windows; concern=quality,compatibility; keywords=depth bias, float emulation, mulz, 0 * inf, sesgo de profundidad, emulación de flotantes -->
- `D3DRS_DEPTHBIAS` is scaled by the depth format: 2^16 for D16, 2^24 for D24, 2^23 for D32F (NVIDIA without exact bias uses one power less). [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_util.h#L211-L223]
- The scale is recomputed when the depth-stencil surface changes. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_device.cpp#L1833-L1843]
- `d3d9.floatEmulation` emulates D3D9's 0 * anything = 0; `Strict` applies it everywhere and is the default only on drivers with a native multiply-zero instruction. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_options.cpp#L90-L104]

## Per-game configuration
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=dxvk.conf, app profile, workaround, the sims 2, prince of persia, perfil por juego, parche por juego, los sims 2 -->
- Workarounds are a table of executable-name regexes to `d3d9.*`/`dxvk.*` options, overridable by a user `dxvk.conf`. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/util/config/config.cpp#L556-L570]
- The Sims 2 (and Body Shop, the Stories games, content tools) reports a GeForce 7800 GTX (`10de:0091`), disables A8 render targets, hides X4R4G4B4, caps memory at 2048 MB, enforces memory tracking and maps write-only buffers in cached memory. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/util/config/config.cpp#L556-L570]
- `disableA8RT` exists for a Sims 2 bug that also happens on native drivers; it fails `CheckDeviceFormat` and texture creation for A8 render targets. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_options.h#L91-L98]
- `memoryTrackTest` makes resource creation fail when the tracked memory budget is exceeded, as a real card would. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/d3d9/d3d9_options.h#L96-L98]
- Prince of Persia (2008) is capped at 240 FPS because it can hang while loading at very high frame rates. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/util/config/config.cpp#L1002-L1006]
- There are no entries for Need for Speed Underground 2, Zoo Tycoon 2 or the Sands of Time trilogy at this commit. [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/src/util/config/config.cpp]

## License
<!-- tags: topic=graphics; platform=windows; concern=licensing; keywords=license, zlib, licencia -->
- DXVK is under the zlib/libpng license (copyright Philip Rebohle, Joshua Ashton, Robin Kertels). [DXVK: https://github.com/doitsujin/dxvk/blob/a541938e36e05871764eba77c324accfb864d2e1/LICENSE]
