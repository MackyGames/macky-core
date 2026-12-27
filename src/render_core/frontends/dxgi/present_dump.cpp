#include "macky/dxgi/present_dump.hpp"

#include "macky/d3d9_softraster.hpp"
#include "../d3d12/d3d12_frame_trace.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unordered_map>

namespace macky::dxgi {

namespace {

uint32_t BytesPerTexel(gpu::GpuFormat f) {
    switch (f) {
        case gpu::GpuFormat::BGRA8: case gpu::GpuFormat::BGRA8_sRGB: case gpu::GpuFormat::RGBA8:
        case gpu::GpuFormat::RGBA8_sRGB: case gpu::GpuFormat::BGR10A2Unorm: case gpu::GpuFormat::RGB10A2Unorm:
        case gpu::GpuFormat::RG11B10Float: return 4;
        case gpu::GpuFormat::RGBA16Float: case gpu::GpuFormat::RGBA16Unorm: return 8;
        case gpu::GpuFormat::RGBA32Float: return 16;
        default: return 0;
    }
}

float HalfToFloat(uint16_t h) {
    const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(m | 0x400u), static_cast<int>(e) - 25);
    return s ? -v : v;
}

// Unsigned 11/10-bit float (no sign): 5-bit exponent, `mbits` mantissa.
float SmallFloat(uint32_t v, uint32_t mbits) {
    const uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1u);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mbits));
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(static_cast<float>(m | (1u << mbits)), static_cast<int>(e) - 15 - static_cast<int>(mbits));
}

uint32_t LinearToSrgb8(float x) {
    if (!(x > 0.0f)) return 0;   // NaN and negatives (scRGB below gamut) -> 0
    if (x >= 1.0f) return 255;
    const float s = x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
    return static_cast<uint32_t>(s * 255.0f + 0.5f);
}

uint32_t Unorm8(float x) {
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return static_cast<uint32_t>(x * 255.0f + 0.5f);
}

uint32_t Pack(uint32_t a, uint32_t r, uint32_t g, uint32_t b) { return (a << 24) | (r << 16) | (g << 8) | b; }
uint32_t Ten(uint32_t v) { return (v * 255u + 511u) / 1023u; }

bool MakeDirs(const std::string& dir) {
    std::string cur;
    for (size_t i = 0; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == '/') {
            if (!cur.empty()) mkdir(cur.c_str(), 0755);
        }
        if (i < dir.size()) cur.push_back(dir[i]);
    }
    struct stat st{};
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

bool PresentDumpConfig::Wants(uint64_t present) const {
    if (!Enabled() || present == 0) return false;
    if (every && present % every == 0) return true;
    return std::binary_search(list.begin(), list.end(), present);
}

PresentDumpConfig PresentDumpConfig::FromEnv() {
    PresentDumpConfig c;
    const char* dir = std::getenv("MACKY_DUMP_PRESENT_DIR");
    if (!dir || !*dir) return c;
    c.dir = dir;
    if (const char* e = std::getenv("MACKY_DUMP_PRESENT_EVERY")) c.every = std::strtoull(e, nullptr, 10);
    if (const char* l = std::getenv("MACKY_DUMP_PRESENT_LIST")) {
        for (const char* p = l; *p;) {
            char* end = nullptr;
            const uint64_t n = std::strtoull(p, &end, 10);
            if (end == p) { ++p; continue; }
            if (n) c.list.push_back(n);
            p = end;
        }
        std::sort(c.list.begin(), c.list.end());
    }
    if (const char* f = std::getenv("MACKY_DUMP_PRESENT_FLASH")) c.flash = *f && *f != '0';
    if (!c.every && c.list.empty() && !c.flash) c.every = 100;
    return c;
}

bool ConvertToArgb(gpu::GpuFormat f, const uint8_t* src, size_t pitch, uint32_t w, uint32_t h,
                   std::vector<uint32_t>* out) {
    if (!src || !out || !BytesPerTexel(f)) return false;
    out->resize(static_cast<size_t>(w) * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = src + y * pitch;
        uint32_t* dst = out->data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v32 = 0;
            if (BytesPerTexel(f) == 4) std::memcpy(&v32, row + x * 4, 4);
            switch (f) {
                case gpu::GpuFormat::BGRA8: case gpu::GpuFormat::BGRA8_sRGB:
                    dst[x] = v32;   // bytes B G R A = 0xAARRGGBB little-endian
                    break;
                case gpu::GpuFormat::RGBA8: case gpu::GpuFormat::RGBA8_sRGB:
                    dst[x] = (v32 & 0xFF00FF00u) | ((v32 & 0xFFu) << 16) | ((v32 >> 16) & 0xFFu);
                    break;
                case gpu::GpuFormat::RGB10A2Unorm:   // R in the low bits (DXGI R10G10B10A2_UNORM)
                    dst[x] = Pack((v32 >> 30) * 85u, Ten(v32 & 0x3FFu), Ten((v32 >> 10) & 0x3FFu),
                                  Ten((v32 >> 20) & 0x3FFu));
                    break;
                case gpu::GpuFormat::BGR10A2Unorm:   // B in the low bits
                    dst[x] = Pack((v32 >> 30) * 85u, Ten((v32 >> 20) & 0x3FFu), Ten((v32 >> 10) & 0x3FFu),
                                  Ten(v32 & 0x3FFu));
                    break;
                case gpu::GpuFormat::RG11B10Float:
                    dst[x] = Pack(255u, LinearToSrgb8(SmallFloat(v32 & 0x7FFu, 6)),
                                  LinearToSrgb8(SmallFloat((v32 >> 11) & 0x7FFu, 6)),
                                  LinearToSrgb8(SmallFloat((v32 >> 22) & 0x3FFu, 5)));
                    break;
                case gpu::GpuFormat::RGBA16Float: {
                    uint16_t c[4];
                    std::memcpy(c, row + x * 8, 8);
                    dst[x] = Pack(Unorm8(HalfToFloat(c[3])), LinearToSrgb8(HalfToFloat(c[0])),
                                  LinearToSrgb8(HalfToFloat(c[1])), LinearToSrgb8(HalfToFloat(c[2])));
                    break;
                }
                case gpu::GpuFormat::RGBA16Unorm: {
                    uint16_t c[4];
                    std::memcpy(c, row + x * 8, 8);
                    dst[x] = Pack(c[3] >> 8, c[0] >> 8, c[1] >> 8, c[2] >> 8);
                    break;
                }
                case gpu::GpuFormat::RGBA32Float: {
                    float c[4];
                    std::memcpy(c, row + x * 16, 16);
                    dst[x] = Pack(Unorm8(c[3]), LinearToSrgb8(c[0]), LinearToSrgb8(c[1]), LinearToSrgb8(c[2]));
                    break;
                }
                default: return false;
            }
        }
    }
    return true;
}

bool FlashDetector::Check(const std::vector<uint32_t>& samples, std::string* why) {
    if (samples.empty()) return false;
    double sum[3] = {};
    std::unordered_map<uint32_t, size_t> hist;   // 3 bits per channel
    size_t top = 0;
    uint32_t top_colour = 0;
    for (uint32_t px : samples) {
        const uint32_t c[3] = {(px >> 16) & 255u, (px >> 8) & 255u, px & 255u};
        for (int i = 0; i < 3; ++i) sum[i] += c[i];
        const size_t n = ++hist[(c[0] >> 5) << 6 | (c[1] >> 5) << 3 | c[2] >> 5];
        if (n > top) { top = n; top_colour = px & 0xFFFFFFu; }
    }
    float mean[3], jump = 0.0f;
    for (int i = 0; i < 3; ++i) {
        mean[i] = static_cast<float>(sum[i] / static_cast<double>(samples.size()));
        if (has_last_) jump = std::max(jump, std::fabs(mean[i] - last_[i]));
        last_[i] = mean[i];
    }
    const double share = static_cast<double>(top) / static_cast<double>(samples.size());
    const bool dark = std::max({(top_colour >> 16) & 255u, (top_colour >> 8) & 255u, top_colour & 255u}) < 32u;
    const bool flat = share > 0.7 && !dark;
    const bool hit = has_last_ && ((flat && !last_flat_) || jump > 25.0f);
    has_last_ = true;
    last_flat_ = flat;
    if (hit && why) {
        char b[128];
        std::snprintf(b, sizeof(b), "one colour %.0f%% (#%06x), mean %.0f %.0f %.0f, jump %.0f", share * 100.0,
                      top_colour, mean[0], mean[1], mean[2], jump);
        *why = b;
    }
    return hit;
}

PresentDumper::PresentDumper(gpu::GpuDevice& device, PresentDumpConfig config)
    : device_(device), config_(std::move(config)) {
    if (!config_.dir.empty() && !MakeDirs(config_.dir))
        std::fprintf(stderr, "[dxgi] present dump: cannot create %s\n", config_.dir.c_str());
    writer_ = std::thread([this] { WriterLoop(); });
}

PresentDumper::~PresentDumper() {
    Flush();
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (writer_.joinable()) writer_.join();
}

void PresentDumper::Capture(gpu::GpuCommandList* list, gpu::GpuTexture* tex, uint64_t present) {
    if (!list || !tex) return;
    const gpu::GpuFormat f = tex->desc.format;
    const uint32_t bpt = BytesPerTexel(f);
    if (!bpt) {
        std::fprintf(stderr, "[dxgi] present dump #%llu: format %u has no conversion\n",
                     static_cast<unsigned long long>(present), static_cast<unsigned>(f));
        return;
    }
    if (pending_.size() >= 8) return;   // the GPU is far behind: skip rather than pile up staging
    Pending p;
    p.present = present;
    p.format = f;
    p.w = tex->desc.width;
    p.h = tex->desc.height;
    p.pitch = (p.w * bpt + 255u) & ~255u;
    p.staging = device_.CreateBuffer(static_cast<size_t>(p.pitch) * p.h, true);
    if (!p.staging || !p.staging->cpu) return;
    gpu::GpuTextureRegion r;
    r.w = p.w;
    r.h = p.h;
    list->Barrier(gpu::kStageFragment | gpu::kStageCompute | gpu::kStageBlit, gpu::kStageBlit);   // after the frame's draws
    list->CopyTextureToBuffer(tex, r, p.staging->gpu_address, p.pitch, 0);
    pending_.push_back(p);
}

bool PresentDumper::Flash(const Pending& p) {
    constexpr uint32_t kCols = 64, kRows = 40;
    const uint32_t bpt = BytesPerTexel(p.format);
    const auto* src = static_cast<const uint8_t*>(p.staging->cpu);
    std::vector<uint8_t> grid(static_cast<size_t>(kCols) * kRows * bpt);
    for (uint32_t y = 0; y < kRows; ++y)
        for (uint32_t x = 0; x < kCols; ++x)
            std::memcpy(&grid[(static_cast<size_t>(y) * kCols + x) * bpt],
                        src + static_cast<size_t>(p.pitch) * ((2 * y + 1) * p.h / (2 * kRows)) +
                            static_cast<size_t>(bpt) * ((2 * x + 1) * p.w / (2 * kCols)), bpt);
    std::vector<uint32_t> argb;
    std::string why;
    if (!ConvertToArgb(p.format, grid.data(), static_cast<size_t>(kCols) * bpt, kCols, kRows, &argb) ||
        !flash_.Check(argb, &why))
        return false;
    std::fprintf(stderr, "[dxgi] flash at present #%llu: %s\n", static_cast<unsigned long long>(p.present), why.c_str());
    if (d3d12::trace::HistoryOn()) d3d12::trace::DumpHistory(device_, p.present);
    return true;
}

void PresentDumper::Hand(Pending& p) {
    if (config_.flash && !Flash(p) && !config_.Wants(p.present)) {
        device_.Destroy(p.staging);
        p.staging = nullptr;
        return;
    }
    Job j;
    j.present = p.present;
    j.format = p.format;
    j.w = p.w;
    j.h = p.h;
    j.pitch = p.pitch;
    const auto* src = static_cast<const uint8_t*>(p.staging->cpu);
    j.bytes.assign(src, src + static_cast<size_t>(p.pitch) * p.h);
    device_.Destroy(p.staging);
    p.staging = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        jobs_.push_back(std::move(j));
    }
    cv_.notify_all();
}

void PresentDumper::Poll() {
    if (pending_.empty()) return;
    const gpu::GpuTimeline submitted = device_.SubmittedValue(), done = device_.CompletedValue();
    for (Pending& p : pending_)
        if (!p.t) p.t = submitted;   // the list that carried the copy went out before this Poll
    while (!pending_.empty() && pending_.front().t <= done) {
        Hand(pending_.front());
        pending_.pop_front();
    }
}

void PresentDumper::Flush() {
    for (Pending& p : pending_) {
        if (!p.t) p.t = device_.SubmittedValue();
        device_.Wait(p.t);
    }
    Poll();
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [this] { return jobs_.empty() && !busy_; });
}

uint64_t PresentDumper::Written() const {
    std::lock_guard<std::mutex> lk(mu_);
    return written_;
}

void PresentDumper::WriterLoop() {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            j = std::move(jobs_.front());
            jobs_.pop_front();
            busy_ = true;
        }
        std::vector<uint32_t> argb;
        if (ConvertToArgb(j.format, j.bytes.data(), j.pitch, j.w, j.h, &argb)) {
            size_t lit = 0;
            for (uint32_t px : argb) lit += (px & 0x00FFFFFFu) != 0;
            bool ok = true;
            std::string path;
            if (!config_.dir.empty()) {
                char name[48];
                std::snprintf(name, sizeof(name), "/present_%06llu.png", static_cast<unsigned long long>(j.present));
                path = config_.dir + name;
                ok = softraster::WritePng(path, j.w, j.h, argb.data());
            }
            if (config_.sink) config_.sink(j.present, j.w, j.h, argb.data());
            std::fprintf(stderr, "[dxgi] present dump #%llu %ux%u fmt %u non-black %.1f%% -> %s\n",
                         static_cast<unsigned long long>(j.present), j.w, j.h, static_cast<unsigned>(j.format),
                         argb.empty() ? 0.0 : 100.0 * static_cast<double>(lit) / static_cast<double>(argb.size()),
                         ok ? (path.empty() ? "(sink)" : path.c_str()) : "WRITE FAILED");
        }
        std::lock_guard<std::mutex> lk(mu_);
        busy_ = false;
        ++written_;
        cv_.notify_all();
    }
}

} // namespace macky::dxgi
