---
summary: Apple Metal Shader Converter 4 manual: explicit vs automatic resource layout, root signatures and their JSON, unbounded arrays (bindless), descriptor tables and heaps, libmetalirconverter compile API, deployment targets and feature OS requirements, ahead-of-time vs runtime conversion
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: Apple (Get started with Metal shader converter, v4, PDF 4.0 beta 3)
    url: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf
---

# Metal Shader Converter 4 (Apple manual)

> Facts only, from Apple's manual (42 pages, no printed page numbers; `p.` = PDF page).
> What we measured on a real game is in `measured-dxil-conversion.md`.

## Resource layout: automatic vs explicit
<!-- tags: topic=graphics; platform=macos; concern=compatibility,performance; keywords=metal shader converter, top-level argument buffer, root signature, automatic layout, explicit layout, bindless, unbounded arrays, firma raíz -->
- Without a root signature (given or embedded), MSC makes an automatic linear layout: each resource gets a three-`uint64_t` descriptor in the top-level argument buffer, in an implementation-specific order read from reflection. [Apple MSC p. 4: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Prefer the automatic layout when the shader needs no resource hierarchy and is not bindless: it has one less level of indirection. [Apple MSC p. 4, 21: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Unbounded resource arrays (`T res[]`) require a root signature, which opts into the explicit layout; the automatic layout cannot express them. [Apple MSC p. 27: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- In the explicit layout the top-level argument buffer holds root constants, 64-bit root arguments and pointers to descriptor tables; each table is an `MTLBuffer` of `IRDescriptorTableEntry`. [Apple MSC p. 4, 27: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Textures always go in descriptor tables, never as root arguments; samplers must also come from a descriptor table in root-signature mode. [Apple MSC p. 4: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- The manual says static samplers are unsupported with root signatures (p. 4) yet its root signature example defines one (p. 37-40); treat static samplers as unverified. [Apple MSC p. 4, 37: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Root signatures follow DirectX limits; MSC validates them by default, and validation can be disabled once verified, which only saves compile time. [Apple MSC p. 22, 37: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]

## Root signature JSON
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=root signature json, IRRootSignatureVersion_1_1, descriptor table, descriptor range, root parameter, static sampler -->
- The JSON has top-level `RootSignature` and `version` (e.g. `IRRootSignatureVersion_1_1`); `RootSignature` holds `Flags`, `NumParameters`, `Parameters[]`, `NumStaticSamplers`, `StaticSamplers[]`. [Apple MSC p. 39-40: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Each parameter has `ParameterType`, `ShaderVisibility` and one payload: `DescriptorTable` (ranges with `RangeType`, `NumDescriptors`, `BaseShaderRegister`, `RegisterSpace`, `OffsetInDescriptorsFromTableStart`, `Flags`), `Descriptor` or `Constants`. [Apple MSC p. 39-40: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- The manual documents only version 1.1 structs and does not show how an unbounded range is written, nor how to convert a serialized D3D12 root signature blob. [Apple MSC p. 37-40: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]

## Library API
<!-- tags: topic=graphics,cpp; platform=macos; concern=compatibility,performance; keywords=libmetalirconverter, IRCompilerAllocCompileAndLink, IRRootSignatureCreateFromDescriptor, IRCompilerSetGlobalRootSignature, IRObjectCreateFromDXIL, reflection, threading -->
- Compile flow: `IRCompilerCreate`, `IRObjectCreateFromDXIL`, `IRCompilerAllocCompileAndLink`, then `IRObjectGetMetalLibBinary` and `IRMetalLibGetBytecode`; destroy every object afterwards. [Apple MSC p. 2-3: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- For root signatures build an `IRVersionedRootSignatureDescriptor`, create it with `IRRootSignatureCreateFromDescriptor`, and call `IRCompilerSetGlobalRootSignature` before compiling. [Apple MSC p. 37-39: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- `IRCompiler` is not reentrant: use one instance per thread; an instance can be reused after a compile finishes. [Apple MSC p. 3: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Read resource offsets with `IRShaderReflectionGetResourceLocations` (or the CLI `--output-reflection-file`); the reflection format may change between MSC versions. [Apple MSC p. 4, 13, 17: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Vertex shaders using `SV_VertexID`/`SV_InstanceID` need a draw-info buffer, flagged by reflection's `needs_draw_params`; omitting it is an error. [Apple MSC p. 18-19: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]

## Binding at run time
<!-- tags: topic=graphics,cpp; platform=macos; concern=compatibility; keywords=metal_irconverter_runtime, IRDescriptorTableEntry, kIRArgumentBufferBindPoint, descriptor heap, useResource, useHeap, sampler argument buffers -->
- `metal_irconverter_runtime.h` is header-only: define `IR_PRIVATE_IMPLEMENTATION` in exactly one source file and include it after the Metal header. [Apple MSC p. 23: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- The top-level argument buffer binds at `kIRArgumentBufferBindPoint` (2); SM 6.6 resource and sampler heaps bind at `kIRDescriptorHeapBindPoint` (0) and `kIRSamplerHeapBindPoint` (1). [Apple MSC p. 8, 27: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Every resource reached indirectly (argument buffer, tables, heaps) must be made resident with `useResource` or `useHeap`. [Apple MSC p. 6, 28: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Create sampler states with `supportArgumentBuffers = YES`; since macOS 15 the Metal debug layer asserts otherwise. [Apple MSC p. 7-8: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Update argument buffers with a per-frame bump allocator over an `MTLBuffer`; `setBytes:` is limited to 4 KB per draw. [Apple MSC p. 5-6: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]

## Deployment targets and features
<!-- tags: topic=graphics; platform=macos,ios; concern=compatibility; keywords=minimum-os-build-version, minimum-gpu-family, argument buffers tier 2, globally coherent, ray tracing, wave size, feature matrix -->
- MSC output needs Argument Buffers Tier 2 on macOS 14 / iOS 17 or later; by default MSC targets the newest macOS at its release. [Apple MSC p. 1-2: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Globally coherent textures require macOS 15 / iOS 18; intersection function buffers require Apple9 and macOS/iOS 26, otherwise compile to visible functions. [Apple MSC p. 1, 29: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Unsupported (some silently): sampler feedback, VRS, `SV_ViewID`, denorm mode, `SV_StencilRef`; wave size must be 32; SM 6.6 64-bit atomics are limited. [Apple MSC p. 12: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- Feed MSC IR as close to the original as possible and enable only the compatibility flags you need; each flag costs performance. [Apple MSC p. 21-22: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]

## Ahead of time vs run time
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=aot, metallib, newLibraryWithData, metal-tt, gpubin, shader cache, conversión anticipada -->
- Apple advises converting at run time only during development and shipping precompiled metallibs, loaded with `newLibraryWithData:`. [Apple MSC p. 3: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- `metal-tt` can turn MSC output into finalized `.gpubin` binaries that load with no pipeline compilation on the device. [Apple MSC p. 33-35: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
- The manual gives no cache-key or on-disk caching policy for converted shaders. [Apple MSC p. 35-36: file:///Users/eloboguerrero/Downloads/Metal_Shader_Converter_4.0_beta_3.pdf]
