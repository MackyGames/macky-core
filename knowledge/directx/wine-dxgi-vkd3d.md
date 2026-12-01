---
summary: How Wine's dxgi and vkd3d implement DXGI and Direct3D 12: the D3D12 swap chain with a worker thread and frame-latency semaphore, ExecuteCommandLists as queued ops, fences on timeline semaphores with a fence worker, barrier translation, lazy render passes and pipelines, root signature layout, descriptor heaps, heap memory types, Map rules and the entry points that are stubs
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: Wine (dlls/dxgi/swapchain.c and factory.c)
    url: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c
  - publisher: vkd3d (libs/vkd3d/command.c)
    url: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c
  - publisher: vkd3d (libs/vkd3d/state.c)
    url: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c
  - publisher: vkd3d (libs/vkd3d/resource.c)
    url: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/resource.c
  - publisher: vkd3d (libs/vkd3d/device.c)
    url: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c
---

# Wine dxgi and vkd3d: DXGI and Direct3D 12

> Facts about Wine commit 23d161d8c6b7 and vkd3d commit 5947216eb136 (read-only). vkd3d's vtables are the most derived ones (`ID3D12Device9`, `ID3D12GraphicsCommandList6`, `ID3D12Resource2`, `ID3D12Fence1`). Vulkan names stand for the equivalent Metal concept; the mapping is macky-core's decision, not stated here.

## DXGI objects
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=dxgi, factory, adapter, output, EnumAdapters, CreateSoftwareAdapter, IDXGIFactory, adaptadores -->
- Wine's dxgi factory, adapter and output are wrappers over wined3d objects; the factory keeps a private store for `SetPrivateData` and releases wined3d with it. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/factory.c#L68-L118]
- `IDXGIFactory::EnumAdapters` is just `EnumAdapters1`, and `CreateSoftwareAdapter` is a FIXME stub. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/factory.c#L163-L243]
- `MakeWindowAssociation` unregisters the previous windows and registers the new one with wined3d (`wined3d_unregister_windows`, `wined3d_register_window`). [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/factory.c#L171-L192]
- The factory exposes `IDXGIFactory` through `IDXGIFactory7`; the adapter chain goes to `IDXGIAdapter4`, the swap chain to `IDXGISwapChain4` and the output to `IDXGIOutput6`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/include/dxgi1_6.idl#L87-L132]

## D3D12 swap chain
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=swap chain, IDXGISwapChain, Present, ResizeBuffers, frame latency, flip model, sync interval, cadena de intercambio -->
- Wine has a separate swap chain implementation for D3D12 devices (`d3d12_swapchain_vtbl`) that creates a Vulkan swapchain, wraps each image as a D3D12 resource with `vkd3d_create_image_resource`, and presents from a worker thread driven by a queue of ops. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L1773-L1800] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L3102]
- `Present` rejects a sync interval above 4 with `DXGI_ERROR_INVALID_CALL`, and `DXGI_PRESENT_TEST` returns `S_OK` without presenting. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2360-L2380]
- Unless the swap chain was created with the frame-latency-waitable flag, `Present` first waits up to 2000 ms on the frame-latency semaphore and then succeeds anyway. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2380-L2395]
- `Present` enqueues a present op for the worker, signals a present fence on the command queue from the CPU timeline, and advances the current buffer index modulo `BufferCount`. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2395-L2420]
- `GetBuffer` hands out the D3D12 resources wrapping the swap-chain images. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2429-L2445]
- `ResizeBuffers` returns `DXGI_ERROR_INVALID_CALL` while any back-buffer resource still has references beyond the swap chain's own. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2613-L2635]
- `ResizeBuffers` with width or height 0 takes the window client size, and an unchanged size, format and count only resets the buffer index to 0 instead of recreating buffers. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2636-L2690]
- D3D12 swap chains accept only flip effects (`FLIP_SEQUENTIAL`, `FLIP_DISCARD`) and a validated buffer count. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L74-L100] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L3289-L3295]
- `GetFrameStatistics` is a FIXME stub; `SetFullscreenState` goes through wined3d's swap-chain state. [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2447-L2530] [Wine: https://gitlab.winehq.org/wine/wine/-/blob/23d161d8c6b7b26ffa23666956bace3adc677976/dlls/dxgi/swapchain.c#L2765-L2772]

## Queues, lists and fences
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=ExecuteCommandLists, command queue, fence, timeline semaphore, Signal, Wait, SetEventOnCompletion, fence worker, cola de comandos, valla -->
- `ExecuteCommandLists` does not submit directly: it appends an `EXECUTE` op to the queue's op array under a mutex and calls `submit_locked`; a list still in the recording state marks the device as removed with `DXGI_ERROR_INVALID_CALL`. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L6990-L7040]
- Queue `Signal` and `Wait` are also queued ops, and `Signal` takes a reference on the fence until the op runs. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L7095-L7125] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L7435]
- Fence values live under a per-fence mutex; `GetCompletedValue` returns the stored value. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L1104-L1115]
- A CPU `Signal` on a fence uses a timeline semaphore when the device has one, otherwise a plain signal; events registered with `SetEventOnCompletion` are kept in a list and signalled when the value is reached. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L1135-L1225]
- A fence worker thread per queue waits for the GPU timeline semaphore (or fence) and then signals the pending fence values and events. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L310-L480]
- `ID3D12CommandQueue::SetMarker`, `BeginEvent` and `EndEvent` are FIXME stubs. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L7046-L7066]

## Command list recording
<!-- tags: topic=graphics; platform=windows; concern=performance; keywords=ResourceBarrier, render pass, draw, pipeline, strip cut, command list, barreras, lista de comandos, pasada de render -->
- `ResourceBarrier` first ends the current render pass; barriers flagged `BEGIN_ONLY` are skipped (`continue`), so the work happens at the matching end barrier; an invalid state marks the whole command list as invalid. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L4486-L4540]
- Transition barriers become image layout and access transitions batched into one `vkCmdPipelineBarrier` per call, and UAV barriers become a memory barrier on the resource's current layout. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L4540-L4715]
- A draw begins the render pass lazily: it updates the graphics pipeline, the framebuffer and the descriptors, and only then begins a pass if none is current. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L3602-L3640]
- Pipelines are created lazily by `d3d12_pipeline_state_get_or_create_pipeline`, keyed by primitive topology, vertex strides and depth format; viewport, scissor, blend constants, stencil reference and depth bounds are dynamic state. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c#L4138-L4215]
- The strip-cut value is derived from the index buffer format in Vulkan, so vkd3d only logs a FIXME when a strip-cut value and an index format disagree. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L3708-L3735]
- `ClearState`, `ExecuteBundle` and `CopyTiles` are FIXME stubs in the command list. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L2753] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L4715] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L4240]

## Root signatures and descriptors
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=root signature, push constants, root descriptor, descriptor table, static sampler, descriptor heap, firma raíz, tabla de descriptores -->
- Root 32-bit constants become push-constant ranges per shader visibility, each rounded up to 4 dwords; with `D3D12_SHADER_VISIBILITY_ALL` all constants share one range, because two ranges may not name the same stage. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c#L601-L660]
- Root CBV, SRV and UAV parameters become push descriptors, tracked in a `push_descriptor_mask` bit per root parameter. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c#L1338-L1375]
- Descriptor tables become descriptor-set bindings per range, and static samplers get their own bindings. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c#L1205-L1410]
- Root signature creation runs root descriptors, then push constants, static samplers and tables, in that order. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/state.c#L1771-L1790]
- A descriptor heap creates one descriptor pool with update-after-bind and one set per descriptor type, sized to the heap's `NumDescriptors`. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/resource.c#L4314-L4415]
- `CopyDescriptorsSimple` is a special case of `CopyDescriptors`, and descriptor writes go through an atomic write. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L4433-L4510]

## Resources and heaps
<!-- tags: topic=graphics; platform=windows; concern=compatibility; keywords=heap, upload, readback, committed resource, placed resource, Map, memory type, UMA, recursos comprometidos, mapear memoria -->
- Heap types pick memory by property flags: DEFAULT is device-local, UPLOAD is host-visible and coherent, READBACK is host-visible, cached and coherent with a non-cached fallback. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/resource.c#L39-L75]
- `Map` fails with `E_INVALIDARG` for resources that are not CPU accessible; textures log a FIXME and return `E_INVALIDARG`, and a resource without a heap returns `E_NOTIMPL`. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/resource.c#L1427-L1465]
- With a NULL read range `Map` invalidates the whole buffer's CPU cache, otherwise only the given range. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/resource.c#L1466-L1475]
- `CreateCommittedResource`, `CreateHeap`, `CreatePlacedResource` and `CreateReservedResource` are separate creators; `CheckFeatureSupport` consults whether the device is UMA. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L4685-L4757] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L3438]
- `CreateSharedHandle`, `OpenSharedHandle`, `OpenSharedHandleByName` and `SetStablePowerState` are FIXME stubs. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L4778-L4800] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L4985]
- The device vtable is `ID3D12Device9` and the list vtable is `ID3D12GraphicsCommandList6`, so the extension interfaces up to those versions are implemented. [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/device.c#L5621] [vkd3d: https://gitlab.winehq.org/wine/vkd3d/-/blob/5947216eb1365f485cb609073e1a0cf413539e1b/libs/vkd3d/command.c#L6438]
