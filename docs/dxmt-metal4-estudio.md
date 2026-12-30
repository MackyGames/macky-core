# DXMT / airconv study and design of `render_core/gpu/` on Metal 4

Technical report for the board item *"Study `DXMT`/`airconv` + design of `render_core/gpu/` on Metal 4"*. It starts from [directx-arquitectura.md](directx-arquitectura.md), [render_core.hpp](../include/macky/render_core.hpp), [shader_ir.hpp](../include/macky/shader_ir.hpp) and the real state of [metal_backend.mm](../src/render_core/metal_backend.mm) (2,387 lines, Objective-C++ with ARC).

**Sources and level of certainty**

| Data | Source | Certainty |
|---|---|---|
| License, requirements, `dxmt.conf` options, MetalFX in DXMT | README, wiki and `dxmt.conf` of `3Shain/dxmt`, read on 2026-11-30 | Verified |
| Names and availability of Metal 4 and MetalFX APIs | `MacOSX.sdk` headers (installed Xcode): `MTL4*.h`, `MTLResidencySet.h`, `MTLSampler.h`, `MTL4FXSpatialScaler.h` | Verified |
| DXMT internals (airconv, argument buffers, GS/tessellation via mesh shaders, encoding thread) | Earlier reading of the source code. The public documentation **does not describe it** | **To verify** against the current commit before copying a design |

---

## 0. Executive summary

1. **DXMT confirms the architecture we already chose:** D3D11 directly to Metal, without Vulkan, with cached state and a thread that encodes Metal apart from the game thread. What is worth copying is **ideas**, not code: DXMT is LGPL-2.1 and tied to Wine.
2. **Shaders: we stay with `DXBC/SM1-3 → macky::ir → MSL`.** airconv (DXBC → AIR with LLVM 15) exists to lower the latency of compiling *in game*. We compile everything at install time, so that advantage disappears and its costs remain: AIR is undocumented, depends on an exact LLVM version and can break with every macOS. The only path to AIR we adopt is the official one: **DXIL → Metal Shader Converter** for DX12.
3. **`gpu/` is written on Metal 4** with five pieces that change today's backend: one `MTL4CommandAllocator` per frame in flight, `MTL4ArgumentTable` instead of `set*Buffer`/`set*Bytes`, a single `MTLResidencySet`, an `MTLSharedEvent` as the timeline, and `MTL4Compiler` with **unspecialized** pipelines (blend and write mask are specialized later, without recompiling the shader).
4. **The migration is done behind `MetalBackend`**, without changing its public API. `sims2-mac` only reaches the backend through `x86_d3d9_bridge.cpp`, so as long as `render_core.hpp` keeps compiling the same, the game does not notice. There are 9 steps and each one closes with 12/12 in `ctest`, `MTL_DEBUG_LAYER=1` and a test in the `.app`.
5. **MetalFX Spatial is not a Retina adaptation: it is a mod.** It changes the original's image (it invents detail and leaves halos on text and pixel art). The adaptation that is allowed is the scaling we already have (Nearest / Integer / Bilinear). MetalFX stays as an optional mod for 3D games, off by default, and only once the faithful port is finished ([§3.3](#33-metalfx-spatial-upscaling-a-mod-not-an-adaptation)).

---

## 1. What to learn from DXMT and airconv

### 1.1 How it translates D3D10/11 directly to Metal

| Aspect | DXMT | Lesson for `macky-core` |
|---|---|---|
| **Layers** | `d3d11.dll` / `dxgi.dll` (PE, built with mingw) → `winemetal.dll` → Wine *unix call* → `winemetal.so` (Mach-O x86_64) → Metal. `d3d10core` is a facade over `d3d11`. | Same as our plan for DX10. We save the PE↔Unix hop: the `x86_*` shim already runs natively on ARM64. |
| **Record and replay** *(to verify)* | The game thread records D3D11 commands into its own *chunks*. A separate thread turns them into Metal encoders on `Flush`/`Present`. | It is rule 2 of [PLAN.md](../PLAN.md). It confirms that `cmd_stream` has to exist before D3D11, not after. |
| **Pass merging** *(to verify)* | It joins consecutive *render passes* with the same attachments and turns a `ClearRenderTargetView` at the start of the pass into `loadAction = Clear`. | **Adopt now in D3D9.** Today `ClearRenderTarget` draws a quad with `clear_pipelines`. On Apple GPUs (TBDR: rendering is resolved by *tiles* in on-chip memory), a full-screen clear as a `loadAction` comes almost for free; a drawn quad does not. |
| **`Map(DISCARD)`** | Renames the buffer using a ring *staging* buffer. | We already have it (`BufferUpdate::Discard` + `GpuRingBuffer`). |
| **Fidelity knobs** (`dxmt.conf`) | `d3d11.defuseFma` (prevents the compiler from fusing `mul+add` into `fma`), `d3d11.sampleNaNToZero`, `d3d11.maxTessFactor`, `dxgi.customVendorId`/`DeviceId`. | **The first two are fidelity bugs we are going to hit too.** `fma` changes the last bit of positions: *z-fighting* shows up (flicker between nearly coplanar surfaces) and cracks between meshes that were sealed in D3D. Today we compile MSL with default `MTLCompileOptions`, which allows fast math. See action A3. |
| **Shader cache** | `DXMT_SHADER_CACHE`, `DXMT_SHADER_CACHE_PATH`. Compiles in game and stores the result. | We compile at install time (`ShaderAotPreparer`). The only thing we copy is the variable to turn the cache off for measurements; it already exists as `MACKY_NO_SHADER_CACHE`. |

### 1.2 Argument Buffers and bindless

*(Internal mechanics to verify in DXMT's code.)* DXMT does not call `setBuffer`/`setTexture` per slot. For each stage it builds an *argument buffer*: a block of GPU memory where it writes the addresses (`gpuAddress`) of the constant buffers and the identifiers (`gpuResourceID`) of textures and samplers directly. Then it declares the resources used (`useResource`) so Metal keeps them in memory. The advantages: a single binding call per draw and no Metal validation per slot.

**In Metal 4 this is no longer emulated: it is the API.** `MTL4ArgumentTable` (verified in `MTL4ArgumentTable.h`) takes exactly those three things:

```objc
[table setAddress:buf.gpuAddress + off atIndex:i];                      // CB / VB / ring
[table setAddress:vb.gpuAddress attributeStride:stride atIndex:i];      // vertex buffer with stride
[table setTexture:tex.gpuResourceID atIndex:i];
[table setSamplerState:smp.gpuResourceID atIndex:i];
```

Residency goes from `useResource` per encoder to an `MTLResidencySet` that is added once to the queue (`addResidencySet:`).

**Consequences for us:**

- **D3D9/DDraw:** real *bindless* is not needed. One `MTL4ArgumentTable` per stage, with the fixed slots the MSL emitter already uses (`kMslVsConstBuffer`, `kMslPsConstBuffer`, samplers 0-15), is enough. We gain the same as DXMT without touching the generated MSL.
- **`setVertexBytes`/`setFragmentBytes` do not exist in Metal 4.** Today we use them for `MslShaderMisc` and for the fixed-function uniforms (`metal_backend.mm:1667, 2107, 2116, 2131, 2159`). All of that moves to the ring and is bound by address. It is a mechanical change, but mandatory.
- **DX12:** flat descriptor heap = an `MTLBuffer` of `IRDescriptorTableEntry` (Metal Shader Converter format), bound as the top-level argument buffer. Almost 1:1 mapping, as [directx-arquitectura.md](directx-arquitectura.md) already says.
- **DX11:** per-stage argument buffer rebuilt only when a slot changes (dirty bits), with the same pattern as DXMT.

### 1.3 Tessellation, geometry shaders and stream output in Metal

Metal has no geometry shaders. Its native tessellation differs from D3D11's: the factors come from a *compute kernel*, the *domain shader* becomes a *post-tessellation vertex function*, there is no `isoline` and the maximum factor is 64.

| D3D11 stage | Option A: emulation with compute | Option B: mesh shaders *(what we understand DXMT does; to verify)* | Our choice |
|---|---|---|---|
| **Geometry shader** | A compute kernel writes vertices to a buffer and then it is drawn. Two passes, intermediate memory and primitive order by hand. | **Object shader** = per-primitive VS. **Mesh shader** = GS, which emits up to N vertices/primitives to the rasterization stage. A single pass. | **B.** All Apple Silicon (M1 onward, Apple7+) supports mesh shaders (`MTL4MeshRenderPipeline.h`), and we only target Apple Silicon. |
| **Hull + Domain** | Native tessellation: factor kernel + post-tessellation VF. Does not cover `isoline` or all of D3D's partitioning modes. | Object shader = VS + HS (factors). Mesh shader = fixed tessellator in software + DS. Covers all modes at the cost of more ALU. | **Native first** when the game uses tri/quad with supported partitioning; **B** for the rest. `maxTessFactor` = 64 as in DXMT. |
| **Stream output** | Vertex function without rasterization that writes to a `device` buffer. | Same. | Same. |

**Today it applies to nothing:** no current game (D3D9) uses GS or tessellation. What does have to be done now is **reserve the `Geometry`, `Hull` and `Domain` stages in `macky::ir`** (see [§1.5](#15-what-mackyir-is-missing-for-dxbc)), so that the manifest hash does not change format when they arrive.

### 1.4 DXBC → AIR (airconv) vs DXBC → `macky::ir` → MSL

airconv directly builds an LLVM module with AIR intrinsics and metadata, packages it as an in-memory `metallib` and hands it to Metal (`newLibraryWithData`). That way it skips the MSL frontend (Clang parsing and optimization). DXMT's build requirement, *"LLVM 15 (exact major version)"*, is consistent with this.

| Criterion | airconv (DXBC → AIR) | Our path (→ IR → MSL) |
|---|---|---|
| Compile time | **Wins**: it skips the MSL frontend (we did not measure by how much; it would have to be measured before using it as an argument). | Slower, but **it happens at install time**, never in game. |
| Stability across macOS versions | AIR is an internal Apple format, undocumented. A change of AIR version breaks the translator. | MSL is a public, stable API. |
| Dependencies | LLVM at an exact version (tens of MB linked and a much slower project build). | None: `MTL4Compiler` already ships with the system. |
| Debugging | Bitcode: it has to be disassembled with `llvm-dis`. | Readable MSL; it opens in Xcode's frame capture. |
| Fine control (`precise`, `invariant`, NaN) | Total, at instruction level. | Enough: `[[invariant]]`, `precise::`, `MTLMathModeSafe`. |
| License | airconv is part of DXMT (LGPL-2.1). Copying code requires complying with it. | Our own code. |

**Recommendation: MSL for SM1-3 and DXBC. AIR only via Metal Shader Converter for DXIL (DX12).** I would revisit this decision with a single measurable criterion: if "Preparing shaders" (*Preparando shaders*) goes over ~60 s for the heaviest DX11 game on a base M1, try **MSC on converted DXBC** before writing our own airconv.

### 1.5 What `macky::ir` is missing for DXBC

`shader_ir.hpp` is designed for SM1-3. For the same IR to serve SM4/SM5 without breaking the hash later, it is missing:

1. **IR version inside the hash** (`kIrVersion` as the first field of `HashIrProgram`), so a format change invalidates the manifest instead of colliding silently.
2. **Stages:** `Geometry`, `Hull`, `Domain` in `ir::ShaderStage`.
3. **SM4+ register files:** `ConstBuffer` (cb#[n], with slot and offset), `Texture` (t#, separate from `Sampler`), `Uav` (u#), `ThreadGroupShared` (g#), `IndexableTemp` (x#).
4. **Types in operations:** SM4 is untyped integer/float in registers. It needs `IAdd`, `UDiv`, `And`, `Or`, `Xor`, `Shl`, `Ushr`, `Itof`, `Ftoi`, `Bfi`, `Ubfe`, `Countbits`, `IEq`/`ULt` comparisons, etc. An `IrType` field per instruction and a group of integer opcodes are enough.
5. **Resources:** `Load`, `Sample*` with offset, `Gather`, `ResInfo`, `LdStructured`, `StoreRaw`, atomics and `Sync`.
6. **Interpolation and system values:** `IrInterp` (`linear`, `centroid`, `sample`, `nointerpolation`) and `SV_*` in `IrSemantic` (`ClipDistance`, `CullDistance`, `RenderTargetArrayIndex`, `SampleIndex`, `Coverage`, `PrimitiveId`).
7. **`precise` per instruction** (DXBC marks it), to emit `precise::`/explicit `fma` and not depend on the global math mode.

---

## 2. Design of `render_core/gpu/` on Metal 4

### 2.1 Base decisions

- **Pure C++17 header, Objective-C++ (`.mm`) implementation with ARC.** The current backend is already ObjC++. The Metal 4 API comes out first in Objective-C, and ARC (automatic reference counting) frees us from retaining and releasing by hand, which is the typical source of leaks with `metal-cpp`. Metal types stay behind *pimpl* (a public class that only holds a pointer to its private implementation), as `MetalBackend` already does (C++ Core Guidelines I.27, `kb: cpp/core-guidelines#interfaces`). **Deviation to decide:** [PLAN.md](../PLAN.md) and `AGENTS.md` say "Metal via `metal-cpp`". I recommend correcting that line to say "pure C++ headers; ObjC++/ARC implementation". I do not touch it in this change.
- **No Direct3D enum in `gpu/`.** `D3DBLEND`, `D3DCMPFUNC`, `D3DTADDRESS`, etc. are translated in `frontends/d3d9/d3d9_to_gpu.cpp`, which is pure C++ and can be tested without a GPU. Fixed function, alpha test and fog are not GPU concepts either: they are **shader specializations** that the frontend decides.
- **Objects by opaque pointer, no `unordered_map` per draw.** Today `Draw` looks up each `uint64_t` handle in an `unordered_map` (buffers, textures, targets). `gpu/` hands out stable pointers with the hot data in public fields (`gpu_address`, `resource_id`, `cpu`). The D3D9 frontend stores the pointer in its COM object: zero lookups per draw.
- **Single timeline:** an `MTLSharedEvent` with a 64-bit value that goes up on each `Submit`. It replaces the atomic `completed` and the `addCompletedHandler`s (which `MTL4CommandBuffer` does not have). Everything that today is released "when the command buffer finishes" (ring blocks, destroyed resources, allocators) is released "when the event reaches N".
- **Deferred release:** `Destroy*` enqueues the object with the current timeline value and drops it when the GPU passes it. D3D9 releases textures that are still in flight.

### 2.2 Files

```text
include/macky/gpu/
  gpu_types.hpp        neutral enums + POD descriptors (no Metal, no D3D)
  gpu_device.hpp       GpuDevice, GpuBuffer, GpuTexture, GpuSampler, GpuDepthStencilState
  gpu_pipeline.hpp     GpuShader, GpuPipelineDesc, GpuPipeline, GpuCompiler
  gpu_commands.hpp     GpuCommandList, GpuRenderPassDesc, barriers
  gpu_ring.hpp         GpuRingBuffer
  gpu_presenter.hpp    GpuPresenter
src/render_core/gpu/
  gpu_device.mm  gpu_residency.mm  gpu_commands.mm  gpu_compiler.mm
  gpu_ring.mm    gpu_presenter.mm  gpu_formats.mm (gpu_types → MTL*)
src/render_core/frontends/d3d9/
  d3d9_to_gpu.cpp      D3DBLEND/D3DCMPFUNC/... → gpu_types (pure, with test)
  d3d9_backend.mm      what is MetalBackend today, now on top of gpu/
```

### 2.3 Proposed interface (summary)

```cpp
namespace macky::gpu {

// ---- gpu_types.hpp: neutral vocabulary ------------------------------------------------
enum class GpuFormat : uint16_t { Invalid, BGRA8, BGRA8_sRGB, RGBA8, RGBA16F, RGBA32F, R16Uint,
                                  BC1, BC1_sRGB, BC2, BC2_sRGB, BC3, BC3_sRGB, D32F_S8, /*...*/ };
enum class GpuVertexFormat : uint8_t { Invalid, Float1, Float2, Float3, Float4, UChar4N_BGRA,
                                       UChar4N, UChar4, Short2N, Short4N, Short2, Short4,
                                       UShort2N, UShort4N, Half2, Half4 };
enum class GpuBlendFactor : uint8_t { Zero, One, SrcColor, OneMinusSrcColor, SrcAlpha, /*...*/
                                      SrcAlphaSaturate, BlendColor, OneMinusBlendColor };
enum class GpuBlendOp : uint8_t { Add, Subtract, ReverseSubtract, Min, Max };
enum class GpuCompare : uint8_t { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };
enum class GpuStencilOp : uint8_t { Keep, Zero, Replace, IncrClamp, DecrClamp, Invert, IncrWrap, DecrWrap };
enum class GpuCull : uint8_t { None, Front, Back };
enum class GpuWinding : uint8_t { Clockwise, CounterClockwise };
enum class GpuAddress : uint8_t { Repeat, MirrorRepeat, ClampToEdge, ClampToBorder, MirrorClampToEdge };
enum class GpuFilter : uint8_t { Nearest, Linear };
enum class GpuMipFilter : uint8_t { None, Nearest, Linear };
enum class GpuPrimitive : uint8_t { Points, Lines, LineStrip, Triangles, TriangleStrip };
enum class GpuTextureType : uint8_t { Tex2D, Tex2DArray, Cube, Tex3D };
enum GpuUsage : uint8_t { kUsageSampled = 1, kUsageRenderTarget = 2, kUsageStorage = 4 };
enum GpuStage : uint8_t { kStageVertex = 1, kStageFragment = 2, kStageCompute = 4, kStageBlit = 8,
                          kStageObject = 16, kStageMesh = 32 };       // for barriers and tables
using GpuTimeline = uint64_t;                                         // MTLSharedEvent value

// ---- gpu_device.hpp ---------------------------------------------------------------------
struct GpuBuffer  { uint64_t gpu_address; void* cpu; size_t size; /* private: id<MTLBuffer> */ };
struct GpuTexture { uint64_t resource_id; GpuTextureDesc desc;      /* private: id<MTLTexture>, sRGB view */ };
struct GpuSampler { uint64_t resource_id; };                          // cached by GpuSamplerDesc
struct GpuDepthStencilState;                                          // cached by GpuDepthStencilDesc

struct GpuSamplerDesc {           // POD, hashed by bytes
    GpuAddress u, v, w; GpuFilter mag, min; GpuMipFilter mip;
    uint8_t max_anisotropy; float lod_min_clamp, lod_bias; uint32_t border_rgba; GpuCompare compare;
};

class GpuDevice {
public:
    static std::unique_ptr<GpuDevice> Create();                       // MTLCreateSystemDefaultDevice + MTL4CommandQueue
    GpuBuffer*  CreateBuffer(size_t bytes, bool cpu_visible);         // Shared or Private; enters the residency set
    GpuTexture* CreateTexture(const GpuTextureDesc&);
    GpuTexture* WrapGuestMemory(void* page_aligned, size_t bytes, const GpuTextureDesc&); // DDraw bytesNoCopy
    GpuSampler* GetSampler(const GpuSamplerDesc&);                    // cache, lives as long as the device
    GpuDepthStencilState* GetDepthStencil(const GpuDepthStencilDesc&);
    void Destroy(GpuBuffer*); void Destroy(GpuTexture*);              // deferred until CompletedValue()

    GpuCompiler& Compiler();
    GpuCommandList* BeginCommandList();                               // allocator of the frame in flight
    GpuTimeline Submit(GpuCommandList*);                              // commit + signal(timeline)
    GpuTimeline CompletedValue() const;                               // MTLSharedEvent.signaledValue
    void Wait(GpuTimeline);                                           // readback and tests only
    void BeginFrame();                                                // waits for the slot (3 in flight) and resets its allocator

    std::string Name() const; uint64_t RecommendedWorkingSet() const; bool SupportsBC() const;
};

// ---- gpu_ring.hpp: same as today, but retired by timeline -------------------------------
struct GpuAllocation { void* cpu; uint64_t gpu_address; };
class GpuRingBuffer {
public:
    GpuAllocation Allocate(size_t bytes, size_t align = 256);
    void Retire(GpuTimeline);       // used blocks go back to the free list when CompletedValue() >= t
};

// ---- gpu_pipeline.hpp --------------------------------------------------------------------
struct GpuShader;                   // MTLFunction (+ MTLLibrary); hash = HashIrProgram or bytecode hash
struct GpuVertexLayout { struct Attr { uint8_t location, stream; GpuVertexFormat fmt; uint16_t offset; };
                         Attr attrs[16]; uint8_t attr_count; uint16_t strides[16]; uint16_t stream_mask; };
struct GpuColorAttachment { GpuFormat format; bool blend; GpuBlendFactor src_rgb, dst_rgb, src_a, dst_a;
                            GpuBlendOp op_rgb, op_a; uint8_t write_mask; };
struct GpuPipelineDesc {            // POD without padding: what PipelineKey is today, now without D3D enums
    uint64_t vertex_shader, fragment_shader;
    uint32_t specialization;        // function constant bits (fixed function, alpha test, fog)
    GpuVertexLayout layout;
    GpuColorAttachment color[4]; uint8_t color_count;
    GpuFormat depth_stencil_format; uint8_t sample_count; GpuPrimitive topology_class;
};
struct GpuPipeline;

class GpuCompiler {                 // wraps MTL4Compiler
public:
    GpuShader* CompileMsl(const std::string& msl, const char* entry, uint64_t hash);   // MTL4LibraryDescriptor
    GpuShader* LoadMetallib(const void* data, size_t size, const char* entry, uint64_t hash); // DXIL via MSC
    GpuPipeline* GetPipeline(const GpuPipelineDesc&);           // cache; specializes on top of the unspecialized base
    void PrewarmAsync(const GpuPipelineDesc*, size_t n, std::function<void(size_t done)>); // "Preparing shaders"
    bool OpenArchive(const std::string& path);                  // MTL4Archive → lookupArchives
    bool SerializeArchive(const std::string& path);             // MTL4PipelineDataSetSerializer, atomic write
};

// ---- gpu_commands.hpp: wraps MTL4CommandBuffer + encoders + MTL4ArgumentTable -----------
struct GpuRenderPassDesc {
    struct Color { GpuTexture* tex; bool clear; float rgba[4]; bool store = true; } color[4]; uint8_t color_count;
    GpuTexture* depth_stencil; bool clear_depth, clear_stencil; float depth; uint8_t stencil;
};
class GpuCommandList {
public:
    void BeginRenderPass(const GpuRenderPassDesc&);   // merges with the previous one if the attachments match
    void SetPipeline(GpuPipeline*);
    void SetDepthStencil(GpuDepthStencilState*, uint32_t front_ref, uint32_t back_ref);
    void SetRasterState(GpuCull, GpuWinding, float depth_bias, float slope_bias, bool wireframe);
    void SetViewport(const float xywh_znear_zfar[6]); void SetScissor(int32_t x, int32_t y, uint32_t w, uint32_t h);
    void SetBlendColor(const float rgba[4]);
    void SetVertexBuffer(uint32_t slot, uint64_t gpu_address, uint32_t stride);
    void SetBuffer(uint8_t stages, uint32_t slot, uint64_t gpu_address);   // CB / ring
    void SetTexture(uint8_t stages, uint32_t slot, const GpuTexture*);
    void SetSampler(uint8_t stages, uint32_t slot, const GpuSampler*);
    void Draw(uint32_t first, uint32_t count, uint32_t instances = 1);
    void DrawIndexed(uint64_t index_address, bool index32, uint32_t count, int32_t base_vertex, uint32_t instances = 1);
    void EndRenderPass();

    void UploadTexture(GpuTexture*, uint32_t level, uint32_t slice, GpuAllocation src, uint32_t pitch, uint32_t slice_pitch);
    void CopyBuffer(uint64_t dst, uint64_t src, size_t bytes);
    void GenerateMipmaps(GpuTexture*);
    void Barrier(uint8_t after_stages, uint8_t before_stages);   // barrierAfterQueueStages:beforeStages:
    GpuRingBuffer& Ring();
};

// ---- gpu_presenter.hpp -------------------------------------------------------------------
enum class GpuScale : uint8_t { Nearest, Integer, Bilinear, MetalFXSpatial /* mod, off */ };
class GpuPresenter {
public:
    explicit GpuPresenter(GpuDevice&);
    void Attach(void* ca_metal_layer);                  // nullptr = release
    bool Present(GpuCommandList*, const GpuTexture* src, GpuScale, const float* p8_palette = nullptr);
    // waitForDrawable → scaling pass (or MTL4FXSpatialScaler) → signalDrawable → present
};

} // namespace macky::gpu
```

### 2.4 How each piece maps to Metal 4

| Piece | Metal 4 (verified in the SDK) | Detail that matters |
|---|---|---|
| Queue and submission | `MTL4CommandQueue`, `commit:count:options:` | `MTL4CommitOptions addFeedbackHandler:` gives GPU times for the measurement harness against CrossOver. |
| `GpuCommandList` | `MTL4CommandBuffer` + `MTL4CommandAllocator` | **3 allocators** (one per frame in flight). `BeginFrame` waits until `timeline >= frame-3` and calls `reset`. One allocator per thread allows recording in parallel: the basis for D3D11 deferred contexts. |
| Bindings | `MTL4ArgumentTable` (`setAddress:`, `setAddress:attributeStride:`, `setTexture:`, `setSamplerState:`) | One table per stage, reused between draws. Only dirty slots are rewritten. |
| Residency | `MTLResidencySet` + `addResidencySet:` on the queue | One long-lived set: every `CreateBuffer`/`CreateTexture` enters, `Destroy` leaves on retirement. `commit` of the set once per `Submit`, only if it changed. Ring blocks enter when created and do not leave while they are on the free list. |
| Hazards | `barrierAfterQueueStages:beforeStages:visibilityOptions:` | **Metal 4 does not track hazards on its own.** Today Metal protects us in two cases that in Metal 4 have to be covered by hand: (1) **render-to-texture** (RT written and then sampled: `Fragment → Fragment\|Vertex` barrier when closing the pass) and (2) **blit uploads** (`UploadTextureLevel`, `GenerateMipmaps`: `Blit → Vertex\|Fragment` barrier). At first, a conservative barrier at every pass boundary; it is refined with Metal System Trace. |
| CPU synchronization | `MTLSharedEvent` | `signalEvent:value:` on the queue at the end of each `Submit`. `Wait` = `waitUntilSignaledValue:timeoutMS:`. Replaces `waitUntilCompleted`. |
| Compilation | `MTL4Compiler` (`newLibraryWithDescriptor:`, `newRenderPipelineStateWithDescriptor:compilerTaskOptions:`) | `MTL4CompilerTaskOptions.lookupArchives` reads `MTL4Archive`. `MTL4CompilerDescriptor.pipelineDataSetSerializer` collects what was compiled to write the archive at install time. **Replaces `MTLBinaryArchive`.** |
| Unspecialized pipelines | `MTL4BlendStateUnspecialized`, `MTLPixelFormatUnspecialized`, `newRenderPipelineStateBySpecializationWithDescriptor:` | **The biggest gain for D3D9.** Today each combination of blend and write mask compiles a full pipeline. With Metal 4 one base is compiled per shader + layout, and blend/`writeMask`/format are specialized without going through the compiler again. In practice, the AOT manifest stops exploding with blend states. |
| Samplers | `MTLSamplerDescriptor.lodBias` (`API_AVAILABLE(macos(26.0))`) | **Closes the pending `D3DSAMP_MIPMAPLODBIAS` item** documented in `render_core.hpp`: the bias goes in the sampler and not in the shader. |
| Presentation | `waitForDrawable:` / `signalDrawable:` on the queue | The presenter no longer needs a separate command buffer per frame. |

### 2.5 Migration plan from `metal_backend.mm` to `gpu/`

**Contract that does not break:** the public API of `MetalBackend` in `render_core.hpp`, used by `x86_d3d9_bridge.cpp`, `d3d9_device.cpp` (frozen demo) and two tests. `sims2-mac` includes nothing from `render_core` directly: everything goes through the bridge.

**Closing each step (all mandatory):**
1. `ctest` 12/12 on real Metal (`win32_vfs`, `x86_recomp`, `shader_translator`, `audio_winmm`, `win32_system`, `x86_hybrid`, `ddraw_blit`, `d3d9_bridge`, `ddraw`, `ddraw_presenter`, `shader_aot`, `softraster`).
2. `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` with no errors in `d3d9_bridge` and `ddraw_presenter`.
3. Packaged `sims2-mac`: enter the neighborhood and a lot, with a capture compared against the previous step's and the counter `fallbacks=0`.
4. One commit per step, with the measurement in the message.

| # | Step | What changes | Risk and how it is contained |
|---|---|---|---|
| **0** | **Safety net** | `test_d3d9_bridge` stores reference images (BGRA + depth) of its current scenes and compares byte by byte, with a 1 LSB tolerance only in filtering. `test_d3d9_to_gpu` is added (test 13, no GPU). | None: tests only. Without this step there is no way to know whether a later step changed the image. |
| **1** | **Neutral vocabulary** | `gpu_types.hpp` is created. `d3d9_to_gpu.cpp` is written with the functions that today live in `metal_backend.mm:847-971` (`ToMtlBlend`, `ToMtlCompare`, `ToMtlStencilOp`…) split in two: D3D→gpu (frontend) and gpu→MTL (`gpu_formats.mm`). `MetalBackend::Draw` calls both. | Low. `test_d3d9_to_gpu` covers every D3D value, including `D3DBLEND_BOTHSRCALPHA` and `BOTHINVSRCALPHA` (`ResolveBothBlend`). |
| **2** | **Extract without changing Metal** | `GpuRingBuffer`, `PipelineKey`→`GpuPipelineDesc`, `shader_cache` and the sampler/depth-stencil caches move to `src/render_core/gpu/` **still on Metal 3** (`MTLCommandQueue`). `MetalBackend::Impl` uses them. | Low: it is moving code. `metal_backend.mm` should drop from ~2,400 to ~1,400 lines. |
| **3** | **Handles → pointers** | `Impl` stores `GpuBuffer*`/`GpuTexture*` instead of `id<MTL…>` in its `unordered_map`s. The bridge still sees `uint64_t`: the map stays only at the `MetalBackend` boundary and `Draw` resolves once per resource. **Recommended** (not essential): the bridge stores the pointer in its COM object and the lookup is removed. | Medium: renaming (`Busy`/`last_use`) shows up here. It is kept as is, now on top of `GpuTimeline`. |
| **4** | **Timeline** | `MTLSharedEvent` replaces `completed` + `addCompletedHandler` (lines 268 and 560). Deferred `Destroy*`. `ring.Retire(t)`. | Medium. Validate with ASan that there is no *use-after-free* of textures in flight (D3D9 releases textures the GPU is still reading). |
| **5** | **Everything through the ring** | `setVertexBytes`/`setFragmentBytes` disappear (lines 1667, 2107, 2116, 2131, 2159): fixed-function uniforms and `MslShaderMisc` go to the ring and are bound by address. | Low. It can still be done on Metal 3 and the images compared. |
| **6** | **Metal 4 submission** | Real `GpuDevice`/`GpuCommandList`: `MTL4CommandQueue`, 3 allocators, `MTL4ArgumentTable`, `MTLResidencySet` and conservative barriers at every pass boundary and after every blit. `MetalBackend` becomes a facade over `GpuDevice`. During this step `MACKY_GPU_LEGACY=1` is kept to go back to the Metal 3 path and compare in the `.app`. | **High.** Typical errors: a resource outside the residency set (black texture or *GPU fault*) and missing barriers (flicker in render-to-texture). It is contained with the debug layer, the step 0 images and the legacy switch. |
| **7** | **Metal 4 compiler** | `GpuCompiler` on `MTL4Compiler`: **unspecialized** base pipelines + blend/`writeMask` specialization. `MTL4Archive` + `MTL4PipelineDataSetSerializer` replace `metal_pipelines_v<N>.binarchive` (`N` is bumped to invalidate old archives). `ShaderAotPreparer` and the manifest move to the new key. `lodBias` to the sampler. Compiled with `MTLMathModeSafe` (action A3). | Medium. The first run recompiles everything: announce it in "Preparing shaders". Measure AOT time before and after on the same Mac. |
| **8** | **Presentation** | `GpuPresenter` with `waitForDrawable`/`signalDrawable`. `PresentRenderTargetToLayer` and `ddraw_presenter.mm` rely on it (the P8 palette and color key do not change). | Medium: `test_ddraw_presenter` and the `bytesNoCopy` path (`WrapGuestMemory`) must stay copy-free. |
| **9** | **Cleanup and measurement** | The Metal 3 path and `MACKY_GPU_LEGACY` are deleted (confirm with Esteban before deleting). Full measurement against CrossOver/Sikarugir with `sims2-mac` (average FPS and 1 % low, CPU ms in `Draw`, memory and energy). | Without measurement it is not considered done (performance rule). |

**Order and parallelism:** 0 → 1 → 2 are the base. 3, 4 and 5 are independent of each other and can be done in any order. 6 needs 3-5. 7 and 8 need 6 and are independent of each other. The board item *"Decouple `gpu/` from D3D9 enums"* corresponds to steps 1-2.

**Crossover with open work:** the in-progress item *"D3D9 P1 (8 FFP lights + point sprites)"* touches `Draw` and the fixed-function uniforms. It is best to close it **before** step 5, or do it directly on the ring, so the same block is not migrated twice.

---

## 3. What does NOT apply and what to adopt

### 3.1 Does not apply to `macky-core`

| DXMT pattern | Why not |
|---|---|
| `winemetal` (PE ↔ *unix call* ↔ `.so`), building with mingw, `WINEDLLOVERRIDES`, patching `winemac` visibility | There is no Wine. Our shims run natively in the same ARM64 process. |
| x86_64 binary under Rosetta 2 | Forbidden by the performance rule. |
| Handling WoW64 and 32-bit pointers on the Unix side | The 32-bit guest already lives in the `x86_recomp` arenas. Metal never sees guest pointers, except `bytesNoCopy`, which we already solved with aligned pages. |
| `winemac`/`macdrv` windows to get the `CAMetalLayer` | The layer comes directly from SDL/Cocoa (`SetPresentLayer`). |
| Compiling in game with a disk cache as the main path | We compile everything at install time. The in-game cache only covers what slipped past the manifest, and that counts as a manifest bug. |
| User-configurable `dxgi.customVendorId`/`DeviceId` | If a game needs a specific vendor ID, it is documented in its `AGENTS.md` with evidence from the executable (fidelity rule). It is not a knob. |
| Intel/AMD support and Metal 3.1/3.2 (`shaderMetalVersion`) | Only Apple Silicon and macOS 26 (closed decision). |
| airconv / embedded LLVM | See [§1.4](#14-dxbc--air-airconv-vs-dxbc--mackyir--msl). |
| Copying source code | LGPL-2.1: linking or copying brings license obligations for the `.app`. We study the design and write our own. |

### 3.2 Do adopt (concrete actions)

| # | Action | Where | When |
|---|---|---|---|
| **A1** | Clear at the start of the pass → `loadAction = Clear` instead of drawing a quad. Merge consecutive passes with the same attachments. | `ClearRenderTarget` → `GpuCommandList::BeginRenderPass` | Step 6 (or earlier, on Metal 3: the benefit is the same) |
| **A2** | `MTL4ArgumentTable` + `MTLResidencySet` | `gpu/` | Step 6 |
| **A3** | **Numeric fidelity:** compile MSL with `MTLMathModeSafe`, mark the VS output position with `[[invariant]]` and emit `precise::` where the IR asks for it. Equivalent to DXMT's `defuseFma` and avoids *z-fighting* when a game draws the same mesh in several passes with `D3DCMP_EQUAL` or `LESSEQUAL`. | MSL emitter, `metal_backend.mm:673`, `shader_aot.mm:428` | Step 7. Before that, check with a capture whether there is already *z-fighting* in `sims2-mac` |
| **A4** | Sample NaN as 0 (`sampleNaNToZero`) **only if** a game needs it and with evidence that the original D3D hardware did it. | MSL emitter, per-game option | When the symptom shows up; record it in [sintomas.md](sintomas.md) |
| **A5** | Encoding thread separate from the game thread, fed by `cmd_stream` | `gpu/cmd_stream` | Before D3D11. For D3D9, first measure whether `Draw` weighs on the game thread |
| **A6** | GS and tessellation via mesh shaders, with native tessellation when it is enough | `shader/msl` + `gpu/` | When a DX10/11 game asks for it in its Phase 0 |
| **A7** | Debug variables equivalent to DXMT's: `MACKY_CAPTURE_FRAME=<n>` (Xcode GPU capture at frame n) and `MACKY_LOG_LEVEL` | `gpu_device.mm` | Step 6: it helps debug the barriers |
| **A8** | `lodBias` in the sampler (macOS 26) | `GetSampler` | Step 7 |

### 3.3 MetalFX Spatial Upscaling: a mod, not an adaptation

DXMT offers it in the *swapchain* (`DXMT_METALFX_SPATIAL_SWAPCHAIN=1` + `d3d11.metalSpatialUpscaleFactor`). The macOS 26 SDK ships `MTL4FXSpatialScaler`, which is created with our same `MTL4Compiler`, so technically it fits in `GpuPresenter` as one more scaling mode.

**My recommendation: do not use it as a Retina adaptation. Classify it as a mod.**

- **Fidelity:** the spatial scaler *reconstructs* edges and adds sharpness. The result has detail the original never drew. Under the main rule, that is a design change. The only allowed adaptation is the one the Mac requires: showing the original frame on a Retina screen, and for that we already have Nearest, Integer and Bilinear (`ddraw_presenter`).
- **Quality in classic games:** MetalFX is trained for modern 3D scenes with antialiasing. On the interface and text of *The Sims 2*, and above all on pixel art and 8-bit DirectDraw (*The Sims 1*, *Tarzan*), it leaves halos and edges with *ringing* (light and dark waves next to edges). There, integer scaling is more faithful and sharper.
- **Performance:** these games render at 640×480-1280×1024. The GPU has plenty of headroom to ask the game for its highest native resolution (resolution choice is already handled by `macky-store`). That is faithful and needs no scaler.
- **When yes:** as a mod off by default (`GpuScale::MetalFXSpatial`), only for 3D games, only once the faithful port is finished and only if Esteban asks for it. It is applied to the 3D scene before compositing the interface if the game allows separating them; otherwise, to the whole frame, warning that text loses sharpness. It is ruled out for DirectDraw.

---

## 4. Decisions that need Esteban

1. **`metal-cpp` vs ObjC++/ARC** ([§2.1](#21-base-decisions)): I recommend ObjC++ behind pure C++ headers and correcting `PLAN.md`/`AGENTS.md`.
2. **`MACKY_GPU_LEGACY` switch during step 6:** I recommend keeping it until step 9 is measured and then deleting it (it is a code deletion: confirm first).
3. **Classify MetalFX as a mod** ([§3.3](#33-metalfx-spatial-upscaling-a-mod-not-an-adaptation)) and note it on the board as an idea for after the faithful port.
4. **Optional step 3** (the bridge stores `GpuBuffer*` pointers): I recommend doing it because it removes the `unordered_map` lookups in `Draw`. It changes `x86_d3d9_bridge.cpp`, not just the backend.
