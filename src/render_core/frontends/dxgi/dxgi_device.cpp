#include "macky/dxgi/dxgi_device.hpp"

#include "macky/dev_console.hpp"
#include "macky/gpu/gpu_presenter.hpp"
#include "../d3d12/d3d12_frame_trace.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <mach/mach.h>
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
constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kGiB = 1ull << 30;

} // namespace

uint64_t PhysicalMemory() {
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0) != 0) return 0;
    return bytes;
}

AdapterMemory SplitAdapterMemory(uint64_t working_set, uint64_t physical) {
    constexpr uint64_t kNotPow2 = 32ull * kMiB;   // DXVK: no exact multiple of 4 GiB (dxgi_adapter.cpp:478-485)
    AdapterMemory m;
    if (working_set == 0) return m;
    if (physical == 0 || physical < working_set) physical = working_set;
    // PROVISIONAL (aomretold-mac/docs/vram-analisis.md §6; tuned in runs with the game):
    // clamp(RAM - 8 GiB, 2 GiB, min(16 GiB, WS - 2 GiB)). Under 4 GiB of working set the floor and
    // the 2 GiB kept shared cannot both hold: halves.
    const uint64_t upper = working_set > 4 * kGiB ? std::min(16 * kGiB, working_set - 2 * kGiB) : working_set / 2;
    const uint64_t lower = std::min(2 * kGiB, upper);
    const uint64_t wanted = physical > 8 * kGiB ? physical - 8 * kGiB : 0;
    uint64_t dedicated = std::clamp(wanted, lower, upper);
    if (const char* v = std::getenv("MACKY_DXGI_DEDICATED_MB")) {
        const uint64_t mb = std::strtoull(v, nullptr, 10);
        if (mb) dedicated = std::min(mb * kMiB, working_set);
    }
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

uint64_t LocalVideoMemoryBudget(uint64_t physical, uint64_t working_set, uint64_t dedicated, uint64_t usage,
                                uint64_t footprint) {
    // PROVISIONAL (vram-analisis.md §6): clamp(RAM - 3 GiB - cpu, max(dedicated, usage + 256 MiB), WS),
    // cpu = phys_footprint - currentAllocatedSize. The floor beats the WS cap (§5).
    const uint64_t cpu = footprint > usage ? footprint - usage : 0;
    const uint64_t reserve = 3 * kGiB + cpu;
    const uint64_t raw = physical > reserve ? physical - reserve : 0;
    const uint64_t floor = std::max(dedicated, usage + 256 * kMiB);
    return std::max(std::min(raw, working_set), floor);
}

uint64_t ProcessPhysFootprint() {
    // MetalHorizon tools/forza-patches/0018: phys_footprint, never virtual_size (address space).
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
        return 0;
    return info.phys_footprint;
}

// ================================================================================================
// Outputs
// ================================================================================================

namespace {

// Formats a CAMetalLayer scans out, the ones a desktop output lists modes for.
bool ScanoutFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return true;
        default:
            return false;
    }
}

DXGI_RATIONAL Rational(double hz) {
    if (hz <= 0.0) return {60, 1};   // built-in panels may answer 0: the classic 60 Hz
    // 59.94 / 119.88 style rates as Windows reports them (60000/1001), the rest in mHz.
    const double ntsc = hz * 1.001;
    if (std::fabs(ntsc - std::round(ntsc)) < 0.005 && std::fabs(hz - std::round(hz)) > 0.01)
        return {static_cast<uint32_t>(std::lround(ntsc)) * 1000u, 1001u};
    return {static_cast<uint32_t>(std::lround(hz * 1000.0)), 1000u};
}

bool ModeLess(const DXGI_MODE_DESC1& a, const DXGI_MODE_DESC1& b) {
    if (a.Width != b.Width) return a.Width < b.Width;
    if (a.Height != b.Height) return a.Height < b.Height;
    return static_cast<uint64_t>(a.RefreshRate.Numerator) * b.RefreshRate.Denominator <
           static_cast<uint64_t>(b.RefreshRate.Numerator) * a.RefreshRate.Denominator;
}

bool SameMode(const DXGI_MODE_DESC1& a, const DXGI_MODE_DESC1& b) {
    return a.Width == b.Width && a.Height == b.Height &&
           static_cast<uint64_t>(a.RefreshRate.Numerator) * b.RefreshRate.Denominator ==
               static_cast<uint64_t>(b.RefreshRate.Numerator) * a.RefreshRate.Denominator;
}

std::string DisplayName(uint32_t index) { return std::string("\\\\.\\DISPLAY") + std::to_string(index + 1); }

DXGI_MODE_DESC1 Mode(uint32_t w, uint32_t h, DXGI_RATIONAL r) {
    DXGI_MODE_DESC1 d;
    d.Width = w;
    d.Height = h;
    d.RefreshRate = r;
    d.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
    return d;
}

// Same aspect ratio within 1 % (the HiDPI presets of a panel round to whole pixels).
bool SameAspect(uint32_t w, uint32_t h, uint32_t pw, uint32_t ph) {
    return std::fabs(double(w) * ph - double(pw) * h) <= 0.01 * double(pw) * h;
}

DxgiOutputInfo ReadDisplay(CGDirectDisplayID id, uint32_t index) {
    DxgiOutputInfo o;
    o.display_id = id;
    o.device_name = DisplayName(index);
    o.monitor = 0x00010001ull + index;
    double backing = 1.0;
    if (CGDisplayModeRef cur = CGDisplayCopyDisplayMode(id)) {
        o.width = static_cast<uint32_t>(CGDisplayModeGetPixelWidth(cur));
        o.height = static_cast<uint32_t>(CGDisplayModeGetPixelHeight(cur));
        o.refresh = Rational(CGDisplayModeGetRefreshRate(cur));
        if (const size_t pts = CGDisplayModeGetWidth(cur)) backing = double(o.width) / double(pts);
        CGDisplayModeRelease(cur);
    }
    o.dpi = static_cast<uint32_t>(std::lround(96.0 * std::max(1.0, backing)));
    // Every pixel mode (kCGDisplayShowDuplicateLowResolutionModes also lists the HiDPI ones) that
    // macOS offers for the desktop; the panel's native one carries kDisplayModeNativeFlag.
    struct Px { uint32_t w, h; DXGI_RATIONAL r; bool native, one_to_one; };
    std::vector<Px> all;
    const void* keys[] = {kCGDisplayShowDuplicateLowResolutionModes};
    const void* values[] = {kCFBooleanTrue};
    CFDictionaryRef opts = CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    if (CFArrayRef list = CGDisplayCopyAllDisplayModes(id, opts)) {
        for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
            auto m = static_cast<CGDisplayModeRef>(const_cast<void*>(CFArrayGetValueAtIndex(list, i)));
            if (!CGDisplayModeIsUsableForDesktopGUI(m)) continue;
            const auto w = static_cast<uint32_t>(CGDisplayModeGetPixelWidth(m));
            const auto h = static_cast<uint32_t>(CGDisplayModeGetPixelHeight(m));
            if (!w || !h) continue;
            all.push_back({w, h, Rational(CGDisplayModeGetRefreshRate(m)),
                           (CGDisplayModeGetIOFlags(m) & kDisplayModeNativeFlag) != 0, CGDisplayModeGetWidth(m) == w});
        }
        CFRelease(list);
    }
    if (opts) CFRelease(opts);
    // The panel: the native-flagged mode, else the largest 1:1 one, else the desktop's mode.
    uint32_t nw = 0, nh = 0;
    for (int pass = 0; pass < 2 && !nw; ++pass)
        for (const Px& p : all)
            if ((pass == 0 ? p.native : p.one_to_one) && uint64_t(p.w) * p.h > uint64_t(nw) * nh) { nw = p.w; nh = p.h; }
    if (nw) { o.width = nw; o.height = nh; }
    const CGRect b = CGDisplayBounds(id);
    const double scale = b.size.width > 0 && o.width ? o.width / b.size.width : 1.0;
    o.left = static_cast<int32_t>(std::lround(b.origin.x * scale));
    o.top = static_cast<int32_t>(std::lround(b.origin.y * scale));
    o.right = o.left + static_cast<int32_t>(o.width);
    o.bottom = o.top + static_cast<int32_t>(o.height);
    const double rot = CGDisplayRotation(id);
    o.rotation = rot == 90.0    ? DXGI_MODE_ROTATION_ROTATE90
                 : rot == 180.0 ? DXGI_MODE_ROTATION_ROTATE180
                 : rot == 270.0 ? DXGI_MODE_ROTATION_ROTATE270
                                : DXGI_MODE_ROTATION_IDENTITY;
    // From the panel down with its aspect; 1920x1080 and 1280x720 on a 16:9 panel.
    if (o.width && o.height) {
        std::vector<DXGI_RATIONAL> rates;
        for (const Px& p : all) {
            if (p.w > o.width || p.h > o.height || !SameAspect(p.w, p.h, o.width, o.height)) continue;
            o.modes.push_back(Mode(p.w, p.h, p.r));
            if (p.w == o.width && p.h == o.height) rates.push_back(p.r);
        }
        o.modes.push_back(Mode(o.width, o.height, o.refresh));   // always listed
        if (rates.empty()) rates.push_back(o.refresh);
        if (SameAspect(16, 9, o.width, o.height))
            for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{1920, 1080}, {1280, 720}})
                if (w <= o.width && h <= o.height)
                    for (const DXGI_RATIONAL& r : rates) o.modes.push_back(Mode(w, h, r));
    }
    std::sort(o.modes.begin(), o.modes.end(), ModeLess);
    o.modes.erase(std::unique(o.modes.begin(), o.modes.end(), SameMode), o.modes.end());
    return o;
}

} // namespace

std::vector<DxgiOutputInfo> EnumerateOutputs() {
    std::vector<DxgiOutputInfo> out;
    CGDirectDisplayID ids[16];
    uint32_t n = 0;
    if (CGGetActiveDisplayList(16, ids, &n) != kCGErrorSuccess) n = 0;
    const CGDirectDisplayID main_id = CGMainDisplayID();
    std::stable_partition(ids, ids + n, [main_id](CGDirectDisplayID d) { return d == main_id; });
    for (uint32_t i = 0; i < n; ++i) {
        DxgiOutputInfo o = ReadDisplay(ids[i], static_cast<uint32_t>(out.size()));
        if (o.width && o.height) out.push_back(std::move(o));
    }
    if (out.empty()) {
        DxgiOutputInfo o;
        o.device_name = DisplayName(0);
        o.monitor = 0x00010001ull;
        o.width = o.right = 1920;
        o.height = o.bottom = 1080;
        o.synthetic = true;
        o.modes.push_back(Mode(1920, 1080, o.refresh));
        out.push_back(std::move(o));
    }
    return out;
}

std::vector<DXGI_MODE_DESC1> OutputModes(const DxgiOutputInfo& o, DXGI_FORMAT format, uint32_t flags) {
    std::vector<DXGI_MODE_DESC1> v;
    if (!ScanoutFormat(format)) return v;
    for (DXGI_MODE_DESC1 m : o.modes) {
        m.Format = format;
        v.push_back(m);
        if (flags & DXGI_ENUM_MODES_SCALING) {
            m.Scaling = DXGI_MODE_SCALING_CENTERED;
            v.push_back(m);
            m.Scaling = DXGI_MODE_SCALING_STRETCHED;
            v.push_back(m);
        }
    }
    return v;
}

namespace {

// DXVK FilterModesByDesc (dxgi_output.cpp:557-640): drop modes that differ in a specified
// property, then keep the closest resolution, then the closest refresh rate.
void FilterModes(std::vector<DXGI_MODE_DESC1>& modes, const DXGI_MODE_DESC1& t) {
    bool scan = false, scaling = false, format = false;
    for (const auto& m : modes) {
        scan |= t.ScanlineOrdering != DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED && t.ScanlineOrdering == m.ScanlineOrdering;
        scaling |= t.Scaling != DXGI_MODE_SCALING_UNSPECIFIED && t.Scaling == m.Scaling;
        format |= t.Format != DXGI_FORMAT_UNKNOWN && t.Format == m.Format;
    }
    modes.erase(std::remove_if(modes.begin(), modes.end(),
                               [&](const DXGI_MODE_DESC1& m) {
                                   return m.Stereo != t.Stereo || (scan && m.ScanlineOrdering != t.ScanlineOrdering) ||
                                          (scaling && m.Scaling != t.Scaling) || (format && m.Format != t.Format);
                               }),
                modes.end());
    auto keep_closest = [&modes](auto diff) {
        long long best = -1;
        for (const auto& m : modes) best = best < 0 ? diff(m) : std::min(best, diff(m));
        modes.erase(std::remove_if(modes.begin(), modes.end(), [&](const DXGI_MODE_DESC1& m) { return diff(m) != best; }),
                    modes.end());
    };
    if (t.Width)
        keep_closest([&t](const DXGI_MODE_DESC1& m) {
            return std::llabs(static_cast<long long>(t.Width) - m.Width) +
                   std::llabs(static_cast<long long>(t.Height) - m.Height);
        });
    if (t.RefreshRate.Numerator && t.RefreshRate.Denominator)
        keep_closest([&t](const DXGI_MODE_DESC1& m) {
            const auto rate = static_cast<long long>(static_cast<uint64_t>(m.RefreshRate.Numerator) *
                                                     t.RefreshRate.Denominator / m.RefreshRate.Denominator);
            return std::llabs(rate - static_cast<long long>(t.RefreshRate.Numerator));
        });
}

} // namespace

HRESULT FindClosestMatchingMode(const DxgiOutputInfo& o, const DXGI_MODE_DESC1& want, bool has_device,
                                DXGI_MODE_DESC1* out) {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    if (want.Format == DXGI_FORMAT_UNKNOWN && !has_device) return DXGI_ERROR_INVALID_CALL;
    if ((want.Width == 0) != (want.Height == 0)) return DXGI_ERROR_INVALID_CALL;
    // Unspecified fields take the current mode's; the desktop runs B8G8R8A8 (the CAMetalLayer's
    // default pixel format).
    DXGI_MODE_DESC1 fallback;
    fallback.Stereo = want.Stereo;
    if (want.ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED)
        fallback.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
    DXGI_FORMAT format = want.Format;
    if (format == DXGI_FORMAT_UNKNOWN) fallback.Format = format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (!want.Width) {
        fallback.Width = o.width;
        fallback.Height = o.height;
    }
    if (!want.RefreshRate.Numerator || !want.RefreshRate.Denominator) fallback.RefreshRate = o.refresh;
    std::vector<DXGI_MODE_DESC1> modes = OutputModes(o, format, DXGI_ENUM_MODES_SCALING);
    if (modes.empty()) return DXGI_ERROR_NOT_FOUND;
    FilterModes(modes, want);
    FilterModes(modes, fallback);
    if (modes.empty()) return DXGI_ERROR_NOT_FOUND;
    *out = modes[0];
    return S_OK;
}

void WaitForVBlank(const DxgiOutputInfo& o) {
    const uint64_t num = o.refresh.Numerator ? o.refresh.Numerator : 60;
    const uint64_t den = o.refresh.Denominator ? o.refresh.Denominator : 1;
    const auto period = std::chrono::nanoseconds(1000000000ull * den / num);
    const auto into = std::chrono::steady_clock::now().time_since_epoch() % period;
    std::this_thread::sleep_for(period - into);
}

// ================================================================================================
// DxgiAdapter
// ================================================================================================

uint32_t AppleGpuDeviceId(const std::string& name) {
    uint32_t h = 2166136261u;   // FNV-1a 32
    for (unsigned char ch : name) {
        h ^= ch;
        h *= 16777619u;
    }
    const uint32_t id = h & 0xFFFFu;
    return id ? id : 1u;
}

DxgiAdapter::DxgiAdapter(const gpu::GpuDevice& device) : name_(device.Name()) {
    Utf8ToUtf16(name_, desc_.Description, sizeof(desc_.Description) / sizeof(desc_.Description[0]));
    desc_.VendorId = kApplePciVendor;
    desc_.DeviceId = AppleGpuDeviceId(name_);
    // Unified memory reported as an integrated GPU (SplitAdapterMemory): dedicated + shared =
    // recommendedMaxWorkingSetSize, never the RAM twice.
    working_set_ = device.RecommendedWorkingSet();
    physical_ = std::max(PhysicalMemory(), working_set_);
    const AdapterMemory mem = SplitAdapterMemory(working_set_, physical_);
    desc_.DedicatedVideoMemory = mem.dedicated_video;
    desc_.DedicatedSystemMemory = mem.dedicated_system;
    desc_.SharedSystemMemory = mem.shared_system;
    desc_.AdapterLuid = kAdapterLuid;
    desc_.Flags = DXGI_ADAPTER_FLAG_NONE;
}

HRESULT DxgiAdapter::QueryVideoMemoryInfo(uint32_t node, uint32_t group, DXGI_QUERY_VIDEO_MEMORY_INFO* out) const {
    if (node > 0 || !out) return E_INVALIDARG;
    if (group != DXGI_MEMORY_SEGMENT_GROUP_LOCAL && group != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL) return E_INVALIDARG;
    *out = DXGI_QUERY_VIDEO_MEMORY_INFO{};
    if (group == DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL) return S_OK;   // UMA: no non-local segment
    // PROVISIONAL (vram-analisis.md §6), recomputed on every call.
    out->CurrentUsage = MetalCurrentAllocatedSize();
    out->Budget = LocalVideoMemoryBudget(physical_, working_set_, desc_.DedicatedVideoMemory, out->CurrentUsage,
                                         ProcessPhysFootprint());
    out->AvailableForReservation = out->Budget;
    out->CurrentReservation = reservation_[group];
    return S_OK;
}

HRESULT DxgiAdapter::SetVideoMemoryReservation(uint32_t node, uint32_t group, uint64_t reservation) {
    DXGI_QUERY_VIDEO_MEMORY_INFO info;
    const HRESULT hr = QueryVideoMemoryInfo(node, group, &info);
    if (hr != S_OK) return hr;
    if (reservation > info.AvailableForReservation) return DXGI_ERROR_INVALID_CALL;
    reservation_[group] = reservation;
    return S_OK;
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

DxgiSwapChain::~DxgiSwapChain() {
    dumper_.reset();   // flushes: captures in flight still reference the device, not the buffers
    DestroyBuffers();
}

void DxgiSwapChain::EnableDump(PresentDumpConfig config) {
    dumper_.reset();
    if (config.Enabled()) dumper_ = std::make_unique<PresentDumper>(device_, std::move(config));
}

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

namespace {

// Dev console counters, at most once per second from the presenting thread (never per draw). Same
// numbers DXGI gives the game: DedicatedVideoMemory and QueryVideoMemoryInfo's LOCAL Budget/Usage.
void PublishGpuCounters(gpu::GpuDevice& device, uint64_t presents) {
    static std::chrono::steady_clock::time_point last;
    if (!devconsole::CountersDue(last)) return;
    // GPU time of a frame, averaged since the last sample: against the frame time it says whether the GPU or the CPU is the limit.
    static double gpu_ms = 0.0;
    static uint64_t counted = 0;
    const double total = device.GetFeedback().gpu_ms_total;
    if (counted && presents > counted) devconsole::PublishCounter("gpu.frame.ms", (total - gpu_ms) / double(presents - counted));
    gpu_ms = total;
    counted = presents;
    const uint64_t ws = device.RecommendedWorkingSet();
    const uint64_t physical = std::max(PhysicalMemory(), ws);
    const uint64_t dedicated = SplitAdapterMemory(ws, physical).dedicated_video;
    const uint64_t used = MetalCurrentAllocatedSize();
    const uint64_t budget = LocalVideoMemoryBudget(physical, ws, dedicated, used, ProcessPhysFootprint());
    devconsole::PublishGpuMemory(used, budget, dedicated);
    devconsole::PublishTimeCounters();   // file.*, pipeline.compile.*, upload.texture.* (accumulated ms)
    gpu::GpuCompiler& c = device.Compiler();
    const size_t built = c.PrecompiledCount(), hits = c.ArchiveHitCount();
    devconsole::PublishCounter("pipeline.cache.hits", static_cast<double>(hits));
    devconsole::PublishCounter("pipeline.cache.misses", static_cast<double>(built > hits ? built - hits : 0));
    devconsole::PublishCounter("pipeline.compile.inflight", static_cast<double>(c.CompilesInFlight()));
}

}  // namespace

HRESULT DxgiSwapChain::Present(uint32_t sync_interval, uint32_t flags, gpu::GpuCommandList* list) {
    if (device_.Lost()) return DXGI_ERROR_DEVICE_REMOVED;
    if (sync_interval > 4) return DXGI_ERROR_INVALID_CALL;
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) &&
        (sync_interval != 0 || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)))
        return DXGI_ERROR_INVALID_CALL;
    if (flags & DXGI_PRESENT_TEST) return S_OK;   // occlusion probe: nothing is presented

    // Back buffer dump (off: one pointer test). The copy goes into the list that carries the frame.
    const bool dump = dumper_ && (dumper_->Poll(), dumper_->Wants(present_count_ + 1));
    if (presenter_ || dump) {
        if (presenter_) presenter_->SetInterval(sync_interval);
        gpu::GpuTexture* src = buffers_[index_];
        gpu::GpuCommandList* own = list ? nullptr : device_.BeginCommandList();
        gpu::GpuCommandList* target = list ? list : own;
        if (!target) return E_FAIL;
        if (dump) dumper_->Capture(target, src, present_count_ + 1);
        if (presenter_ && !presenter_->Present(target, src, ToGpuScale(desc_.Scaling))) ++dropped_frames_;
        if (own) last_present_timeline_ = device_.Submit(own);
    }
    // Flip model: the next back buffer is current even when the frame was dropped.
    index_ = (index_ + 1) % desc_.BufferCount;
    ++present_count_;
    devconsole::PublishFrame();   // no per-frame draw count at this level
    PublishGpuCounters(device_, present_count_);
    d3d12::trace::OnPresent(device_);   // off: one test (MACKY_D3D12_TRACE)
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
    static const PresentDumpConfig dump_env = PresentDumpConfig::FromEnv();
    if (dump_env.Enabled()) sc->EnableDump(dump_env);
    *out = std::move(sc);
    return S_OK;
}

} // namespace macky::dxgi
