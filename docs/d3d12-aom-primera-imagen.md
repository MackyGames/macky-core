# D3D12 + DXGI: qué falta para el primer cuadro de Age of Mythology Retold

Análisis sin ejecutar el juego (2026-12-06, base `6b05876`). La CPU invitada aún no llega a `D3D12CreateDevice` (para en `0x143778d44`, función cifrada), así que **no hay logs del puente D3D12 de corridas reales** ni proyecto Ghidra de AoM. Fuentes:

- **[V] visto:** imports y cadenas de `AoMRT_s.exe` (`../aomretold-mac/docs/analisis.md`, `strings` de la sesión de aomretold-mac), el único sitio de llamada en claro (`0x14176e594..0x14176e633`, citado en la cabecera de `x64_d3d12_bridge.cpp`), `shaders/manifest.tsv`.
- **[H] hipótesis:** lo que hace un motor D3D12 típico (y BANG por sus cadenas), más lo aprendido de MetalHorizon (`docs/metalhorizon-estudio.md`).

"Primer cuadro" significa: `createDevice` y `start` del motor no abortan, se dibuja algo (aunque falten draws "descartados y contados") y `Present` llega a la `CAMetalLayer`.

## Lo que AoM hace hasta el primer Present

Orden de `createDevice` según sus mensajes de error [V]:

1. `CreateDXGIFactory1`, enumera adapters, `checkMinimumSpec` ("AdapterInfo not found"). [H] Lee `DXGI_ADAPTER_DESC1` (VendorId, memoria); puede ramificar por vendor.
2. QI a `IDXGIFactory5`, y aborta si falla. [H] Lo pide para `CheckFeatureSupport(PRESENT_ALLOW_TEARING)`.
3. `D3D12CreateDevice` por `Ordinal_101` [V; que 101 sea CreateDevice y 102 GetDebugInterface es [H], está pendiente en aomretold-mac]. Imprime "Feature level supported".
4. `CheckFeatureSupport`: `SHADER_MODEL` (aborta, o "Shader model too low"; los shaders son SM 6.2 y 6.5), `OPTIONS` y `OPTIONS5` (abortan si fallan), `OPTIONS1` con `WaveOps` e `Int64ShaderOps` obligatorios ("not supported!") [V]. [H] Además `ARCHITECTURE1`, `FEATURE_LEVELS`, `ROOT_SIGNATURE`, `FORMAT_SUPPORT`, `GPU_VIRTUAL_ADDRESS_SUPPORT` y `OPTIONS3`/`OPTIONS7`.
5. Colas DIRECT, COMPUTE y COPY. Fences "Main Direct", "Main Compute", "Force Sync" y "Wait On Queue" [V]. Hay `ID3D12CommandQueue::Wait` entre colas.
6. **Una** root signature global con `D3D12SerializeRootSignature` (versión 1.0) [V]. Es bindless: tablas sin límite (cuadra con los 2 542 shaders sin `RTS0`).
7. Dos `CreateCommandSignature`: DispatchIndirect y DrawIndexedInstancedIndirect [V]. Eso implica `ExecuteIndirect`.
8. Bloque de VRAM: "Dedicated VRAM", "AvailableVRAM", "DeviceVRAM" [V]. [H] "AvailableVRAM" viene de `IDXGIAdapter3::QueryVideoMemoryInfo`.
9. `VirtualAddressTracking` [V]: usa `GetGPUVirtualAddress` y vistas de buffer por dirección.
10. `start`: `CreateSwapChain` (`CreateSwapChainForHwnd` con 6 argumentos [V]), QI a `IDXGISwapChain3` [V] (¿4? [H]), `GetBuffer`, heap de RTV y `GetDescriptorHandleIncrementSize(RTV)` [V].
11. Otros imports: `DXGIGetDebugInterface` [V] (**no registrado**: si se llama, el ejecutor para con `UnsupportedImport`), `D3D11CreateDevice` y `D3DCompile` (uso marginal), `Plugins/CBGPU_D3D12_Win32.dll` (sin estudiar), `d3d12_agility/D3D12Core.dll` 1.602 (no exporta `D3D12SDKVersion`, así que [H] corre sobre el runtime del sistema).
12. Primer cuadro típico de BANG [H]: subir texturas (UPLOAD → `CopyTextureRegion` con `GetCopyableFootprints`), texturas de profundidad TYPELESS, SRV/UAV/CBV/samplers en heaps visibles, compute (334 CS: culling, FSR 2, partículas) y draws indexados e indirectos.

Ray tracing es opcional (`EnableRayTracingForModel`): basta con `OPTIONS5.RaytracingTier = 0`.

## Estado en nuestro código

`B` = `src/x64_recomp/x64_d3d12_bridge.cpp` · `F` = `src/render_core/frontends/d3d12/d3d12_device.cpp` · `X` = `src/render_core/frontends/dxgi/dxgi_device.cpp` · `T` = `tests/test_x64_d3d12_bridge.cpp`.

Un método sin implementación en la vtable devuelve `E_NOTIMPL` y registra `[x64 d3d12] pendiente: <Interfaz>::<Método>` (`B:248`). Un import sin registrar detiene la corrida.

| Área | Método | Estado | Dónde |
|---|---|---|---|
| Exports | `D3D12CreateDevice` / `#101`, `#102`, `D3D12SerializeRootSignature` (1.0) y versionada, `CreateDXGIFactory`/`1`/`2` | hecho | `B:2200-2236`; T `TestBridge`, `TestRootSignatureFormat` |
| Exports | `DXGIGetDebugInterface` | **falta** (detiene la corrida) | — |
| Factory | `EnumAdapters(1)`, `ByLuid`, `ByGpuPreference`, `CreateSwapChain(ForHwnd)`, QI a Factory5/6 | hecho | `B:790-908` |
| Factory | `CheckFeatureSupport(ALLOW_TEARING)` | hecho (responde 0) | `B:843` |
| Factory | `MakeWindowAssociation` | stub S_OK | `B:849` |
| Adapter | `GetDesc` / `GetDesc1` | hecho; VendorId Apple `0x106B`, VRAM = `recommendedMaxWorkingSetSize` (la cambia otro agente) | `B:910`, `X:54-60` |
| Adapter | QI a `IDXGIAdapter2/3/4`, `QueryVideoMemoryInfo`, `SetVideoMemoryReservation` | **falta** (solo Adapter y Adapter1, `B:145`) | — |
| Adapter | `EnumOutputs` / `IDXGIOutput*` (modos, `GetDesc1`, `FindClosestMatchingMode`) | **falta** (`DXGI_ERROR_NOT_FOUND`) | `B:932` |
| SwapChain | `Present`/`Present1`, `GetBuffer`, `GetCurrentBackBufferIndex`, `GetDesc(1)`, `ColorSpace` | hecho (presentación bloqueante: la cambia otro agente) | `B:943-1040`, `X:113` |
| SwapChain | `ResizeBuffers` | parcial: no suelta los `buffers[]` que guarda el puente, y `X:139` devuelve `INVALID_CALL` mientras haya referencias | `B:982` |
| SwapChain | `SetMaximumFrameLatency`, `GetFrameLatencyWaitableObject`, `SetFullscreenState`, QI a SwapChain4 / `SetHDRMetaData` | **falta** | — |
| Device | `CreateCommandQueue`/`Allocator`/`List`, `CreateFence`, `CreateDescriptorHeap`, `GetDescriptorHandleIncrementSize`, `CreateRootSignature`, `CreateRTV`/`DSV`, `CopyDescriptorsSimple` | hecho | `B:1061-1265` |
| Device | `CheckFeatureSupport` `ARCHITECTURE`, `FEATURE_LEVELS`, `SHADER_MODEL` (baja al máximo y da S_OK, como pide MetalHorizon), `ROOT_SIGNATURE` | hecho | `B:1267-1310` |
| Device | `CheckFeatureSupport` `OPTIONS`(0), `OPTIONS1`(8), `OPTIONS5`(27), `ARCHITECTURE1`(16), `FORMAT_SUPPORT`(2), `GPU_VA_SUPPORT`(10), `OPTIONS2..4/7`, `FORMAT_INFO` | **falta**: E_NOTIMPL, y AoM aborta | `B:1306`; T:333 afirma E_NOTIMPL |
| Device | `SHADER_MODEL` con el traductor nulo | **riesgo**: devuelve 6.1 (`dxil_translator.cpp:39`); sin MSC, "Shader model too low". Con MSC devuelve 6.6 (`dxil_translator_msc.cpp:236`) | — |
| Device | `CreateCommittedResource` | parcial: buffers y Tex2D/3D DEFAULT; sin 1D, MSAA, TYPELESS (`ToGpuFormat`) ni texturas UPLOAD; ignora el ClearValue | `B:1157`, `F:887` |
| Device | `CreateCBV`/`SRV`/`UAV`/`Sampler`, `CopyDescriptors` | stub (no escriben nada) | `B:1261` |
| Device | `GetResourceAllocationInfo` / `GetCopyableFootprints` | parcial: solo buffers; con texturas devuelve `UINT64_MAX` | `B:1339`, `B:1362` |
| Device | `CreateHeap`, `CreatePlacedResource`, `CreateReservedResource`, `CreateQueryHeap`, `CreateCommandSignature`, `SetStablePowerState`, `CreateCommandList1`, `CreateCommittedResource1`, `CreateHeap1` | **falta** (anunciamos Device4/5 por QI, así que E_NOTIMPL ahí es fatal) | — |
| Device | `MakeResident`/`Evict`, `GetNodeCount`, `GetAdapterLuid`, `GetCustomHeapProperties` | hecho | `B:1066-1335` |
| PSO | Graphics: MSC + metallib, inválido = "sin uso", `APPEND_ALIGNED` → offsets | hecho | `B:1494`; `test_d3d12_msc.cpp` |
| PSO | Compute | **falta**: siempre "sin uso" (`kDropComputeNotImplemented`, `B:1535`); `GpuCommandList` no tiene encoder de compute | `F:790` |
| PSO | `CreatePipelineState` (streams, Device2), `CreatePipelineLibrary` | **falta** [H: BANG usa los descriptores clásicos] | — |
| Queue | `ExecuteCommandLists`, `Signal`, `GetDesc`, marcadores | hecho (una sola `MTL4CommandQueue`) | `B:1620` |
| Queue | `Wait` | parcial: falla si la señal todavía no está encolada ("Wait On Queue") | `B:1650` |
| Queue | `GetTimestampFrequency`, `GetClockCalibration` | **falta** | — |
| Fence | `GetCompletedValue`, `Signal`, `SetEventOnCompletion` | hecho | `B:1679` |
| List | `Reset`/`Close`, `Draw(Indexed)Instanced`, `RSSet*`, `IASet*`, `OMSetRenderTargets`/`BlendFactor`/`StencilRef`, `ClearRTV`/`DSV`, `ResourceBarrier`, `CopyBufferRegion`, `SetGraphicsRoot32BitConstant(s)`/`CBV` | hecho | `B:1841-2043`, `F:395-815`; `test_d3d12_metal4.cpp` |
| List | Draw con `StartInstanceLocation != 0` | parcial: se descarta (`F:738`) | — |
| List | `SetDescriptorHeaps`, `SetGraphicsRootDescriptorTable`, `SetCompute*`, `SetGraphicsRootSRV`/`UAV` | **lo hace otro agente** (argument buffers) | `B:1958` |
| List | `Dispatch` | stub (se descarta y se cuenta) | `B:1878`, `F:790` |
| List | `CopyTextureRegion`, `CopyResource`, `ResolveSubresource`, `ClearUnorderedAccessView*`, `ExecuteIndirect`, `Begin`/`EndQuery`, `ResolveQueryData`, `SetPredication`, `BeginRenderPass`/`EndRenderPass` (List4), `WriteBufferImmediate` | **falta** | — |
| Resource | `Map`/`Unmap` sin copias, `GetDesc`, `GetGPUVirtualAddress`, `GetHeapProperties` | hecho | `B:1747` |
| Resource | `WriteToSubresource`, `ReadFromSubresource` | **falta** [H: poco usados] | — |

### Shaders (Metal Shader Converter)

- SM 6.5 y 6.2: MSC anuncia hasta 6.6, así que basta. Wave ops: MSC las baja a simdgroup (32 carriles); se pueden anunciar con `WaveLaneCountMin = WaveLaneCountMax = 32`. Int64: soportado. 16 bits nativo (36 shaders): `OPTIONS4.Native16BitShaderOpsSupported = 1`.
- **Bindless:** con SM ≤ 6.5 no hay `ResourceDescriptorHeap` de SM 6.6; AoM usa arreglos sin límite en tablas de la root signature global. Hay que anunciar `ResourceBindingTier = 3` en `OPTIONS` [H: con un tier menor el motor puede negarse o cambiar de camino]. Convertirlos depende de la root signature global (otro agente).
- Los 17 shaders de ray query quedan fuera mientras `RaytracingTier = 0`.

## Qué depende del trabajo en curso

- **Agente de argument buffers** (`SetGraphicsRoot*`/`SetComputeRoot*`, `SetDescriptorHeaps`, tablas en formato MSC, residencia, PSO "sin uso" → usado). De él dependen: escribir descriptores (`CreateSRV`/`UAV`/`CBV`/`Sampler`, `CopyDescriptors`) en el formato `IRDescriptorTableEntry`, lo que el Lote 3 deja para ese agente salvo que diga lo contrario; las ligaduras de compute del Lote 4; y que los draws pasen de "descartado" a dibujado.
- **Agente de presentación y VRAM** (`X`). De él dependen: el valor de VRAM que devuelve `QueryVideoMemoryInfo` (Lote 2 solo agrega la interfaz y lee `DxgiAdapter`); MetalHorizon usa `phys_footprint` para la carga y unos 38 GB; `GetFrameLatencyWaitableObject`, que debe colgarse de la presentación no bloqueante.

## Lotes

Casi todo vive en `B`. **Región compartida:** `enum class Kind`, `KindInterface`, `KindIids`, `namespace names`, `EnsureVtables`, `vtbl_` (`std::array<…,13>`, `B:442`) y `struct Obj`. Para no chocar, el **Lote 1 abre primero un commit pequeño** que agrega todos los `Kind` nuevos (`Output`, `Heap`, `QueryHeap`, `CommandSignature`), sus IIDs (Adapter2/3/4, SwapChain4, Output/1/6, Heap, QueryHeap, CommandSignature) y vtables con nombres, sin cuerpos. Los demás lotes parten de ese commit y solo tocan sus `XxxImpl()`.

### Lote 1: `createDevice` no aborta (va primero)

- **Funciones:** en `DeviceImpl`, la lambda `CheckFeatureSupport` (`B:1267`): `OPTIONS`, `OPTIONS1` (WaveOps=1, lanes 32/32, Int64=1), `OPTIONS2`, `OPTIONS3`, `OPTIONS4`, `OPTIONS5` (RaytracingTier=0, RenderPassesTier=0), `OPTIONS7`, `ARCHITECTURE1`, `GPU_VIRTUAL_ADDRESS_SUPPORT`, `FORMAT_SUPPORT`/`FORMAT_INFO` según `ToGpuFormat`; un feature desconocido devuelve `E_INVALIDARG`, no `E_NOTIMPL`. `RegisterExports` agrega `DXGIGetDebugInterface` (`DXGI_ERROR_SDK_COMPONENT_MISSING`). `CreateCommandSignature` y `CreateQueryHeap` solo crean el objeto (parsean y guardan los argumentos).
- **Pruebas:** en `T`, cambiar la aserción de `:333` y agregar una secuencia sintética "createDevice de AoM": Factory1 → QI Factory5 → device → las 7 consultas → 3 colas → 4 fences → root signature 1.0 con tabla sin límite → 2 command signatures. Todo `S_OK`, sin entradas `pendiente`.
- **Log de éxito:** dejan de salir `pendiente: ID3D12Device::CheckFeatureSupport feature 0/8/27` y `ID3D12Device5::CreateCommandSignature`; el juego imprime "Feature level supported" y el bloque de VRAM.

### Lote 2: superficie DXGI (en paralelo con 3 y 4)

- **Funciones:** `AdapterImpl` (QI Adapter2/3/4, `GetDesc2`/`GetDesc3`, `QueryVideoMemoryInfo`, `SetVideoMemoryReservation`, `RegisterVideoMemoryBudgetChangeNotificationEvent`), `EnumOutputs` y un nuevo `OutputImpl` (`GetDesc`, `GetDesc1`, `GetDisplayModeList(1)` desde `NSScreen`, `FindClosestMatchingMode`, `WaitForVBlank`), y en `SwapChainImpl`: QI SwapChain4, `SetHDRMetaData` (S_OK sin HDR), `SetMaximumFrameLatency`/`GetFrameLatencyWaitableObject` y `ResizeBuffers` que suelte los `buffers[]` del puente.
- **Revisar:** si `checkMinimumSpec` ramifica por VendorId (hoy `0x106B`; MetalHorizon finge NVIDIA para Forza). Sin el exe corriendo queda [H]; agregar una variable de entorno de prueba, no cambiar el valor por defecto.
- **Pruebas:** EnumOutputs(0) da salida y EnumOutputs(1) da NOT_FOUND; `QueryVideoMemoryInfo` LOCAL/NON_LOCAL; `ResizeBuffers` después de `GetBuffer`+`Release` da S_OK.
- **Log de éxito:** desaparece `pendiente: IDXGIAdapter::EnumOutputs` y `QueryInterface {...}` de Adapter3 o SwapChain4.

### Lote 3: recursos y subida de texturas (en paralelo)

- **Funciones `B`:** en `DeviceImpl`: `CreateHeap`(1), `CreatePlacedResource`, `CreateCommittedResource1`, `GetResourceAllocationInfo`(1) y `GetCopyableFootprints` con texturas (tabla de formatos: bloques BC de 4×4, alineación de 512 por subrecurso y 256 por fila). En `ListImpl`: `CopyTextureRegion` (buffer ↔ textura por footprint, textura → textura) y `CopyResource`. En `ResourceImpl`: `WriteToSubresource`.
- **Funciones `F` y gpu:** `D3D12Device::CreateCommittedResource` (TYPELESS, 1D, ClearValue), uno nuevo `CreatePlacedResource` sobre `MTLHeap`, `D3D12GraphicsCommandList::CopyTextureRegion`/`CopyResource`, y `GpuCommandList::CopyBufferToTexture`/`CopyTextureToTexture` en `gpu_device.hpp` + `gpu_metal4.mm`. TYPELESS en `ToGpuFormat` (`include/macky/dxgi/dxgi_types.hpp:75`): R24G8, R32, R16, R8G8B8A8 y B8G8R8A8.
- **Pruebas:** en `test_d3d12_metal4.cpp`, subir una textura BC1 y una RGBA8 por UPLOAD + footprint y leerla con `ReadbackTextureForTest`; placed sobre un heap con alias y barrier ALIASING; depth R24G8_TYPELESS con DSV D24S8.
- **Log de éxito:** no queda `pendiente: …GetCopyableFootprints texture`, `CreateHeap`, `CreatePlacedResource` ni `CopyTextureRegion`.
- **Vistas** (`CreateSRV`/`UAV`/`CBV`/`Sampler`): confirmarlo con el agente de argument buffers. Si él no las cubre, entran aquí, en el formato MSC de su tabla.

### Lote 4: compute, indirectos y base instance (en paralelo; con el Lote 1 para command signatures)

- **Gpu:** encoder de compute en `GpuCommandList` (`SetComputePipeline`, `Dispatch`, `DispatchIndirect`, `DrawIndexedIndirect`, `base_instance` en `Draw`/`DrawIndexed`) y pipeline de compute desde metallib en `GpuCompiler`.
- **`F`:** `D3D12Device::CreateComputePipelineStateFromMetallib`, `D3D12GraphicsCommandList::Dispatch`, `ExecuteIndirect` (con count buffer) y `ClearUnorderedAccessView*`; quitar el descarte de `PrepareDraw` (`F:738`).
- **`B`:** la rama de compute de `CreatePipelineState` (`B:1529-1536`), y en `ListImpl`: `Dispatch`, `ExecuteIndirect` y `ClearUAV*`. Las ligaduras `SetComputeRoot*` son del agente de argument buffers.
- **Pruebas:** un CS de la carpeta de prueba de MSC que escribe un UAV, leído de vuelta; ExecuteIndirect DrawIndexed con argumentos en un buffer; draw con StartInstance=1.
- **Log de éxito:** baja a 0 el contador de descartes `compute pipelines not implemented` en el resumen `[d3d12]` (`D3D12DropCounter::Summary`).

### Lote 5: consultas y sincronización entre colas (después del Lote 1)

- **`B`:** en `QueueImpl`: `GetTimestampFrequency` y `GetClockCalibration` (reloj de la CPU, como MetalHorizon), y un `Wait` que acepte valores que señalará otra cola más adelante (encola la espera en la línea de tiempo de Metal, sin `E_NOTIMPL`). En `ListImpl`: `BeginQuery`/`EndQuery`/`ResolveQueryData` (TIMESTAMP con el reloj, OCCLUSION con `BeginOcclusionQuery` del core) y `SetPredication` en no-op.
- **Pruebas:** Wait(copia → directa) antes de la Signal y orden correcto; ResolveQueryData escribe dos timestamps crecientes.
- **Log de éxito:** desaparece `pendiente: ID3D12CommandQueue::Wait por un valor que aún no tiene señal encolada`.

**Orden:** primero el commit de esqueleto (Kinds), luego el Lote 1, luego 2, 3 y 4 en paralelo, y el Lote 5 con el 1 o después. **Primer cuadro** = Lotes 1, 2 y 3, más el trabajo de argument buffers (un menú hecho de draws). El Lote 4 hace falta si el menú depende de compute (FSR 2 o partículas) [H]. En la corrida real, la prueba es que `Present` avance `present_count_` sin `pendiente:` nuevos y que el resumen `[d3d12]` muestre draws emitidos > 0.
