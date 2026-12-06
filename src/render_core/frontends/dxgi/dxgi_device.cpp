#include "macky/dxgi/dxgi_device.hpp"

#include "macky/gpu/gpu_presenter.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/sysctl.h>

namespace macky::dxgi {

namespace {

// UTF-8 -> UTF-16 (BMP + surrogate pairs), truncated to `cap - 1` code units plus NUL.
void Utf8ToUtf16(const std::string& in, char16_t* out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < in.size() && o + 1 < cap;) {
        const auto c = static_cast<unsigned char>(in[i]);
        uint32_t cp = 0;
        size_t n = 1;
        if (c < 0x80) cp = c;
        else if ((c >> 5) == 0x6) { cp = c & 0x1Fu; n = 2; }
        else if ((c >> 4) == 0xE) { cp = c & 0x0Fu; n = 3; }
        else if ((c >> 3) == 0x1E) { cp = c & 0x07u; n = 4; }
        else { ++i; continue; }
        if (i + n > in.size()) break;
        for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(in[i + k]) & 0x3Fu);
        i += n;
        if (cp >= 0x10000u) {
            if (o + 2 >= cap) break;
            cp -= 0x10000u;
            out[o++] = static_cast<char16_t>(0xD800u + (cp >> 10));
            out[o++] = static_cast<char16_t>(0xDC00u + (cp & 0x3FFu));
        } else {
            out[o++] = static_cast<char16_t>(cp);
        }
    }
    out[o] = u'\0';
}

// Presentation filter for DXGI_SCALING. GpuPresenter only fits keeping aspect ratio:
// STRETCH (fill, distorting) and NONE (top-left, unscaled) have no exact equivalent yet.
// Deviation pending: STRETCH and ASPECT_RATIO_STRETCH -> Bilinear fit, NONE -> Integer.
gpu::GpuScale ToGpuScale(DXGI_SCALING s) {
    return s == DXGI_SCALING_NONE ? gpu::GpuScale::Integer : gpu::GpuScale::Bilinear;
}

constexpr uint32_t kApplePciVendor = 0x106Bu;

uint64_t PhysicalMemory() {
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0) != 0) return 0;
    return bytes;
}

} // namespace

AdapterMemory SplitAdapterMemory(uint64_t working_set, uint64_t physical) {
    constexpr uint64_t kMiB = 1ull << 20;
    constexpr uint64_t kCarveOutFloor = 512ull * kMiB;   // DXVK's iGPU carve-out (dxgi_adapter.cpp:471-474)
    constexpr uint64_t kNotPow2 = 32ull * kMiB;          // DXVK: no exact power of two past 4 GiB (:478-485)
    AdapterMemory m;
    if (working_set == 0) return m;
    if (physical == 0 || physical < working_set) physical = working_set;
    // PROVISIONAL (2026-12-06), pending the analysis of how AoM Retold uses DedicatedVideoMemory,
    // QueryVideoMemoryInfo, its quality presets and texture streaming (aomretold-mac): the RAM is
    // split in equal halves. DedicatedVideoMemory = half of the RAM, never past what Metal lets the
    // GPU keep resident; SharedSystemMemory = what is left of that working set, so dedicated +
    // shared never pass it. MACKY_DXGI_DEDICATED_MB overrides the dedicated part for tests.
    uint64_t dedicated = std::min(physical / 2, working_set);
    if (const char* v = std::getenv("MACKY_DXGI_DEDICATED_MB")) {
        const uint64_t mb = std::strtoull(v, nullptr, 10);
        if (mb) dedicated = std::min(mb * kMiB, working_set);
    }
    if (working_set <= kCarveOutFloor) return {working_set, 0, 0};
    dedicated = std::max(dedicated, kCarveOutFloor);
    uint64_t shared = working_set - dedicated;
    dedicated &= ~(kMiB - 1);
    shared &= ~(kMiB - 1);
    if (dedicated && !(dedicated & 0xFFFFFFFFull)) dedicated -= kNotPow2;
    if (shared && !(shared & 0xFFFFFFFFull)) shared -= kNotPow2;
    m.dedicated_video = dedicated;
    m.dedicated_system = 0;   // as every iGPU, DXVK and Wine (dxgi/adapter.c:186)
    m.shared_system = shared;
    return m;
}

// ================================================================================================
// DxgiAdapter
// ================================================================================================

DxgiAdapter::DxgiAdapter(const gpu::GpuDevice& device) : name_(device.Name()) {
    Utf8ToUtf16(name_, desc_.Description, sizeof(desc_.Description) / sizeof(desc_.Description[0]));
    desc_.VendorId = kApplePciVendor;
    // Unified memory reported as an integrated GPU (SplitAdapterMemory): dedicated + shared =
    // recommendedMaxWorkingSetSize, never the RAM twice.
    const AdapterMemory mem = SplitAdapterMemory(device.RecommendedWorkingSet(), PhysicalMemory());
    desc_.DedicatedVideoMemory = mem.dedicated_video;
    desc_.DedicatedSystemMemory = mem.dedicated_system;
    desc_.SharedSystemMemory = mem.shared_system;
    desc_.Flags = DXGI_ADAPTER_FLAG_NONE;
}

HRESULT DxgiAdapter::GetDesc1(DXGI_ADAPTER_DESC1* out) const {
    if (!out) return E_INVALIDARG;
    *out = desc_;
    return S_OK;
}

// ================================================================================================
// DxgiSwapChain
// ================================================================================================

DxgiSwapChain::DxgiSwapChain(gpu::GpuDevice& device, const DXGI_SWAP_CHAIN_DESC1& desc)
    : device_(device), desc_(desc) {}

DxgiSwapChain::~DxgiSwapChain() { DestroyBuffers(); }

bool DxgiSwapChain::CreateBuffers() {
    gpu::GpuTextureDesc td;
    td.type = gpu::GpuTextureType::Tex2D;
    td.format = ToGpuFormat(desc_.Format);
    td.width = desc_.Width;
    td.height = desc_.Height;
    td.usage = gpu::kUsageRenderTarget | gpu::kUsageSampled;   // GpuPresenter samples it
    for (uint32_t i = 0; i < desc_.BufferCount; ++i) {
        buffers_[i] = device_.CreateTexture(td);
        if (!buffers_[i]) {
            DestroyBuffers();
            return false;
        }
    }
    index_ = 0;
    return true;
}

void DxgiSwapChain::DestroyBuffers() {
    for (gpu::GpuTexture*& t : buffers_) {
        if (t) device_.Destroy(t);   // deferred until the GPU is done with it
        t = nullptr;
    }
}

gpu::GpuTexture* DxgiSwapChain::GetBuffer(uint32_t index) const {
    return index < desc_.BufferCount ? buffers_[index] : nullptr;
}

HRESULT DxgiSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* out) const {
    if (!out) return E_INVALIDARG;
    *out = desc_;
    return S_OK;
}

HRESULT DxgiSwapChain::Present(uint32_t sync_interval, uint32_t flags, gpu::GpuCommandList* list) {
    if (sync_interval > 4) return DXGI_ERROR_INVALID_CALL;
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) &&
        (sync_interval != 0 || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)))
        return DXGI_ERROR_INVALID_CALL;
    if (flags & DXGI_PRESENT_TEST) return S_OK;   // occlusion probe: nothing is presented

    if (presenter_) {
        presenter_->SetInterval(sync_interval);
        gpu::GpuTexture* src = buffers_[index_];
        if (list) {
            if (!presenter_->Present(list, src, ToGpuScale(desc_.Scaling))) ++dropped_frames_;
        } else {
            gpu::GpuCommandList* own = device_.BeginCommandList();
            if (!own) return E_FAIL;
            if (!presenter_->Present(own, src, ToGpuScale(desc_.Scaling))) ++dropped_frames_;
            last_present_timeline_ = device_.Submit(own);
        }
    }
    // Flip model: the next back buffer is current even when the frame was dropped.
    index_ = (index_ + 1) % desc_.BufferCount;
    ++present_count_;
    device_.BeginFrame();
    return S_OK;
}

HRESULT DxgiSwapChain::ResizeBuffers(uint32_t buffer_count, uint32_t width, uint32_t height, DXGI_FORMAT format,
                                     uint32_t flags) {
    if (buffer_refs_) return DXGI_ERROR_INVALID_CALL;
    DXGI_SWAP_CHAIN_DESC1 next = desc_;
    if (buffer_count) next.BufferCount = buffer_count;
    if (width) next.Width = width;
    if (height) next.Height = height;
    if (format != DXGI_FORMAT_UNKNOWN) next.Format = format;
    next.Flags = flags;
    if (next.BufferCount < 2 || next.BufferCount > 3) return DXGI_ERROR_INVALID_CALL;
    if (ToGpuFormat(next.Format) == gpu::GpuFormat::Invalid) return DXGI_ERROR_INVALID_CALL;
    DestroyBuffers();
    desc_ = next;
    return CreateBuffers() ? S_OK : E_OUTOFMEMORY;
}

// ================================================================================================
// DxgiFactory
// ================================================================================================

DxgiFactory::DxgiFactory(gpu::GpuDevice* device) : device_(device) {}
DxgiFactory::~DxgiFactory() = default;

HRESULT DxgiFactory::EnumAdapters(uint32_t index, std::unique_ptr<DxgiAdapter>* out) {
    if (!out) return E_INVALIDARG;
    out->reset();
    if (index != 0) return DXGI_ERROR_NOT_FOUND;
    if (!device_) {
        if (!probe_) probe_ = gpu::GpuDevice::Create();
        device_ = probe_.get();
    }
    if (!device_) return DXGI_ERROR_NOT_FOUND;   // no Metal 4 GPU
    *out = std::make_unique<DxgiAdapter>(*device_);
    return S_OK;
}

HRESULT DxgiFactory::CreateSwapChainForLayer(gpu::GpuDevice& device, void* ca_metal_layer,
                                             const DXGI_SWAP_CHAIN_DESC1& desc,
                                             std::unique_ptr<DxgiSwapChain>* out) {
    if (!out) return E_INVALIDARG;
    out->reset();
    // D3D12 only accepts flip-model swap chains (DXGI_ERROR_INVALID_CALL on Windows too).
    if (desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL && desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
        return DXGI_ERROR_INVALID_CALL;
    if (desc.SampleDesc.Count != 1 || desc.Stereo) return DXGI_ERROR_INVALID_CALL;
    if (desc.BufferCount < 2 || desc.BufferCount > 3) return DXGI_ERROR_INVALID_CALL;
    if (desc.Width == 0 || desc.Height == 0) return E_INVALIDARG;
    if (ToGpuFormat(desc.Format) == gpu::GpuFormat::Invalid) return DXGI_ERROR_INVALID_CALL;

    std::unique_ptr<DxgiSwapChain> sc(new DxgiSwapChain(device, desc));
    if (ca_metal_layer) {
        sc->presenter_ = std::make_unique<gpu::GpuPresenter>(device);
        if (!sc->presenter_->Attach(ca_metal_layer)) return E_INVALIDARG;
    }
    if (!sc->CreateBuffers()) return E_OUTOFMEMORY;
    *out = std::move(sc);
    return S_OK;
}

} // namespace macky::dxgi
