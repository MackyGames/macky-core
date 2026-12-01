# Raw capture: Apple, "Get started with Metal shader converter" (v4; file 4.0 beta 3)

Source: /Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf (42 pages, no
printed page numbers; p. = PDF page). Paraphrased notes from one read on 2026-11-30.

- p.1  Requirements: macOS 13 + Xcode 15 to run MSC; output needs Argument Buffers Tier 2,
       macOS 14 / iOS 17. Globally coherent textures need macOS 15 / iOS 18. Intersection
       function buffers need Apple9 + macOS/iOS 26. Changelog tops at Version 4.
- p.2-3 C API flow (IRCompilerCreate → IRObjectCreateFromDXIL → IRCompilerAllocCompileAndLink
       → IRObjectGetMetalLibBinary). IRCompiler not reentrant (one per thread). Advice: runtime
       conversion during development, ship precompiled metallibs (newLibraryWithData:).
- p.3-4 Top-level argument buffer; explicit layout (root signature given/embedded) vs automatic
       linear layout (3×uint64 per resource, order from reflection). Textures always in tables;
       samplers in tables in root-signature mode; "static samplers are not supported".
- p.5-6 IRDescriptorTableEntry = GPU address, texture resource ID, 64-bit flags. Bump allocator
       per frame; setBytes: 4 KB limit. useResource/useHeap for all indirect resources.
- p.7-8 Samplers need supportArgumentBuffers=YES (debug layer asserts since macOS 15).
- p.12-13 Feature matrix: no sampler feedback, VRS, SV_ViewID, denorm mode, SV_StencilRef;
       wave size 32; SM6.6 64-bit atomics limited; dynamic resources yes; ray query yes.
- p.13-18 Reflection JSON (--output-reflection-file) and API; format may change per version.
       needs_draw_params for SV_VertexID/SV_InstanceID.
- p.21-22 Minimum OS / GPU family flags; minimal compat flags; validation of root signatures
       on by default, can be disabled after verification (compile time only).
- p.23 metal_irconverter_runtime.h: IR_PRIVATE_IMPLEMENTATION once, after Metal header.
- p.27-28 Unbounded arrays need a root signature (explicit layout); heaps bind at 0 (resources)
       and 1 (samplers); top-level AB at 2.
- p.33-36 metal-tt → .gpubin; saving metallibs to disk. No cache-key guidance.
- p.37-40 Root signature via C API (IRVersionedRootSignatureDescriptor 1_1,
       IRRootSignatureCreateFromDescriptor, IRCompilerSetGlobalRootSignature) and JSON example
       (RootSignature/version, Parameters with DescriptorTable/Descriptor/Constants,
       StaticSamplers). The example defines a static sampler, contradicting p.4.
- Not in the manual: the CLI flag name for the JSON, unbounded range encoding, version 1.0
       structs, converting a serialized D3D12 root signature blob.
