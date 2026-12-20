#pragma once

#include "macky/dxgi/dxgi_types.hpp"
#include "macky/dxgi/present_dump.hpp"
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
// DXGI_ADAPTER_DESC1 memory of Apple Silicon. PROVISIONAL recommendation for AoM Retold
// (aomretold-mac/docs/vram-analisis.md §6, approved to try; the final numbers come out of runs
// with the game, §7). WS = recommendedMaxWorkingSetSize, GiB = 2^30 bytes:
//   DedicatedVideoMemory  = clamp(RAM - 8 GiB, 2 GiB, min(16 GiB, WS - 2 GiB))
//   SharedSystemMemory    = WS - DedicatedVideoMemory
//   DedicatedSystemMemory = 0 (DXVK dxgi_adapter.cpp:509, Wine dxgi/adapter.c:186)
// RAM - 8 GiB keeps what macOS, the game's CPU side and the translator really use; the 2 GiB
// floor is the official minimum (GTX 645 2 GB); the 16 GiB cap is past anything AoM asks for;
// WS - 2 GiB keeps a shared part. Dedicated + shared = the working set, never the RAM twice. No
// exact multiple of 4 GiB (DXVK :478-485: minus 32 MiB). Example with the WS of real Macs: 8 GB
// -> 2, 16 GB -> 8, 24 GB -> 16, 32 GB -> 16, 64 GB -> 16 GiB dedicated. Below 4 GiB of working
// set (no shipping Mac) it is split in halves. MACKY_DXGI_DEDICATED_MB overrides the dedicated
// part for tests (§7.8). D3D9 (GetAvailableTextureMem, GetAdapterIdentifier) does not use this.
struct AdapterMemory {
    uint64_t dedicated_video = 0;
    uint64_t dedicated_system = 0;
    uint64_t shared_system = 0;
};
AdapterMemory SplitAdapterMemory(uint64_t recommended_working_set, uint64_t physical_memory);

// QueryVideoMemoryInfo(LOCAL).Budget, PROVISIONAL (vram-analisis.md §5-§6). The bridge declares
// UMA = 1, so LOCAL is the whole unified pool and NON_LOCAL is empty (what D3D12MA and a Windows
// iGPU see):
//   cpu    = max(footprint - usage, 0)   (the process's CPU-side memory)
//   Budget = clamp(RAM - 3 GiB - cpu, max(dedicated, usage + 256 MiB), WS)
// The lower bound wins over WS: the Budget never drops below the usage (a game that does not
// trim would only get E_OUTOFMEMORY from D3D12MA's WITHIN_BUDGET, §5).
uint64_t LocalVideoMemoryBudget(uint64_t physical_memory, uint64_t working_set, uint64_t dedicated,
                                uint64_t usage, uint64_t footprint);

// MTLDevice.currentAllocatedSize of the system default device, the one gpu::GpuDevice uses
// (MTLCreateSystemDefaultDevice hands out the same object). dxgi_metal.mm.
uint64_t MetalCurrentAllocatedSize();

// hw.memsize. 0 if sysctl fails.
uint64_t PhysicalMemory();

// The process's physical footprint (task_info TASK_VM_INFO phys_footprint: dirty + compressed
// pages, what Activity Monitor shows). On unified memory it includes every Metal allocation. 0 if
// the kernel does not answer.
uint64_t ProcessPhysFootprint();

// LUID of the single Metal adapter. Windows hands out small non-zero LUIDs per boot; a fixed one
// keeps DXGI (DXGI_ADAPTER_DESC1, EnumAdapterByLuid, ID3D12Device::GetAdapterLuid) and D3DKMT
// (D3DKMTEnumAdapters2/3, x64_d3d12_bridge) pointing at the same adapter.
constexpr LUID kAdapterLuid{0x00004D4Bu, 0};

// DXGI_ADAPTER_DESC1::DeviceId of an Apple GPU. Metal publishes no PCI device id, and a game that
// reads 0 calls the GPU unknown (AoM Retold's checkMinimumSpec). A stable FNV-1a of the adapter's
// name, low 16 bits, never 0: the same Mac always reports the same id, it tells the GPUs apart and
// it borrows no other vendor's device id. Every API that names the adapter (DXGI, D3DKMT, D3D9,
// the registry) reads it through DxgiAdapter / HostGpuAdapterIdentity.
uint32_t AppleGpuDeviceId(const std::string& name);

// ---- Outputs: the Mac's displays, main display first ---------------------------------------
// EnumerateOutputs() is the single display source of the x64 runtime: IDXGIOutput here and the
// user32 monitor shims (MonitorFrom*, GetMonitorInfo*, EnumDisplayMonitors, GetSystemMetrics) read
// it, so HMONITOR, szDevice, rcMonitor and the DXGI desktop rectangle always agree.
// One per active CGDisplay (CGGetActiveDisplayList; CGMainDisplayID first). Everything is in
// physical panel pixels, the way a DPI-aware process sees a 200 % laptop on Windows
// (PROVISIONAL, aomretold-mac/docs/vram-analisis.md §6b):
//  - current mode = the panel's native mode: the CGDisplayMode flagged kDisplayModeNativeFlag
//    (IOKit IOGraphicsTypes.h) in CGDisplayCopyAllDisplayModes with
//    kCGDisplayShowDuplicateLowResolutionModes. Not the largest pixel size: the scaled backing
//    stores ("More space": 3600x2338 on the 14" panel of 3024x1964) are larger than the panel.
//    Without the flag, the largest 1:1 mode (pixels = points, never above the panel); without
//    one, the desktop's current mode. 14" -> 3024x1964, 16" -> 3456x2234, 4K -> 3840x2160,
//    5K -> 5120x2880. Refresh: the desktop's current one (120 Hz ProMotion).
//  - desktop rectangle: CGDisplayBounds (points) scaled by native pixels / points.
//  - modes: from the native one down, never above it, only with the panel's aspect (within
//    1 %), plus 1920x1080 and 1280x720 when the panel is 16:9; every rate macOS offers. No mode
//    is lowered to buy speed: the game has its own render scale and FSR 2.
//  - dpi: 96 x the desktop's backing scale (192 on Retina), for GetDpiForMonitor.
// Without any display (headless CI) a single 1920x1080@60 output stands in, flagged `synthetic`.
// Nothing here changes the Mac's display mode.
struct DxgiOutputInfo {
    std::string device_name;            // "\\.\DISPLAY1", as GetMonitorInfo's szDevice
    uint32_t display_id = 0;            // CGDirectDisplayID (0 when synthetic)
    int32_t left = 0, top = 0, right = 0, bottom = 0;
    uint32_t rotation = DXGI_MODE_ROTATION_IDENTITY;
    uint64_t monitor = 0;               // HMONITOR: 0x00010001 + index, as the user32 shims
    uint32_t width = 0, height = 0;     // current mode, pixels
    DXGI_RATIONAL refresh{60, 1};       // current mode
    uint32_t bits_per_color = 8;
    uint32_t dpi = 96;                  // 96 x backingScaleFactor: 192 on Retina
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

    // IDXGIAdapter3::QueryVideoMemoryInfo(NodeIndex, MemorySegmentGroup), recomputed on every
    // call (PROVISIONAL, vram-analisis.md §6). LOCAL: CurrentUsage = MetalCurrentAllocatedSize(),
    // Budget = LocalVideoMemoryBudget(RAM, WS, dedicated, usage, ProcessPhysFootprint()),
    // AvailableForReservation = Budget. NON_LOCAL: all zero (UMA = 1: everything is LOCAL, as
    // D3D12MA counts it). E_INVALIDARG for node > 0 or an unknown group (DXVK :287-292).
    HRESULT QueryVideoMemoryInfo(uint32_t node, uint32_t group, DXGI_QUERY_VIDEO_MEMORY_INFO* out) const;
    // Stored and echoed as CurrentReservation; more than AvailableForReservation is
    // DXGI_ERROR_INVALID_CALL (DXVK dxgi_adapter.cpp:327-345).
    HRESULT SetVideoMemoryReservation(uint32_t node, uint32_t group, uint64_t reservation);

private:
    std::string name_;
    DXGI_ADAPTER_DESC1 desc_{};
    uint64_t physical_ = 0, working_set_ = 0;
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

    // Back buffer dump at Present (present_dump.hpp). The factory turns it on from
    // MACKY_DUMP_PRESENT_DIR; tests pass a config. A disabled config removes it (flushing first).
    void EnableDump(PresentDumpConfig config);
    PresentDumper* Dumper() const { return dumper_.get(); }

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
    std::unique_ptr<PresentDumper> dumper_;   // nullptr = off (the normal case)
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
