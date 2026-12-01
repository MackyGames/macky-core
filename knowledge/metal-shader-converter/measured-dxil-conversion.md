---
summary: Metal Shader Converter 4.0.3 measured on a real D3D12 game (AoM Retold, 2 964 DXIL): required macOS 15 target, bindless shaders failing without a root signature, BANG .hlslc with no embedded RTS0, root signature built in engine code, conversion speed
tier: proven
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: macky-core (measured, d3d12-com-x64 bridge)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/render_core/frontends/d3d12/dxil_translator_msc.cpp
  - publisher: aomretold-mac (measured, commit 65e4a6f)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md
---

# Metal Shader Converter on a real D3D12 game

> Facts measured on this machine with `metal-shaderconverter` 4.0.3 (default triple
> `air64-apple-macosx15.0.0`) over the 2 964 shaders in AoM Retold's
> `game/render/ShaderCacheDX12.bar`. What the manual says is in `manual-4.0.md`.

## Deployment target
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=metal shader converter, msc, minimum-os-build-version, globallycoherent, atomicBinOp, macos 15, destino mínimo -->
- Pass `--minimum-os-build-version=15.0.0`: with the default target, shaders using `dx.op.atomicBinOp` on globally coherent textures fail with "requires targeting macOS 15". [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- The last line of a failed conversion is always "Compilation failed"; the real cause is the line before it, so group failures by that line. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]

## Bindless shaders and root signatures
<!-- tags: topic=graphics,reverse-engineering; platform=macos,windows; concern=compatibility; keywords=root signature, rts0, bindless, unbounded arrays, descriptor heap, d3d12, dxil, hlslc, bang engine, firma raíz -->
- Shaders with unbounded resource arrays (bindless) fail with "Unbounded arrays require specifying a root signature" unless a root signature is given; in AoM Retold that was 2 542 of 2 964 shaders, including all 17 ray-query shaders. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- Check the DXBC chunk list before assuming a shader carries its root signature: BANG engine `.hlslc` files hold `SFI0 ISG1 OSG1 PSV0 ILDN HASH DXIL` and no `RTS0`. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- When no shader embeds `RTS0`, the engine builds the root signature in code (BANG: `createRootSignature` then `D3D12SerializeRootSignature`), so it only exists at run time or through reverse engineering. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- `RTS0` blobs found inside the executable can belong to the engine's internal shaders only (34 in `AoMRT_s.exe`), not to the game's shader cache. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]
- Without the engine's root signature, ahead-of-time translation of a bindless game is partial (422/2 964 in AoM Retold); capturing it in `CreateRootSignature` and translating at pipeline creation covers every root signature the game makes. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]

## Throughput
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=metal shader converter, conversion time, bulk conversion, parallel, tiempo de conversión -->
- Extracting and converting 2 964 DXIL shaders with 10 parallel `metal-shaderconverter` processes took about 7 seconds of wall time on this Mac. [aomretold-mac: file:///Users/eloboguerrero/GitHub/MackyGames/aomretold-mac/AGENTS.md]

## libmetalirconverter API behaviour
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=libmetalirconverter, IRRootSignatureCreateFromDescriptor, IRVersionedRootSignatureDescriptorCreateFromBlob, root signature 1.0, static samplers, unbounded, firma raíz -->
- `IRVersionedRootSignatureDescriptorCreateFromBlob` exists in the 4.0.3 header (the manual does not document it) and parses serialized D3D12 RTS0 blobs. [macky-core: test_x64_d3d12_bridge, commit 4387054]
- `IRRootSignatureCreateFromDescriptor` rejects version 1.0 descriptors with `UnrecognizedRootSignatureDescriptor`; promote them to 1.1 first (descriptor ranges with flags 3, root descriptors with `DATA_VOLATILE`). [macky-core: test_x64_d3d12_bridge, commit 4387054]
- In root-signature JSON an unbounded range is written as `NumDescriptors: 4294967295`. [macky-core: test_x64_d3d12_bridge, commit 4387054]
- In root-signature mode the converter accepts and compiles static samplers, contrary to page 4 of the 4.0 manual; runtime behaviour is not yet verified. [macky-core: test_x64_d3d12_bridge, commit 4387054]
- Over AoM Retold's 2 964 DXIL: 422 compile with no root signature, 2 066 with a test root signature of descriptor tables in spaces 0–7, 2 061 with test static samplers s0–s15; the rest fail with `ResourceNotReferencedByRootSignature`, so the game's own root signature is required. [macky-core: test_x64_d3d12_bridge, commit 4387054]
