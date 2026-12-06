#pragma once

#include "macky/dxgi/dxgi_types.hpp"
#include "macky/gpu/gpu_device.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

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
// DxgiAdapter::QueryVideoMemoryInfo reports Budget = dedicated_video (LOCAL) and shared_system
// (NON_LOCAL), so "Dedicated VRAM", AvailableVRAM and DeviceVRAM agree, and CurrentUsage from
// phys_footprint, not virtual_size (MetalHorizon, tools/forza-patches/0018: virtual_size showed
// "87 GB / 32 GB").
struct AdapterMemory {
    uint64_t dedicated_video = 0;
    uint64_t dedicated_system = 0;
    uint64_t shared_system = 0;
};
AdapterMemory SplitAdapterMemory(uint64_t recommended_working_set, uint64_t physical_memory);

// The process's physical footprint (task_info TASK_VM_INFO phys_footprint: dirty + compressed
// pages, what Activity Monitor shows). On unified memory it includes every Metal allocation. 0 if
// the kernel does not answer.
uint64_t ProcessPhysFootprint();

// LUID of the single Metal adapter. Windows hands out small non-zero LUIDs per boot; a fixed one
// keeps DXGI (DXGI_ADAPTER_DESC1, EnumAdapterByLuid, ID3D12Device::GetAdapterLuid) and D3DKMT
// (D3DKMTEnumAdapters2/3, x64_d3d12_bridge) pointing at the same adapter.
constexpr LUID kAdapterLuid{0x00004D4Bu, 0};

// ---- Outputs: the Mac's displays, main display first ---------------------------------------
// One per active CGDisplay (CGGetActiveDisplayList; CGMainDisplayID first). Coordinates and
// modes are in pixels: the desktop rectangle scales CGDisplayBounds (points) by the current
// mode's pixel/point ratio. Without any display (headless CI) a single 1920x1080@60 output stands
// in, flagged `synthetic`. Nothing here changes the Mac's display mode.
struct DxgiOutputInfo {
    std::string device_name;            // "\\.\DISPLAY1", as GetMonitorInfo's szDevice
    uint32_t display_id = 0;            // CGDirectDisplayID (0 when synthetic)
    int32_t left = 0, top = 0, right = 0, bottom = 0;
    uint32_t rotation = DXGI_MODE_ROTATION_IDENTITY;
    uint64_t monitor = 0;               // HMONITOR: 0x00010001 + index, as the user32 shims
    uint32_t width = 0, height = 0;     // current mode, pixels
    DXGI_RATIONAL refresh{60, 1};       // current mode
    uint32_t bits_per_color = 8;
    bool synthetic = false;
    std::vector<DXGI_MODE_DESC1> modes; // Format UNKNOWN; sorted by width, height, refresh
};
std::vector<DxgiOutputInfo> EnumerateOutputs();

// IDXGIOutput::GetDisplayModeList(1) for `format`: the output's modes with that format
// (scanline PROGRESSIVE, scaling UNSPECIFIED; with DXGI_ENUM_MODES_SCALING also CENTERED and
// STRETCHED copies), or none for a format the layer cannot scan out.
std::vector<DXGI_MODE_DESC1> OutputModes(const DxgiOutputInfo& o, DXGI_FORMAT format, uint32_t flags);
// IDXGIOutput1::FindClosestMatchingMode1, DXVK's rules (dxgi_output.cpp:113-200, 557-640):
// unspecified fields take the current mode's, then closest resolution, then closest refresh.
HRESULT FindClosestMatchingMode(const DxgiOutputInfo& o, const DXGI_MODE_DESC1& want, bool has_device,
                                DXGI_MODE_DESC1* out);
// IDXGIOutput::WaitForVBlank: sleeps to the next refresh boundary of the output's current mode,
// never longer than one refresh period.
void WaitForVBlank(const DxgiOutputInfo& o);

// ---- Adapter: snapshot of the Metal 4 GPU behind a gpu::GpuDevice ---------------------------
class DxgiAdapter {
public:
    explicit DxgiAdapter(const gpu::GpuDevice& device);

    HRESULT GetDesc1(DXGI_ADAPTER_DESC1* out) const;
    const std::string& Name() const { return name_; }              // UTF-8, e.g. "Apple M3 Max"
    uint64_t DedicatedVideoMemory() const { return desc_.DedicatedVideoMemory; }
    uint64_t SharedSystemMemory() const { return desc_.SharedSystemMemory; }

    // IDXGIAdapter3::QueryVideoMemoryInfo(NodeIndex, MemorySegmentGroup): Budget = the LOCAL /
    // NON_LOCAL halves of DXGI_ADAPTER_DESC1; CurrentUsage (LOCAL) = ProcessPhysFootprint(), NON_LOCAL
    // 0 (one pool: everything counts against the dedicated half); AvailableForReservation = Budget / 2
    // (DXVK dxgi_adapter.cpp:315). E_INVALIDARG for node > 0 or an unknown group (DXVK :287-292).
    HRESULT QueryVideoMemoryInfo(uint32_t node, uint32_t group, DXGI_QUERY_VIDEO_MEMORY_INFO* out) const;
    // Stored and echoed as CurrentReservation; more than AvailableForReservation is
    // DXGI_ERROR_INVALID_CALL (DXVK dxgi_adapter.cpp:327-345).
    HRESULT SetVideoMemoryReservation(uint32_t node, uint32_t group, uint64_t reservation);

private:
    std::string name_;
    DXGI_ADAPTER_DESC1 desc_{};
    uint64_t reservation_[2]{};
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
