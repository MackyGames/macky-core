# Closed DirectX and Metal 4 decisions (`macky-core`)

Summary of the agreed architecture decisions (full detail in `docs/directx-arquitectura.md` and `docs/dxmt-metal4-estudio.md`).

## Platform and architecture rules
- **Metal 4 (macOS 26+) is the base** for `render_core/gpu/` and the default path of `metal_backend.mm`. `MACKY_GPU_LEGACY=1` keeps Metal 3 for comparison only; do not delete the legacy path without Esteban's confirmation.
- **A single direct layer to Metal:** no Wine, no Rosetta 2, no MoltenVK and no `D3DMetal` (proprietary, not redistributable and tied to Wine/Rosetta). From Apple, only **Metal Shader Converter** (native ARM64) is used, for DXIL (D3D12) in the AOT phase.
- **Pure C++17 headers + Objective-C++/ARC implementation** (not `metal-cpp`). `include/macky/gpu/` never exposes Direct3D enums or Objective-C/Metal types.
- **`d3d9_device.cpp` is frozen as a demo** (`hello_d3d9_triangle`): do not invest work in it. The games' real D3D9 lives in `x86_d3d9_bridge.cpp` + `metal_backend.mm` + `d3d9_shader_translator.cpp`.

## Mandatory technical rules for GPU / shaders
- **MSL compilation with `MTLMathModeSafe` always on** (avoids z-fighting from FMA contraction on nearly coplanar surfaces, equivalent to DXMT's `defuseFma`).
- **Invalidate the cache when the translator's output changes:** any change in the MSL emitted by `d3d9_shader_translator.cpp` must bump `kTranslatorVersion`, and any change in `macky::ir` must bump `kIrVersion`.
- **Known Metal 4 pitfalls (already solved, do not reintroduce):**
  - `CAMetalLayer.residencySet` is `nil` until `layer.device` is assigned: assign `device` before registering the `residencySet` on the `MTL4CommandQueue`.
  - `newArchiveWithURL:` can raise `EXC_BAD_ACCESS` on corrupt/truncated files: validate size + checksum before opening an `MTL4Archive`.
- **Honest caps:** never advertise in `D3DCAPS9` / `CheckDeviceFormat` a capability that does not exist on the GPU, but always check the impact on `Sims2EP9.exe` (e.g. `VertexProcessingCaps = 0x13B` and `MaxActiveLights = 8` are mandatory for HW T&L and the High level in `Graphics Rules.sgr`).
- **Tests with `-UNDEBUG`:** every new test executable in `CMakeLists.txt` must compile with `-UNDEBUG` so that `assert()` does not disappear in Release.

## Reference project policy
- **Local clones in `referentes/`** (managed by `tools/referentes.sh`): mechanisms are studied and cited; LGPL/GPL code (Wine, wined3d, vkd3d, DXMT > v0.80) is never compiled or copied into the static binary.
- **Permissively licensed reference projects (zlib / MIT / Apache-2.0)** useful to compare D3D9 → Metal and FFP: `athei/mtld3d` (zlib), `dfdgsdfg/dxmt9` (MIT), `doitsujin/dxvk` (zlib), `icculus/mojoshader` (zlib). Wine's `dlls/d3d9/tests/` tests only serve as an external oracle (a separate `.exe`).
