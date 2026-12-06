#pragma once

#include "macky/dxgi/dxgi_types.hpp"
#include "macky/gpu/gpu_device.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace macky::gpu {
class GpuPresenter;
}

namespace macky::dxgi {

// DXGI frontend over macky::gpu (pure C++17). Objects are plain C++ owners instead of COM:
// creation returns std::unique_ptr / HRESULT, Release is the destructor.
// Threading: same rule as gpu::GpuDevice (single-threaded).

// ---- Adapter memory --------------------------------------------------------------------------
// DXGI_ADAPTER_DESC1 memory of Apple Silicon (PROVISIONAL 2026-12-06, pending the AoM analysis in aomretold-mac): the
// RAM is split in equal halves between GPU and CPU. DedicatedVideoMemory = RAM / 2, capped at
// recommendedMaxWorkingSetSize (at least 512 MiB, DXVK :471-474); SharedSystemMemory = the rest
// of the working set; DedicatedSystemMemory = 0 (DXVK dxgi_adapter.cpp:509, Wine
// dxgi/adapter.c:186). Dedicated + shared = the working set, never the RAM twice. No exact power
// of two past 4 GiB (DXVK :478-485). 16 GB Mac (working set ~10.7 GiB): 8 GiB - 32 MiB
// dedicated, ~2.6 GiB shared. MACKY_DXGI_DEDICATED_MB overrides the dedicated part for tests.
// D3D9 (GetAvailableTextureMem, GetAdapterIdentifier) does not use this.
// IDXGIAdapter3::QueryVideoMemoryInfo is not implemented yet; when it is, Budget must be
// dedicated_video (LOCAL) and shared_system (NON_LOCAL) so "Dedicated VRAM", AvailableVRAM and
// DeviceVRAM agree, and CurrentUsage must come from phys_footprint, not virtual_size
// (MetalHorizon, tools/forza-patches/0018: virtual_size showed "87 GB / 32 GB").
struct AdapterMemory {
    uint64_t dedicated_video = 0;
    uint64_t dedicated_system = 0;
    uint64_t shared_system = 0;
};
AdapterMemory SplitAdapterMemory(uint64_t recommended_working_set, uint64_t physical_memory);

// ---- Adapter: snapshot of the Metal 4 GPU behind a gpu::GpuDevice ---------------------------
class DxgiAdapter {
public:
    explicit DxgiAdapter(const gpu::GpuDevice& device);

    HRESULT GetDesc1(DXGI_ADAPTER_DESC1* out) const;
    const std::string& Name() const { return name_; }              // UTF-8, e.g. "Apple M3 Max"
    uint64_t DedicatedVideoMemory() const { return desc_.DedicatedVideoMemory; }

private:
    std::string name_;
    DXGI_ADAPTER_DESC1 desc_{};
};

// ---- Swap chain: N back buffers (gpu::GpuTexture) + optional CAMetalLayer -------------------
class DxgiSwapChain {
public:
    ~DxgiSwapChain();
    DxgiSwapChain(const DxgiSwapChain&) = delete;
    DxgiSwapChain& operator=(const DxgiSwapChain&) = delete;

    uint32_t GetCurrentBackBufferIndex() const { return index_; }
    // Back buffer `index` (< BufferCount). nullptr if out of range. Owned by the swap chain.
    gpu::GpuTexture* GetBuffer(uint32_t index) const;
    HRESULT GetDesc1(DXGI_SWAP_CHAIN_DESC1* out) const;
    uint32_t BufferCount() const { return desc_.BufferCount; }

    // Presents the current back buffer and advances to the next one (flip model).
    // With a layer attached the blit goes through gpu::GpuPresenter: recorded into `list` when
    // given (the caller submits it), otherwise into a list of its own that is submitted here.
    // Headless (no layer): only the index rotates. Ends the frame (gpu::GpuDevice::BeginFrame).
    // sync_interval goes to GpuPresenter::SetInterval: 0 turns the layer's displaySyncEnabled
    // off, 2..4 keep the frame that many refreshes. The calling thread never waits for
    // nextDrawable; a hidden window or no drawable in time drops the frame (DroppedFrames) and
    // the Present still counts (PresentCount), with S_OK: flip model swap chains do not get
    // DXGI_STATUS_OCCLUDED (MSDN IDXGISwapChain::Present; DXMT d3d11_swapchain.cpp:746-748).
    HRESULT Present(uint32_t sync_interval, uint32_t flags, gpu::GpuCommandList* list = nullptr);

    // Recreates the back buffers. 0 keeps the current count/size, UNKNOWN keeps the format.
    // DXGI_ERROR_INVALID_CALL while a D3D12 resource still references a back buffer
    // (D3D12Device::WrapSwapChainBackBuffer), as on Windows.
    HRESULT ResizeBuffers(uint32_t buffer_count, uint32_t width, uint32_t height, DXGI_FORMAT format,
                          uint32_t flags);

    // Outstanding references from frontends that wrap a back buffer (D3D12Resource).
    void AddBufferRef() { ++buffer_refs_; }
    void ReleaseBufferRef() { if (buffer_refs_) --buffer_refs_; }
    uint32_t BufferRefs() const { return buffer_refs_; }

    gpu::GpuDevice& Device() const { return device_; }
    bool HasLayer() const { return presenter_ != nullptr; }
    uint64_t PresentCount() const { return present_count_; }
    uint64_t DroppedFrames() const { return dropped_frames_; }   // hidden window / no drawable in time
    gpu::GpuPresenter* Presenter() const { return presenter_.get(); }
    gpu::GpuTimeline LastPresentTimeline() const { return last_present_timeline_; }

private:
    friend class DxgiFactory;
    DxgiSwapChain(gpu::GpuDevice& device, const DXGI_SWAP_CHAIN_DESC1& desc);
    bool CreateBuffers();
    void DestroyBuffers();

    gpu::GpuDevice& device_;
    DXGI_SWAP_CHAIN_DESC1 desc_{};
    gpu::GpuTexture* buffers_[3]{};
    uint32_t index_ = 0;
    uint32_t buffer_refs_ = 0;
    uint64_t present_count_ = 0;
    uint64_t dropped_frames_ = 0;
    gpu::GpuTimeline last_present_timeline_ = 0;
    std::unique_ptr<gpu::GpuPresenter> presenter_;
};

// ---- Factory ---------------------------------------------------------------------------------
class DxgiFactory {
public:
    // `device` answers EnumAdapters. Without one, the first EnumAdapters creates a probe
    // gpu::GpuDevice (Apple Silicon exposes a single GPU) that lives as long as the factory.
    explicit DxgiFactory(gpu::GpuDevice* device = nullptr);
    ~DxgiFactory();
    DxgiFactory(const DxgiFactory&) = delete;
    DxgiFactory& operator=(const DxgiFactory&) = delete;

    // Index 0 is the Metal 4 GPU; any other index -> DXGI_ERROR_NOT_FOUND.
    HRESULT EnumAdapters(uint32_t index, std::unique_ptr<DxgiAdapter>* out);

    // ca_metal_layer may be nullptr (headless swap chain). Width/Height must be explicit: the
    // layer's drawableSize is not readable from C++. D3D12 rules: flip effects only,
    // BufferCount 2..3 (kFramesInFlight), SampleDesc.Count == 1.
    HRESULT CreateSwapChainForLayer(gpu::GpuDevice& device, void* ca_metal_layer, const DXGI_SWAP_CHAIN_DESC1& desc,
                                    std::unique_ptr<DxgiSwapChain>* out);

private:
    gpu::GpuDevice* device_ = nullptr;
    std::unique_ptr<gpu::GpuDevice> probe_;
};

} // namespace macky::dxgi
