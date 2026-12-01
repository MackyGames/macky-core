# Raw capture: aomretold-mac bulk conversion (2026-11-30)

Tool: /usr/local/bin/metal-shaderconverter 4.0.3, default triple air64-apple-macosx15.0.0.
Input: 2 964 DXBC containers extracted from game/render/ShaderCacheDX12.bar (BAR v6)
with aomretold-mac tools/prepare_shaders.py (commit 65e4a6f).

Run 1, default target: 420/2 964 converted. Sampled causes:
- IR contains unsupported instruction: "dx.op.atomicBinOp.i32". Support for globally
  coherent textures requires targeting macOS 15, iOS 18, or later
- Unbounded arrays require specifying a root signature

Run 2, --minimum-os-build-version=15.0.0: 422/2 964 converted.
- 2 542 failures, single cause: "Unbounded arrays require specifying a root signature"
  (normal 422/2 947, rayquery 0/17).
- Wall time for extract + convert with 10 jobs: ~6.7 s.

DXBC chunks of a failing shader (materialdefaultlit_CSGeometryDeformation_cs):
SFI0 ISG1 OSG1 PSV0 ILDN HASH DXIL (no RTS0).
grep RTS0: Render.bar 0, ShaderCacheDX12.bar 0, AoMRT_s.exe 34 (inside 252 embedded DXBC).
Strings in AoMRT_s.exe: createRootSignature, SerializeRootSignature,
SetGraphicsRootSignature, SetComputeRootSignature.
