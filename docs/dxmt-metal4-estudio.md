# Estudio DXMT / airconv y diseño de `render_core/gpu/` sobre Metal 4

Informe técnico para el ítem del Kanban *"Estudio `DXMT`/`airconv` + diseño de `render_core/gpu/` en Metal 4"*. Parte de [directx-arquitectura.md](directx-arquitectura.md), [render_core.hpp](../include/macky/render_core.hpp), [shader_ir.hpp](../include/macky/shader_ir.hpp) y del estado real de [metal_backend.mm](../src/render_core/metal_backend.mm) (2 387 líneas, Objective-C++ con ARC).

**Fuentes y nivel de certeza**

| Dato | Fuente | Certeza |
|---|---|---|
| Licencia, requisitos, opciones de `dxmt.conf`, MetalFX en DXMT | README, wiki y `dxmt.conf` de `3Shain/dxmt`, leídos el 2026-11-30 | Verificado |
| Nombres y disponibilidad de API de Metal 4 y MetalFX | Headers de `MacOSX.sdk` (Xcode instalado): `MTL4*.h`, `MTLResidencySet.h`, `MTLSampler.h`, `MTL4FXSpatialScaler.h` | Verificado |
| Funcionamiento interno de DXMT (airconv, argument buffers, GS/teselación por mesh shaders, hilo de encoding) | Lectura previa del código fuente. La documentación pública **no lo describe** | **A verificar** contra el commit actual antes de copiar un diseño |

---

## 0. Resumen ejecutivo

1. **DXMT confirma la arquitectura que ya elegimos:** D3D11 directo a Metal, sin Vulkan, con estado en caché y un hilo que codifica Metal aparte del hilo del juego. Lo que vale copiar son **ideas**, no código: DXMT es LGPL-2.1 y está atado a Wine.
2. **Shaders: nos quedamos con `DXBC/SM1-3 → macky::ir → MSL`.** airconv (DXBC → AIR con LLVM 15) existe para bajar la latencia de compilar *en partida*. Nosotros compilamos todo al instalar, así que esa ventaja desaparece y quedan sus costos: AIR no está documentado, depende de una versión exacta de LLVM y puede romperse con cada macOS. El único camino a AIR que adoptamos es el oficial: **DXIL → Metal Shader Converter** para DX12.
3. **`gpu/` se escribe sobre Metal 4** con cinco piezas que cambian el backend de hoy: `MTL4CommandAllocator` por frame en vuelo, `MTL4ArgumentTable` en vez de `set*Buffer`/`set*Bytes`, un `MTLResidencySet` único, un `MTLSharedEvent` como línea de tiempo, y `MTL4Compiler` con pipelines **no especializadas** (blend y máscara de escritura se especializan después, sin recompilar el shader).
4. **La migración se hace detrás de `MetalBackend`**, sin cambiar su API pública. `sims2-mac` solo llega al backend por `x86_d3d9_bridge.cpp`, así que mientras `render_core.hpp` siga compilando igual, el juego no se entera. Son 9 pasos y cada uno se cierra con 12/12 en `ctest`, `MTL_DEBUG_LAYER=1` y una prueba en `.app`.
5. **MetalFX Spatial no es una adaptación de Retina: es un mod.** Cambia la imagen del original (inventa detalle y deja halos en texto y pixel art). La adaptación que sí está permitida es el escalado que ya tenemos (Nearest / Integer / Bilinear). MetalFX queda como mod opcional para juegos 3D, apagado por defecto, y solo cuando el port fiel esté terminado ([§3.3](#33-metalfx-spatial-upscaling-mod-no-adaptación)).

---

## 1. Qué aprender de DXMT y airconv

### 1.1 Cómo traduce D3D10/11 directo a Metal

| Aspecto | DXMT | Lección para `macky-core` |
|---|---|---|
| **Capas** | `d3d11.dll` / `dxgi.dll` (PE, compilados con mingw) → `winemetal.dll` → *unix call* de Wine → `winemetal.so` (Mach-O x86_64) → Metal. `d3d10core` es una fachada sobre `d3d11`. | Igual que nuestro plan para DX10. Nos ahorramos el salto PE↔Unix: el shim `x86_*` ya corre nativo en ARM64. |
| **Grabar y reproducir** *(a verificar)* | El hilo del juego graba los comandos D3D11 en *chunks* propios. Un hilo aparte los convierte en encoders Metal al hacer `Flush`/`Present`. | Es la regla 2 de [PLAN.md](../PLAN.md). Confirma que `cmd_stream` tiene que existir antes de D3D11, no después. |
| **Fusión de pasadas** *(a verificar)* | Junta *render passes* consecutivos con los mismos attachments y convierte un `ClearRenderTargetView` al inicio de la pasada en `loadAction = Clear`. | **Adoptar ya en D3D9.** Hoy `ClearRenderTarget` dibuja un cuadrado con `clear_pipelines`. En las GPU de Apple (TBDR: el render se resuelve por *tiles* en memoria del chip), un clear de pantalla completa como `loadAction` sale casi gratis; un cuadrado dibujado no. |
| **`Map(DISCARD)`** | Renombra el buffer usando un *staging* en anillo. | Ya lo tenemos (`BufferUpdate::Discard` + `GpuRingBuffer`). |
| **Perillas de fidelidad** (`dxmt.conf`) | `d3d11.defuseFma` (evita que el compilador funda `mul+add` en `fma`), `d3d11.sampleNaNToZero`, `d3d11.maxTessFactor`, `dxgi.customVendorId`/`DeviceId`. | **Las dos primeras son bugs de fidelidad que también nos van a salir.** `fma` cambia el último bit de las posiciones: aparecen *z-fighting* (parpadeo entre superficies casi coplanares) y grietas entre mallas que en D3D quedaban selladas. Hoy compilamos MSL con `MTLCompileOptions` por defecto, que permite matemática rápida. Ver acción A3. |
| **Caché de shaders** | `DXMT_SHADER_CACHE`, `DXMT_SHADER_CACHE_PATH`. Compila en partida y guarda el resultado. | Nosotros compilamos al instalar (`ShaderAotPreparer`). Lo único que copiamos es la variable para apagar la caché en mediciones; ya existe como `MACKY_NO_SHADER_CACHE`. |

### 1.2 Argument Buffers y bindless

*(Mecánica interna a verificar en el código de DXMT.)* DXMT no llama `setBuffer`/`setTexture` por slot. Por cada etapa arma un *argument buffer*: un bloque de memoria GPU donde escribe directamente las direcciones (`gpuAddress`) de los constant buffers y los identificadores (`gpuResourceID`) de texturas y samplers. Después declara los recursos usados (`useResource`) para que Metal los mantenga en memoria. Las ventajas: una sola llamada de enlace por draw y nada de validación de Metal por slot.

**En Metal 4 esto ya no se emula: es la API.** `MTL4ArgumentTable` (verificado en `MTL4ArgumentTable.h`) recibe exactamente esas tres cosas:

```objc
[table setAddress:buf.gpuAddress + off atIndex:i];                      // CB / VB / ring
[table setAddress:vb.gpuAddress attributeStride:stride atIndex:i];      // vertex buffer con stride
[table setTexture:tex.gpuResourceID atIndex:i];
[table setSamplerState:smp.gpuResourceID atIndex:i];
```

La residencia pasa de `useResource` por encoder a un `MTLResidencySet` que se agrega una vez a la cola (`addResidencySet:`).

**Consecuencias para nosotros:**

- **D3D9/DDraw:** no hace falta *bindless* real. Una `MTL4ArgumentTable` por etapa, con los slots fijos que ya usa el emisor MSL (`kMslVsConstBuffer`, `kMslPsConstBuffer`, samplers 0-15), alcanza. Ganamos lo mismo que DXMT sin tocar el MSL generado.
- **`setVertexBytes`/`setFragmentBytes` no existen en Metal 4.** Hoy los usamos para `MslShaderMisc` y para los uniforms de función fija (`metal_backend.mm:1667, 2107, 2116, 2131, 2159`). Todo eso pasa al ring y se enlaza por dirección. Es un cambio mecánico, pero obligatorio.
- **DX12:** heap plano de descriptores = un `MTLBuffer` de `IRDescriptorTableEntry` (formato de Metal Shader Converter), enlazado como argument buffer de nivel superior. Mapeo casi 1:1, como ya dice [directx-arquitectura.md](directx-arquitectura.md).
- **DX11:** argument buffer por etapa reconstruido solo cuando cambia un slot (bits sucios), con el mismo patrón de DXMT.

### 1.3 Teselación, geometry shaders y stream output en Metal

Metal no tiene geometry shaders. Su teselación nativa es distinta a la de D3D11: los factores salen de un *compute kernel*, el *domain shader* se vuelve una *post-tessellation vertex function*, no hay `isoline` y el factor máximo es 64.

| Etapa D3D11 | Opción A: emulación con compute | Opción B: mesh shaders *(lo que entendemos que hace DXMT; a verificar)* | Nuestra elección |
|---|---|---|---|
| **Geometry shader** | Un compute escribe vértices a un buffer y después se dibuja. Dos pasadas, memoria intermedia y orden de primitivas a mano. | **Object shader** = VS por primitiva. **Mesh shader** = GS, que emite hasta N vértices/primitivas a la etapa de rasterizado. Una sola pasada. | **B.** Todo Apple Silicon (M1 en adelante, Apple7+) soporta mesh shaders (`MTL4MeshRenderPipeline.h`), y solo apuntamos a Apple Silicon. |
| **Hull + Domain** | Teselación nativa: kernel de factores + post-tessellation VF. No cubre `isoline` ni todos los modos de partición de D3D. | Object shader = VS + HS (factores). Mesh shader = teselador fijo en software + DS. Cubre todos los modos a cambio de más ALU. | **Nativa primero** cuando el juego use tri/quad con partición soportada; **B** para lo demás. `maxTessFactor` = 64 como en DXMT. |
| **Stream output** | Vertex function sin rasterizado que escribe a un `device` buffer. | Igual. | Igual. |

**Hoy no aplica a nada:** ningún juego actual (D3D9) usa GS ni teselación. Lo que sí hay que hacer ya es **reservar en `macky::ir` las etapas `Geometry`, `Hull` y `Domain`** (ver [§1.5](#15-lo-que-le-falta-a-macky-ir-para-dxbc)), para que el hash del manifiesto no cambie de formato cuando lleguen.

### 1.4 DXBC → AIR (airconv) vs DXBC → `macky::ir` → MSL

airconv construye directamente un módulo LLVM con intrínsecos y metadatos AIR, lo empaqueta como `metallib` en memoria y se lo pasa a Metal (`newLibraryWithData`). Así se salta el frontend de MSL (parseo y optimización de Clang). El requisito de compilación de DXMT, *"LLVM 15 (exact major version)"*, es consistente con esto.

| Criterio | airconv (DXBC → AIR) | Nuestro camino (→ IR → MSL) |
|---|---|---|
| Tiempo de compilación | **Gana**: se salta el frontend de MSL (no medimos cuánto; habría que medirlo antes de usarlo como argumento). | Más lento, pero **ocurre al instalar**, nunca en partida. |
| Estabilidad entre versiones de macOS | AIR es formato interno de Apple, sin documentación. Un cambio de versión de AIR rompe el traductor. | MSL es API pública y estable. |
| Dependencias | LLVM con versión exacta (decenas de MB enlazados y compilación del proyecto mucho más lenta). | Ninguna: `MTL4Compiler` ya viene en el sistema. |
| Depuración | Bitcode: hay que desensamblar con `llvm-dis`. | MSL legible; se abre en la captura de frames de Xcode. |
| Control fino (`precise`, `invariant`, NaN) | Total, a nivel de instrucción. | Suficiente: `[[invariant]]`, `precise::`, `MTLMathModeSafe`. |
| Licencia | airconv es parte de DXMT (LGPL-2.1). Copiar código obliga a cumplirla. | Código propio. |

**Recomendación: MSL para SM1-3 y DXBC. AIR solo vía Metal Shader Converter para DXIL (DX12).** Revisaría esta decisión con un único criterio medible: si "Preparando shaders" pasa de ~60 s en el juego DX11 más pesado en un M1 base, se prueba **MSC sobre DXBC convertido** antes que escribir un airconv propio.

### 1.5 Lo que le falta a `macky::ir` para DXBC

`shader_ir.hpp` está pensado para SM1-3. Para que el mismo IR sirva para SM4/SM5 sin romper el hash más adelante, faltan:

1. **Versión del IR dentro del hash** (`kIrVersion` como primer campo de `HashIrProgram`), para que un cambio de formato invalide el manifiesto en vez de chocar en silencio.
2. **Etapas:** `Geometry`, `Hull`, `Domain` en `ir::ShaderStage`.
3. **Archivos de registro de SM4+:** `ConstBuffer` (cb#[n], con slot y offset), `Texture` (t#, separado de `Sampler`), `Uav` (u#), `ThreadGroupShared` (g#), `IndexableTemp` (x#).
4. **Tipos en las operaciones:** SM4 es entero/float sin tipo en los registros. Hacen falta `IAdd`, `UDiv`, `And`, `Or`, `Xor`, `Shl`, `Ushr`, `Itof`, `Ftoi`, `Bfi`, `Ubfe`, `Countbits`, comparaciones `IEq`/`ULt`, etc. Bastan un campo `IrType` por instrucción y un grupo de opcodes enteros.
5. **Recursos:** `Load`, `Sample*` con offset, `Gather`, `ResInfo`, `LdStructured`, `StoreRaw`, atómicos y `Sync`.
6. **Interpolación y valores de sistema:** `IrInterp` (`linear`, `centroid`, `sample`, `nointerpolation`) y `SV_*` en `IrSemantic` (`ClipDistance`, `CullDistance`, `RenderTargetArrayIndex`, `SampleIndex`, `Coverage`, `PrimitiveId`).
7. **`precise` por instrucción** (DXBC lo marca), para emitir `precise::`/`fma` explícita y no depender del modo de matemática global.

---

## 2. Diseño de `render_core/gpu/` sobre Metal 4

### 2.1 Decisiones de base

- **Header C++17 puro, implementación Objective-C++ (`.mm`) con ARC.** El backend actual ya es ObjC++. La API de Metal 4 sale primero en Objective-C y ARC (conteo automático de referencias) nos libra de retener y liberar a mano, que es la fuente típica de fugas con `metal-cpp`. Los tipos de Metal quedan detrás de *pimpl* (una clase pública que solo guarda un puntero a su implementación privada), como ya hace `MetalBackend` (C++ Core Guidelines I.27, `kb: cpp/core-guidelines#interfaces`). **Desviación a decidir:** [PLAN.md](../PLAN.md) y `AGENTS.md` dicen "Metal vía `metal-cpp`". Recomiendo corregir esa línea para que diga "headers C++ puros; implementación ObjC++/ARC". No la toco en este cambio.
- **Ningún enum de Direct3D en `gpu/`.** Los `D3DBLEND`, `D3DCMPFUNC`, `D3DTADDRESS`, etc. se traducen en `frontends/d3d9/d3d9_to_gpu.cpp`, que es C++ puro y se puede probar sin GPU. La función fija, el alpha test y la niebla tampoco son conceptos de GPU: son **especializaciones de shader** que decide el frontend.
- **Objetos por puntero opaco, sin `unordered_map` por draw.** Hoy `Draw` busca cada handle `uint64_t` en un `unordered_map` (buffers, texturas, targets). `gpu/` entrega punteros estables con los datos calientes en campos públicos (`gpu_address`, `resource_id`, `cpu`). El frontend D3D9 guarda el puntero en su objeto COM: cero búsquedas por draw.
- **Línea de tiempo única:** un `MTLSharedEvent` con un valor de 64 bits que sube en cada `Submit`. Reemplaza al `completed` atómico y a los `addCompletedHandler` (que `MTL4CommandBuffer` no tiene). Todo lo que hoy se libera "cuando termine el command buffer" (bloques del ring, recursos destruidos, allocators) se libera "cuando el evento llegue a N".
- **Liberación diferida:** `Destroy*` encola el objeto con el valor actual de la línea de tiempo y lo suelta cuando la GPU lo pasa. D3D9 libera texturas que todavía están en vuelo.

### 2.2 Archivos

```text
include/macky/gpu/
  gpu_types.hpp        enums neutrales + descriptores POD (sin Metal, sin D3D)
  gpu_device.hpp       GpuDevice, GpuBuffer, GpuTexture, GpuSampler, GpuDepthStencilState
  gpu_pipeline.hpp     GpuShader, GpuPipelineDesc, GpuPipeline, GpuCompiler
  gpu_commands.hpp     GpuCommandList, GpuRenderPassDesc, barreras
  gpu_ring.hpp         GpuRingBuffer
  gpu_presenter.hpp    GpuPresenter
src/render_core/gpu/
  gpu_device.mm  gpu_residency.mm  gpu_commands.mm  gpu_compiler.mm
  gpu_ring.mm    gpu_presenter.mm  gpu_formats.mm (gpu_types → MTL*)
src/render_core/frontends/d3d9/
  d3d9_to_gpu.cpp      D3DBLEND/D3DCMPFUNC/... → gpu_types (puro, con test)
  d3d9_backend.mm      lo que hoy es MetalBackend, ahora sobre gpu/
```

### 2.3 Interfaz propuesta (resumen)

```cpp
namespace macky::gpu {

// ---- gpu_types.hpp: vocabulario neutral -------------------------------------------------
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
                          kStageObject = 16, kStageMesh = 32 };       // para barreras y tablas
using GpuTimeline = uint64_t;                                         // valor del MTLSharedEvent

// ---- gpu_device.hpp ---------------------------------------------------------------------
struct GpuBuffer  { uint64_t gpu_address; void* cpu; size_t size; /* privado: id<MTLBuffer> */ };
struct GpuTexture { uint64_t resource_id; GpuTextureDesc desc;      /* privado: id<MTLTexture>, vista sRGB */ };
struct GpuSampler { uint64_t resource_id; };                          // cacheado por GpuSamplerDesc
struct GpuDepthStencilState;                                          // cacheado por GpuDepthStencilDesc

struct GpuSamplerDesc {           // POD, hash por bytes
    GpuAddress u, v, w; GpuFilter mag, min; GpuMipFilter mip;
    uint8_t max_anisotropy; float lod_min_clamp, lod_bias; uint32_t border_rgba; GpuCompare compare;
};

class GpuDevice {
public:
    static std::unique_ptr<GpuDevice> Create();                       // MTLCreateSystemDefaultDevice + MTL4CommandQueue
    GpuBuffer*  CreateBuffer(size_t bytes, bool cpu_visible);         // Shared o Private; entra al residency set
    GpuTexture* CreateTexture(const GpuTextureDesc&);
    GpuTexture* WrapGuestMemory(void* page_aligned, size_t bytes, const GpuTextureDesc&); // DDraw bytesNoCopy
    GpuSampler* GetSampler(const GpuSamplerDesc&);                    // caché, vive lo que el device
    GpuDepthStencilState* GetDepthStencil(const GpuDepthStencilDesc&);
    void Destroy(GpuBuffer*); void Destroy(GpuTexture*);              // diferido hasta CompletedValue()

    GpuCompiler& Compiler();
    GpuCommandList* BeginCommandList();                               // allocator del frame en vuelo
    GpuTimeline Submit(GpuCommandList*);                              // commit + signal(timeline)
    GpuTimeline CompletedValue() const;                               // MTLSharedEvent.signaledValue
    void Wait(GpuTimeline);                                           // solo readback y tests
    void BeginFrame();                                                // espera el slot (3 en vuelo) y resetea su allocator

    std::string Name() const; uint64_t RecommendedWorkingSet() const; bool SupportsBC() const;
};

// ---- gpu_ring.hpp: igual que hoy, pero se retira por línea de tiempo -----------------------
struct GpuAllocation { void* cpu; uint64_t gpu_address; };
class GpuRingBuffer {
public:
    GpuAllocation Allocate(size_t bytes, size_t align = 256);
    void Retire(GpuTimeline);       // los bloques usados vuelven a la lista libre cuando CompletedValue() >= t
};

// ---- gpu_pipeline.hpp --------------------------------------------------------------------
struct GpuShader;                   // MTLFunction (+ MTLLibrary); hash = HashIrProgram o hash de bytecode
struct GpuVertexLayout { struct Attr { uint8_t location, stream; GpuVertexFormat fmt; uint16_t offset; };
                         Attr attrs[16]; uint8_t attr_count; uint16_t strides[16]; uint16_t stream_mask; };
struct GpuColorAttachment { GpuFormat format; bool blend; GpuBlendFactor src_rgb, dst_rgb, src_a, dst_a;
                            GpuBlendOp op_rgb, op_a; uint8_t write_mask; };
struct GpuPipelineDesc {            // POD sin padding: lo que hoy es PipelineKey, ya sin enums D3D
    uint64_t vertex_shader, fragment_shader;
    uint32_t specialization;        // bits de function constants (función fija, alpha test, fog)
    GpuVertexLayout layout;
    GpuColorAttachment color[4]; uint8_t color_count;
    GpuFormat depth_stencil_format; uint8_t sample_count; GpuPrimitive topology_class;
};
struct GpuPipeline;

class GpuCompiler {                 // envuelve MTL4Compiler
public:
    GpuShader* CompileMsl(const std::string& msl, const char* entry, uint64_t hash);   // MTL4LibraryDescriptor
    GpuShader* LoadMetallib(const void* data, size_t size, const char* entry, uint64_t hash); // DXIL vía MSC
    GpuPipeline* GetPipeline(const GpuPipelineDesc&);           // caché; especializa sobre la base no especializada
    void PrewarmAsync(const GpuPipelineDesc*, size_t n, std::function<void(size_t done)>); // "Preparando shaders"
    bool OpenArchive(const std::string& path);                  // MTL4Archive → lookupArchives
    bool SerializeArchive(const std::string& path);             // MTL4PipelineDataSetSerializer, escritura atómica
};

// ---- gpu_commands.hpp: envuelve MTL4CommandBuffer + encoders + MTL4ArgumentTable ---------
struct GpuRenderPassDesc {
    struct Color { GpuTexture* tex; bool clear; float rgba[4]; bool store = true; } color[4]; uint8_t color_count;
    GpuTexture* depth_stencil; bool clear_depth, clear_stencil; float depth; uint8_t stencil;
};
class GpuCommandList {
public:
    void BeginRenderPass(const GpuRenderPassDesc&);   // fusiona con la anterior si los attachments coinciden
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
enum class GpuScale : uint8_t { Nearest, Integer, Bilinear, MetalFXSpatial /* mod, apagado */ };
class GpuPresenter {
public:
    explicit GpuPresenter(GpuDevice&);
    void Attach(void* ca_metal_layer);                  // nullptr = soltar
    bool Present(GpuCommandList*, const GpuTexture* src, GpuScale, const float* p8_palette = nullptr);
    // waitForDrawable → pasada de escala (o MTL4FXSpatialScaler) → signalDrawable → present
};

} // namespace macky::gpu
```

### 2.4 Cómo se mapea cada pieza a Metal 4

| Pieza | Metal 4 (verificado en el SDK) | Detalle que importa |
|---|---|---|
| Cola y envío | `MTL4CommandQueue`, `commit:count:options:` | `MTL4CommitOptions addFeedbackHandler:` da tiempos de GPU para el arnés de medición contra CrossOver. |
| `GpuCommandList` | `MTL4CommandBuffer` + `MTL4CommandAllocator` | **3 allocators** (uno por frame en vuelo). `BeginFrame` espera a que `timeline >= frame-3` y llama `reset`. Un allocator por hilo permite grabar en paralelo: base para los contextos diferidos de D3D11. |
| Enlaces | `MTL4ArgumentTable` (`setAddress:`, `setAddress:attributeStride:`, `setTexture:`, `setSamplerState:`) | Una tabla por etapa, reutilizada entre draws. Solo se reescriben los slots sucios. |
| Residencia | `MTLResidencySet` + `addResidencySet:` en la cola | Un set de larga vida: todo `CreateBuffer`/`CreateTexture` entra, `Destroy` sale al retirarse. `commit` del set una vez por `Submit`, solo si cambió. Los bloques del ring entran al crearse y no salen mientras estén en la lista libre. |
| Peligros (*hazards*) | `barrierAfterQueueStages:beforeStages:visibilityOptions:` | **Metal 4 no rastrea peligros solo.** Hoy Metal nos protege en dos casos que en Metal 4 hay que cubrir a mano: (1) **render-to-texture** (RT escrito y después muestreado: barrera `Fragment → Fragment\|Vertex` al cerrar la pasada) y (2) **subidas por blit** (`UploadTextureLevel`, `GenerateMipmaps`: barrera `Blit → Vertex\|Fragment`). Al principio, barrera conservadora en cada límite de pasada; se afina con Metal System Trace. |
| Sincronización CPU | `MTLSharedEvent` | `signalEvent:value:` en la cola al final de cada `Submit`. `Wait` = `waitUntilSignaledValue:timeoutMS:`. Reemplaza `waitUntilCompleted`. |
| Compilación | `MTL4Compiler` (`newLibraryWithDescriptor:`, `newRenderPipelineStateWithDescriptor:compilerTaskOptions:`) | `MTL4CompilerTaskOptions.lookupArchives` lee `MTL4Archive`. `MTL4CompilerDescriptor.pipelineDataSetSerializer` recolecta lo compilado para escribir el archivo al instalar. **Reemplaza `MTLBinaryArchive`.** |
| Pipelines no especializadas | `MTL4BlendStateUnspecialized`, `MTLPixelFormatUnspecialized`, `newRenderPipelineStateBySpecializationWithDescriptor:` | **La ganancia más grande para D3D9.** Hoy cada combinación de blend y máscara de escritura compila una pipeline completa. Con Metal 4 se compila una base por shader + layout, y blend/`writeMask`/formato se especializan sin volver a pasar por el compilador. En la práctica, el manifiesto de AOT deja de explotar con los estados de blend. |
| Samplers | `MTLSamplerDescriptor.lodBias` (`API_AVAILABLE(macos(26.0))`) | **Cierra el pendiente de `D3DSAMP_MIPMAPLODBIAS`** documentado en `render_core.hpp`: el bias va en el sampler y no en el shader. |
| Presentación | `waitForDrawable:` / `signalDrawable:` en la cola | El presentador ya no necesita un command buffer aparte por frame. |

### 2.5 Plan de migración de `metal_backend.mm` a `gpu/`

**Contrato que no se rompe:** la API pública de `MetalBackend` en `render_core.hpp`, que usan `x86_d3d9_bridge.cpp`, `d3d9_device.cpp` (demo congelada) y dos tests. `sims2-mac` no incluye nada de `render_core` directamente: todo pasa por el puente.

**Cierre de cada paso (todos obligatorios):**
1. `ctest` 12/12 en Metal real (`win32_vfs`, `x86_recomp`, `shader_translator`, `audio_winmm`, `win32_system`, `x86_hybrid`, `ddraw_blit`, `d3d9_bridge`, `ddraw`, `ddraw_presenter`, `shader_aot`, `softraster`).
2. `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` sin errores en `d3d9_bridge` y `ddraw_presenter`.
3. `sims2-mac` empaquetado: entrar al barrio y a un lote, con captura comparada contra la del paso anterior y el contador `fallbacks=0`.
4. Un commit por paso, con la medición en el mensaje.

| # | Paso | Qué cambia | Riesgo y cómo se contiene |
|---|---|---|---|
| **0** | **Red de seguridad** | `test_d3d9_bridge` guarda imágenes de referencia (BGRA + profundidad) de sus escenas actuales y compara byte a byte, con tolerancia de 1 LSB solo en filtrado. Se agrega `test_d3d9_to_gpu` (test 13, sin GPU). | Ninguno: solo pruebas. Sin este paso no se puede saber si un paso posterior cambió la imagen. |
| **1** | **Vocabulario neutral** | Se crea `gpu_types.hpp`. Se escribe `d3d9_to_gpu.cpp` con las funciones que hoy están en `metal_backend.mm:847-971` (`ToMtlBlend`, `ToMtlCompare`, `ToMtlStencilOp`…) partidas en dos: D3D→gpu (frontend) y gpu→MTL (`gpu_formats.mm`). `MetalBackend::Draw` llama ambas. | Bajo. `test_d3d9_to_gpu` cubre cada valor D3D, incluidos `D3DBLEND_BOTHSRCALPHA` y `BOTHINVSRCALPHA` (`ResolveBothBlend`). |
| **2** | **Extraer sin cambiar Metal** | `GpuRingBuffer`, `PipelineKey`→`GpuPipelineDesc`, `shader_cache` y las cachés de sampler/depth-stencil pasan a `src/render_core/gpu/` **todavía sobre Metal 3** (`MTLCommandQueue`). `MetalBackend::Impl` las usa. | Bajo: es mover código. `metal_backend.mm` debería bajar de ~2 400 a ~1 400 líneas. |
| **3** | **Handles → punteros** | `Impl` guarda `GpuBuffer*`/`GpuTexture*` en vez de `id<MTL…>` en sus `unordered_map`. El puente sigue viendo `uint64_t`: el mapa queda solo en la frontera de `MetalBackend` y `Draw` resuelve una vez por recurso. **Recomendado** (no imprescindible): el puente guarda el puntero en su objeto COM y se elimina la búsqueda. | Medio: aquí aparece el renombrado (`Busy`/`last_use`). Se conserva tal cual, ahora sobre `GpuTimeline`. |
| **4** | **Línea de tiempo** | `MTLSharedEvent` reemplaza `completed` + `addCompletedHandler` (líneas 268 y 560). `Destroy*` diferido. `ring.Retire(t)`. | Medio. Validar con ASan que no hay *use-after-free* de texturas en vuelo (D3D9 libera texturas que la GPU todavía lee). |
| **5** | **Todo por el ring** | Desaparecen `setVertexBytes`/`setFragmentBytes` (líneas 1667, 2107, 2116, 2131, 2159): los uniforms de función fija y `MslShaderMisc` van al ring y se enlazan por dirección. | Bajo. Se puede hacer todavía en Metal 3 y comparar imágenes. |
| **6** | **Envío Metal 4** | `GpuDevice`/`GpuCommandList` reales: `MTL4CommandQueue`, 3 allocators, `MTL4ArgumentTable`, `MTLResidencySet` y barreras conservadoras en cada límite de pasada y después de cada blit. `MetalBackend` pasa a ser una fachada sobre `GpuDevice`. Durante este paso se mantiene `MACKY_GPU_LEGACY=1` para volver al camino Metal 3 y comparar en la `.app`. | **Alto.** Errores típicos: recurso fuera del residency set (textura negra o *GPU fault*) y barreras faltantes (parpadeos en render-to-texture). Se contiene con el debug layer, las imágenes del paso 0 y el interruptor legacy. |
| **7** | **Compilador Metal 4** | `GpuCompiler` sobre `MTL4Compiler`: pipelines base **no especializadas** + especialización de blend/`writeMask`. `MTL4Archive` + `MTL4PipelineDataSetSerializer` reemplazan a `metal_pipelines_v<N>.binarchive` (se sube `N` para invalidar los archivos viejos). `ShaderAotPreparer` y el manifiesto pasan a la nueva clave. `lodBias` al sampler. Se compila con `MTLMathModeSafe` (acción A3). | Medio. La primera ejecución recompila todo: avisar en "Preparando shaders". Medir el tiempo de AOT antes y después en el mismo Mac. |
| **8** | **Presentación** | `GpuPresenter` con `waitForDrawable`/`signalDrawable`. `PresentRenderTargetToLayer` y `ddraw_presenter.mm` se apoyan en él (la paleta P8 y el color key no cambian). | Medio: `test_ddraw_presenter` y la ruta `bytesNoCopy` (`WrapGuestMemory`) tienen que seguir sin copias. |
| **9** | **Limpieza y medición** | Se borra el camino Metal 3 y `MACKY_GPU_LEGACY` (confirmar con Esteban antes de borrar). Medición completa contra CrossOver/Sikarugir con `sims2-mac` (FPS promedio y 1 % bajo, ms de CPU en `Draw`, memoria y energía). | Sin medición no se da por terminado (regla de rendimiento). |

**Orden y paralelismo:** 0 → 1 → 2 son la base. 3, 4 y 5 son independientes entre sí y se pueden hacer en cualquier orden. 6 necesita 3-5. 7 y 8 necesitan 6 y son independientes entre sí. El ítem del Kanban *"Desacoplar `gpu/` de enums D3D9"* corresponde a los pasos 1-2.

**Cruce con trabajo abierto:** el ítem en curso *"D3D9 P1 (8 luces FFP + point sprites)"* toca `Draw` y los uniforms de función fija. Conviene cerrarlo **antes** del paso 5, o hacerlo directamente sobre el ring, para no migrar dos veces el mismo bloque.

---

## 3. Qué NO aplica y qué sí adoptar

### 3.1 No aplica a `macky-core`

| Patrón de DXMT | Por qué no |
|---|---|
| `winemetal` (PE ↔ *unix call* ↔ `.so`), compilar con mingw, `WINEDLLOVERRIDES`, parchear la visibilidad de `winemac` | No hay Wine. Nuestros shims corren nativos en el mismo proceso ARM64. |
| Binario x86_64 bajo Rosetta 2 | Prohibido por la regla de rendimiento. |
| Manejo de WoW64 y punteros de 32 bits en el lado Unix | El guest de 32 bits ya vive en las arenas de `x86_recomp`. Metal nunca ve punteros del guest, salvo `bytesNoCopy`, que ya resolvimos con páginas alineadas. |
| Ventanas de `winemac`/`macdrv` para obtener la `CAMetalLayer` | La capa sale de SDL/Cocoa directamente (`SetPresentLayer`). |
| Compilar en partida con caché en disco como camino principal | Nosotros compilamos todo al instalar. La caché en partida solo cubre lo que se le escapó al manifiesto, y eso cuenta como bug del manifiesto. |
| `dxgi.customVendorId`/`DeviceId` configurables por el usuario | Si un juego necesita un vendor ID concreto, se documenta en su `AGENTS.md` con evidencia del ejecutable (regla de fidelidad). No es una perilla. |
| Soporte Intel/AMD y Metal 3.1/3.2 (`shaderMetalVersion`) | Solo Apple Silicon y macOS 26 (decisión cerrada). |
| airconv / LLVM embebido | Ver [§1.4](#14-dxbc--air-airconv-vs-dxbc--mackyir--msl). |
| Copiar código fuente | LGPL-2.1: enlazar o copiar trae obligaciones de licencia para el `.app`. Estudiamos el diseño y escribimos el nuestro. |

### 3.2 Sí adoptar (acciones concretas)

| # | Acción | Dónde | Cuándo |
|---|---|---|---|
| **A1** | Clear al inicio de la pasada → `loadAction = Clear` en vez de dibujar un cuadrado. Fusionar pasadas consecutivas con los mismos attachments. | `ClearRenderTarget` → `GpuCommandList::BeginRenderPass` | Paso 6 (o antes, en Metal 3: el beneficio es el mismo) |
| **A2** | `MTL4ArgumentTable` + `MTLResidencySet` | `gpu/` | Paso 6 |
| **A3** | **Fidelidad numérica:** compilar MSL con `MTLMathModeSafe`, marcar la posición de salida del VS con `[[invariant]]` y emitir `precise::` donde el IR lo pida. Equivale a `defuseFma` de DXMT y evita *z-fighting* cuando un juego dibuja la misma malla en varias pasadas con `D3DCMP_EQUAL` o `LESSEQUAL`. | Emisor MSL, `metal_backend.mm:673`, `shader_aot.mm:428` | Paso 7. Antes, verificar con una captura si ya hay *z-fighting* en `sims2-mac` |
| **A4** | Muestrear NaN como 0 (`sampleNaNToZero`) **solo si** un juego lo necesita y con evidencia de que el hardware D3D original lo hacía. | Emisor MSL, opción por juego | Cuando aparezca el síntoma; registrarlo en [sintomas.md](sintomas.md) |
| **A5** | Hilo de encoding aparte del hilo del juego, alimentado por `cmd_stream` | `gpu/cmd_stream` | Antes de D3D11. Para D3D9 primero se mide si `Draw` pesa en el hilo del juego |
| **A6** | GS y teselación por mesh shaders, con teselación nativa cuando alcance | `shader/msl` + `gpu/` | Cuando un juego DX10/11 lo pida en su Fase 0 |
| **A7** | Variables de depuración equivalentes a las de DXMT: `MACKY_CAPTURE_FRAME=<n>` (captura GPU de Xcode en el frame n) y `MACKY_LOG_LEVEL` | `gpu_device.mm` | Paso 6: ayuda a depurar las barreras |
| **A8** | `lodBias` en el sampler (macOS 26) | `GetSampler` | Paso 7 |

### 3.3 MetalFX Spatial Upscaling: mod, no adaptación

DXMT lo ofrece en el *swapchain* (`DXMT_METALFX_SPATIAL_SWAPCHAIN=1` + `d3d11.metalSpatialUpscaleFactor`). El SDK de macOS 26 trae `MTL4FXSpatialScaler`, que se crea con nuestro mismo `MTL4Compiler`, así que técnicamente cabe en `GpuPresenter` como un modo más de escalado.

**Mi recomendación: no usarlo como adaptación de Retina. Clasificarlo como mod.**

- **Fidelidad:** el escalador espacial *reconstruye* bordes y agrega nitidez. El resultado tiene detalle que el original nunca dibujó. Según la regla principal, eso es un cambio de diseño. La única adaptación permitida es la que exige el Mac: mostrar el frame original en una pantalla Retina, y para eso ya están Nearest, Integer y Bilinear (`ddraw_presenter`).
- **Calidad en juegos clásicos:** MetalFX está entrenado para escenas 3D modernas con antialiasing. En la interfaz y el texto de *Los Sims 2*, y sobre todo en pixel art y DirectDraw de 8 bits (*Los Sims 1*, *Tarzán*), deja halos y bordes con *ringing* (ondas claras y oscuras junto a los bordes). Ahí el escalado entero es más fiel y más nítido.
- **Rendimiento:** estos juegos renderizan a 640×480-1280×1024. La GPU sobra para pedir al juego su resolución nativa más alta (la elección de resolución ya la maneja `macky-store`). Eso es fiel y no necesita un escalador.
- **Cuándo sí:** como mod apagado por defecto (`GpuScale::MetalFXSpatial`), solo para juegos 3D, solo cuando el port fiel esté terminado y solo si Esteban lo pide. Se aplica a la escena 3D antes de componer la interfaz si el juego permite separarlas; si no, a todo el frame, avisando que el texto pierde nitidez. Se descarta para DirectDraw.

---

## 4. Decisiones que necesitan a Esteban

1. **`metal-cpp` vs ObjC++/ARC** ([§2.1](#21-decisiones-de-base)): recomiendo ObjC++ detrás de headers C++ puros y corregir `PLAN.md`/`AGENTS.md`.
2. **Interruptor `MACKY_GPU_LEGACY` durante el paso 6:** recomiendo mantenerlo hasta medir el paso 9 y después borrarlo (es un borrado de código: se confirma antes).
3. **Clasificar MetalFX como mod** ([§3.3](#33-metalfx-spatial-upscaling-mod-no-adaptación)) y anotarlo en el Kanban como idea para después del port fiel.
4. **Paso 3 opcional** (el puente guarda punteros `GpuBuffer*`): recomiendo hacerlo porque elimina las búsquedas en `unordered_map` de `Draw`. Cambia `x86_d3d9_bridge.cpp`, no solo el backend.
