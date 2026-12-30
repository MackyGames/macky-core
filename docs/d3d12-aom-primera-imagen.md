# D3D12 + DXGI: what is missing for Age of Mythology Retold's first frame

Analysis without running the game (2026-12-06, base `6b05876`). The guest CPU does not yet reach `D3D12CreateDevice` (it stops at `0x143778d44`, an encrypted function), so **there are no D3D12 bridge logs from real runs** and no Ghidra project for AoM. Sources:

- **[V] seen:** imports and strings of `AoMRT_s.exe` (`../aomretold-mac/docs/analisis.md`, `strings` from the aomretold-mac session), the only call site in the clear (`0x14176e594..0x14176e633`, cited in the header of `x64_d3d12_bridge.cpp`), `shaders/manifest.tsv`.
- **[H] hypothesis:** what a typical D3D12 engine does (and BANG, judging by its strings), plus what was learned from MetalHorizon (`docs/metalhorizon-estudio.md`).

"First frame" means: the engine's `createDevice` and `start` do not abort, something is drawn (even if some draws are "dropped and counted") and `Present` reaches the `CAMetalLayer`.

## What AoM does up to the first Present

Order of `createDevice` according to its error messages [V]:

1. `CreateDXGIFactory1`, enumerates adapters, `checkMinimumSpec` ("AdapterInfo not found"). [H] Reads `DXGI_ADAPTER_DESC1` (VendorId, memory); it may branch by vendor.
2. QI to `IDXGIFactory5`, and aborts if it fails. [H] It asks for it for `CheckFeatureSupport(PRESENT_ALLOW_TEARING)`.
3. `D3D12CreateDevice` via `Ordinal_101` [V; that 101 is CreateDevice and 102 GetDebugInterface is [H], pending in aomretold-mac]. Prints "Feature level supported".
4. `CheckFeatureSupport`: `SHADER_MODEL` (aborts, or "Shader model too low"; the shaders are SM 6.2 and 6.5), `OPTIONS` and `OPTIONS5` (abort if they fail), `OPTIONS1` with `WaveOps` and `Int64ShaderOps` mandatory ("not supported!") [V]. [H] Also `ARCHITECTURE1`, `FEATURE_LEVELS`, `ROOT_SIGNATURE`, `FORMAT_SUPPORT`, `GPU_VIRTUAL_ADDRESS_SUPPORT` and `OPTIONS3`/`OPTIONS7`.
5. DIRECT, COMPUTE and COPY queues. Fences "Main Direct", "Main Compute", "Force Sync" and "Wait On Queue" [V]. There is `ID3D12CommandQueue::Wait` between queues.
6. **One** global root signature with `D3D12SerializeRootSignature` (version 1.0) [V]. It is bindless: unbounded tables (consistent with the 2,542 shaders without `RTS0`).
7. Two `CreateCommandSignature`: DispatchIndirect and DrawIndexedInstancedIndirect [V]. That implies `ExecuteIndirect`.
8. VRAM block: "Dedicated VRAM", "AvailableVRAM", "DeviceVRAM" [V]. [H] "AvailableVRAM" comes from `IDXGIAdapter3::QueryVideoMemoryInfo`.
9. `VirtualAddressTracking` [V]: uses `GetGPUVirtualAddress` and buffer views by address.
10. `start`: `CreateSwapChain` (`CreateSwapChainForHwnd` with 6 arguments [V]), QI to `IDXGISwapChain3` [V] (4? [H]), `GetBuffer`, RTV heap and `GetDescriptorHandleIncrementSize(RTV)` [V].
11. Other imports: `DXGIGetDebugInterface` [V] (**not registered**: if it is called, the executor stops with `UnsupportedImport`), `D3D11CreateDevice` and `D3DCompile` (marginal use), `Plugins/CBGPU_D3D12_Win32.dll` (not studied), `d3d12_agility/D3D12Core.dll` 1.602 (does not export `D3D12SDKVersion`, so [H] it runs on the system runtime).
12. Typical BANG first frame [H]: upload textures (UPLOAD → `CopyTextureRegion` with `GetCopyableFootprints`), TYPELESS depth textures, SRV/UAV/CBV/samplers in visible heaps, compute (334 CS: culling, FSR 2, particles) and indexed and indirect draws.

Ray tracing is optional (`EnableRayTracingForModel`): `OPTIONS5.RaytracingTier = 0` is enough.

## Status in our code

`B` = `src/x64_recomp/x64_d3d12_bridge.cpp` · `F` = `src/render_core/frontends/d3d12/d3d12_device.cpp` · `X` = `src/render_core/frontends/dxgi/dxgi_device.cpp` · `T` = `tests/test_x64_d3d12_bridge.cpp`.

A method with no implementation in the vtable returns `E_NOTIMPL` and logs `[x64 d3d12] pendiente: <Interfaz>::<Método>` (`B:248`). An unregistered import stops the run.

| Area | Method | Status | Where |
|---|---|---|---|
| Exports | `D3D12CreateDevice` / `#101`, `#102`, `D3D12SerializeRootSignature` (1.0) and versioned, `CreateDXGIFactory`/`1`/`2` | done | `B:2200-2236`; T `TestBridge`, `TestRootSignatureFormat` |
| Exports | `DXGIGetDebugInterface` | **missing** (stops the run) | — |
| Factory | `EnumAdapters(1)`, `ByLuid`, `ByGpuPreference`, `CreateSwapChain(ForHwnd)`, QI to Factory5/6 | done | `B:790-908` |
| Factory | `CheckFeatureSupport(ALLOW_TEARING)` | done (answers 0) | `B:843` |
| Factory | `MakeWindowAssociation` | stub S_OK | `B:849` |
| Adapter | `GetDesc` / `GetDesc1` | done; VendorId Apple `0x106B`, VRAM = `recommendedMaxWorkingSetSize` (another agent is changing it) | `B:910`, `X:54-60` |
| Adapter | QI to `IDXGIAdapter2/3/4`, `QueryVideoMemoryInfo`, `SetVideoMemoryReservation` | **missing** (only Adapter and Adapter1, `B:145`) | — |
| Adapter | `EnumOutputs` / `IDXGIOutput*` (modes, `GetDesc1`, `FindClosestMatchingMode`) | **missing** (`DXGI_ERROR_NOT_FOUND`) | `B:932` |
| SwapChain | `Present`/`Present1`, `GetBuffer`, `GetCurrentBackBufferIndex`, `GetDesc(1)`, `ColorSpace` | done (blocking presentation: another agent is changing it) | `B:943-1040`, `X:113` |
| SwapChain | `ResizeBuffers` | partial: does not release the `buffers[]` the bridge keeps, and `X:139` returns `INVALID_CALL` while there are references | `B:982` |
| SwapChain | `SetMaximumFrameLatency`, `GetFrameLatencyWaitableObject`, `SetFullscreenState`, QI to SwapChain4 / `SetHDRMetaData` | **missing** | — |
| Device | `CreateCommandQueue`/`Allocator`/`List`, `CreateFence`, `CreateDescriptorHeap`, `GetDescriptorHandleIncrementSize`, `CreateRootSignature`, `CreateRTV`/`DSV`, `CopyDescriptorsSimple` | done | `B:1061-1265` |
| Device | `CheckFeatureSupport` `ARCHITECTURE`, `FEATURE_LEVELS`, `SHADER_MODEL` (lowers to the maximum and gives S_OK, as MetalHorizon requires), `ROOT_SIGNATURE` | done | `B:1267-1310` |
| Device | `CheckFeatureSupport` `OPTIONS`(0), `OPTIONS1`(8), `OPTIONS5`(27), `ARCHITECTURE1`(16), `FORMAT_SUPPORT`(2), `GPU_VA_SUPPORT`(10), `OPTIONS2..4/7`, `FORMAT_INFO` | **missing**: E_NOTIMPL, and AoM aborts | `B:1306`; T:333 asserts E_NOTIMPL |
| Device | `SHADER_MODEL` with the null translator | **risk**: returns 6.1 (`dxil_translator.cpp:39`); without MSC, "Shader model too low". With MSC it returns 6.6 (`dxil_translator_msc.cpp:236`) | — |
| Device | `CreateCommittedResource` | partial: buffers and Tex2D/3D DEFAULT; no 1D, MSAA, TYPELESS (`ToGpuFormat`) or UPLOAD textures; ignores the ClearValue | `B:1157`, `F:887` |
| Device | `CreateCBV`/`SRV`/`UAV`/`Sampler`, `CopyDescriptors` | stub (they write nothing) | `B:1261` |
| Device | `GetResourceAllocationInfo` / `GetCopyableFootprints` | partial: buffers only; with textures it returns `UINT64_MAX` | `B:1339`, `B:1362` |
| Device | `CreateHeap`, `CreatePlacedResource`, `CreateReservedResource`, `CreateQueryHeap`, `CreateCommandSignature`, `SetStablePowerState`, `CreateCommandList1`, `CreateCommittedResource1`, `CreateHeap1` | **missing** (we advertise Device4/5 through QI, so E_NOTIMPL there is fatal) | — |
| Device | `MakeResident`/`Evict`, `GetNodeCount`, `GetAdapterLuid`, `GetCustomHeapProperties` | done | `B:1066-1335` |
| PSO | Graphics: MSC + metallib, invalid = "unused", `APPEND_ALIGNED` → offsets | done | `B:1494`; `test_d3d12_msc.cpp` |
| PSO | Compute | **missing**: always "unused" (`kDropComputeNotImplemented`, `B:1535`); `GpuCommandList` has no compute encoder | `F:790` |
| PSO | `CreatePipelineState` (streams, Device2), `CreatePipelineLibrary` | **missing** [H: BANG uses the classic descriptors] | — |
| Queue | `ExecuteCommandLists`, `Signal`, `GetDesc`, markers | done (a single `MTL4CommandQueue`) | `B:1620` |
| Queue | `Wait` | partial: fails if the signal is not yet enqueued ("Wait On Queue") | `B:1650` |
| Queue | `GetTimestampFrequency`, `GetClockCalibration` | **missing** | — |
| Fence | `GetCompletedValue`, `Signal`, `SetEventOnCompletion` | done | `B:1679` |
| List | `Reset`/`Close`, `Draw(Indexed)Instanced`, `RSSet*`, `IASet*`, `OMSetRenderTargets`/`BlendFactor`/`StencilRef`, `ClearRTV`/`DSV`, `ResourceBarrier`, `CopyBufferRegion`, `SetGraphicsRoot32BitConstant(s)`/`CBV` | done | `B:1841-2043`, `F:395-815`; `test_d3d12_metal4.cpp` |
| List | Draw with `StartInstanceLocation != 0` | partial: it is dropped (`F:738`) | — |
| List | `SetDescriptorHeaps`, `SetGraphicsRootDescriptorTable`, `SetCompute*`, `SetGraphicsRootSRV`/`UAV` | **another agent is doing it** (argument buffers) | `B:1958` |
| List | `Dispatch` | stub (dropped and counted) | `B:1878`, `F:790` |
| List | `CopyTextureRegion`, `CopyResource`, `ResolveSubresource`, `ClearUnorderedAccessView*`, `ExecuteIndirect`, `Begin`/`EndQuery`, `ResolveQueryData`, `SetPredication`, `BeginRenderPass`/`EndRenderPass` (List4), `WriteBufferImmediate` | **missing** | — |
| Resource | `Map`/`Unmap` without copies, `GetDesc`, `GetGPUVirtualAddress`, `GetHeapProperties` | done | `B:1747` |
| Resource | `WriteToSubresource`, `ReadFromSubresource` | **missing** [H: rarely used] | — |

### Shaders (Metal Shader Converter)

- SM 6.5 and 6.2: MSC advertises up to 6.6, so that is enough. Wave ops: MSC lowers them to simdgroup (32 lanes); they can be advertised with `WaveLaneCountMin = WaveLaneCountMax = 32`. Int64: supported. Native 16-bit (36 shaders): `OPTIONS4.Native16BitShaderOpsSupported = 1`.
- **Bindless:** with SM ≤ 6.5 there is no SM 6.6 `ResourceDescriptorHeap`; AoM uses unbounded arrays in tables of the global root signature. `ResourceBindingTier = 3` must be advertised in `OPTIONS` [H: with a lower tier the engine may refuse or take another path]. Converting them depends on the global root signature (another agent).
- The 17 ray query shaders stay out while `RaytracingTier = 0`.

## What depends on work in progress

- **Argument buffers agent** (`SetGraphicsRoot*`/`SetComputeRoot*`, `SetDescriptorHeaps`, tables in MSC format, residency, "unused" PSO → used). Depending on it: writing descriptors (`CreateSRV`/`UAV`/`CBV`/`Sampler`, `CopyDescriptors`) in the `IRDescriptorTableEntry` format, which Batch 3 leaves to that agent unless it says otherwise; Batch 4's compute bindings; and draws moving from "dropped" to drawn.
- **Presentation and VRAM agent** (`X`). Depending on it: the VRAM value `QueryVideoMemoryInfo` returns (Batch 2 only adds the interface and reads `DxgiAdapter`); MetalHorizon uses `phys_footprint` for the usage and about 38 GB; `GetFrameLatencyWaitableObject`, which must hang off non-blocking presentation.

## Batches

Almost everything lives in `B`. **Shared region:** `enum class Kind`, `KindInterface`, `KindIids`, `namespace names`, `EnsureVtables`, `vtbl_` (`std::array<…,13>`, `B:442`) and `struct Obj`. To avoid collisions, **Batch 1 first opens a small commit** that adds all the new `Kind`s (`Output`, `Heap`, `QueryHeap`, `CommandSignature`), their IIDs (Adapter2/3/4, SwapChain4, Output/1/6, Heap, QueryHeap, CommandSignature) and named vtables, without bodies. The other batches start from that commit and only touch their `XxxImpl()`.

### Batch 1: `createDevice` does not abort (goes first)

- **Functions:** in `DeviceImpl`, the `CheckFeatureSupport` lambda (`B:1267`): `OPTIONS`, `OPTIONS1` (WaveOps=1, lanes 32/32, Int64=1), `OPTIONS2`, `OPTIONS3`, `OPTIONS4`, `OPTIONS5` (RaytracingTier=0, RenderPassesTier=0), `OPTIONS7`, `ARCHITECTURE1`, `GPU_VIRTUAL_ADDRESS_SUPPORT`, `FORMAT_SUPPORT`/`FORMAT_INFO` according to `ToGpuFormat`; an unknown feature returns `E_INVALIDARG`, not `E_NOTIMPL`. `RegisterExports` adds `DXGIGetDebugInterface` (`DXGI_ERROR_SDK_COMPONENT_MISSING`). `CreateCommandSignature` and `CreateQueryHeap` only create the object (they parse and store the arguments).
- **Tests:** in `T`, change the assertion at `:333` and add a synthetic "AoM createDevice" sequence: Factory1 → QI Factory5 → device → the 7 queries → 3 queues → 4 fences → root signature 1.0 with an unbounded table → 2 command signatures. All `S_OK`, with no `pendiente` entries.
- **Success log:** `pendiente: ID3D12Device::CheckFeatureSupport feature 0/8/27` and `ID3D12Device5::CreateCommandSignature` stop appearing; the game prints "Feature level supported" and the VRAM block.

### Batch 2: DXGI surface (in parallel with 3 and 4)

- **Functions:** `AdapterImpl` (QI Adapter2/3/4, `GetDesc2`/`GetDesc3`, `QueryVideoMemoryInfo`, `SetVideoMemoryReservation`, `RegisterVideoMemoryBudgetChangeNotificationEvent`), `EnumOutputs` and a new `OutputImpl` (`GetDesc`, `GetDesc1`, `GetDisplayModeList(1)` from `NSScreen`, `FindClosestMatchingMode`, `WaitForVBlank`), and in `SwapChainImpl`: QI SwapChain4, `SetHDRMetaData` (S_OK without HDR), `SetMaximumFrameLatency`/`GetFrameLatencyWaitableObject` and a `ResizeBuffers` that releases the bridge's `buffers[]`.
- **Check:** whether `checkMinimumSpec` branches by VendorId (today `0x106B`; MetalHorizon fakes NVIDIA for Forza). Without the exe running it stays [H]; add a test environment variable, do not change the default value.
- **Tests:** EnumOutputs(0) gives an output and EnumOutputs(1) gives NOT_FOUND; `QueryVideoMemoryInfo` LOCAL/NON_LOCAL; `ResizeBuffers` after `GetBuffer`+`Release` gives S_OK.
- **Success log:** `pendiente: IDXGIAdapter::EnumOutputs` and `QueryInterface {...}` for Adapter3 or SwapChain4 disappear.

### Batch 3: resources and texture upload (in parallel)

- **`B` functions:** in `DeviceImpl`: `CreateHeap`(1), `CreatePlacedResource`, `CreateCommittedResource1`, `GetResourceAllocationInfo`(1) and `GetCopyableFootprints` with textures (format table: 4×4 BC blocks, alignment of 512 per subresource and 256 per row). In `ListImpl`: `CopyTextureRegion` (buffer ↔ texture by footprint, texture → texture) and `CopyResource`. In `ResourceImpl`: `WriteToSubresource`.
- **`F` and gpu functions:** `D3D12Device::CreateCommittedResource` (TYPELESS, 1D, ClearValue), a new `CreatePlacedResource` on `MTLHeap`, `D3D12GraphicsCommandList::CopyTextureRegion`/`CopyResource`, and `GpuCommandList::CopyBufferToTexture`/`CopyTextureToTexture` in `gpu_device.hpp` + `gpu_metal4.mm`. TYPELESS in `ToGpuFormat` (`include/macky/dxgi/dxgi_types.hpp:75`): R24G8, R32, R16, R8G8B8A8 and B8G8R8A8.
- **Tests:** in `test_d3d12_metal4.cpp`, upload a BC1 texture and an RGBA8 one via UPLOAD + footprint and read it back with `ReadbackTextureForTest`; placed resource on a heap with aliasing and an ALIASING barrier; depth R24G8_TYPELESS with a D24S8 DSV.
- **Success log:** no `pendiente: …GetCopyableFootprints texture`, `CreateHeap`, `CreatePlacedResource` or `CopyTextureRegion` remain.
- **Views** (`CreateSRV`/`UAV`/`CBV`/`Sampler`): confirm with the argument buffers agent. If it does not cover them, they go here, in the MSC format of its table.

### Batch 4: compute, indirect draws and base instance (in parallel; with Batch 1 for command signatures)

- **Gpu:** compute encoder in `GpuCommandList` (`SetComputePipeline`, `Dispatch`, `DispatchIndirect`, `DrawIndexedIndirect`, `base_instance` in `Draw`/`DrawIndexed`) and compute pipeline from metallib in `GpuCompiler`.
- **`F`:** `D3D12Device::CreateComputePipelineStateFromMetallib`, `D3D12GraphicsCommandList::Dispatch`, `ExecuteIndirect` (with count buffer) and `ClearUnorderedAccessView*`; remove the drop in `PrepareDraw` (`F:738`).
- **`B`:** the compute branch of `CreatePipelineState` (`B:1529-1536`), and in `ListImpl`: `Dispatch`, `ExecuteIndirect` and `ClearUAV*`. The `SetComputeRoot*` bindings belong to the argument buffers agent.
- **Tests:** a CS from MSC's test folder that writes a UAV, read back; ExecuteIndirect DrawIndexed with arguments in a buffer; draw with StartInstance=1.
- **Success log:** the drop counter `compute pipelines not implemented` in the `[d3d12]` summary (`D3D12DropCounter::Summary`) goes down to 0.

### Batch 5: queries and synchronization between queues (after Batch 1)

- **`B`:** in `QueueImpl`: `GetTimestampFrequency` and `GetClockCalibration` (CPU clock, like MetalHorizon), and a `Wait` that accepts values another queue will signal later (it enqueues the wait on Metal's timeline, without `E_NOTIMPL`). In `ListImpl`: `BeginQuery`/`EndQuery`/`ResolveQueryData` (TIMESTAMP with the clock, OCCLUSION with the core's `BeginOcclusionQuery`) and `SetPredication` as a no-op.
- **Tests:** Wait(copy → direct) before the Signal and correct order; ResolveQueryData writes two increasing timestamps.
- **Success log:** `pendiente: ID3D12CommandQueue::Wait por un valor que aún no tiene señal encolada` disappears.

**Order:** first the skeleton commit (Kinds), then Batch 1, then 2, 3 and 4 in parallel, and Batch 5 with 1 or after it. **First frame** = Batches 1, 2 and 3, plus the argument buffers work (a menu made of draws). Batch 4 is needed if the menu depends on compute (FSR 2 or particles) [H]. In the real run, the test is that `Present` advances `present_count_` with no new `pendiente:` and that the `[d3d12]` summary shows draws issued > 0.
