// WASAPI shared-mode rendering and the MMDevice API over CoreAudio (see the header).

#include "macky/x64_recomp/x64_shims_wasapi.hpp"

#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_iphlpapi.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace macky {

namespace wasapi {
namespace {

using com::Guid;
using com::kEInvalidArg;
using com::kEPointer;
using com::kSFalse;
using com::kSOk;
using E = X64HybridExecutor;
using R = X64CpuState;

constexpr uint32_t kPeriodUs = 10000, kMinPeriodUs = 3000; // the audio engine's shared period on Windows: 10 ms
constexpr uint32_t kRender = 0, kCapture = 1, kAll = 2;
constexpr uint32_t kStateActive = 1, kStateNotPresent = 4;

uint64_t NowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

template <class T> void AddTo(std::atomic<T>& a, T v) { a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed); }

// ---- what the device callback sees ---------------------------------------------------------------------------

// Written by one device callback at a time in practice (one stream); relaxed read-modify-write is enough for statistics.
struct Meter {
    std::atomic<uint64_t> late_n{0}, late_ns[1024] = {}; // when the last underruns happened
    std::atomic<uint64_t> callbacks{0}, frames_out{0}, underruns{0}, missing{0}, samples{0};
    std::atomic<double> sum_sq{0};
    std::atomic<float> peak{0};
};

// MACKY_AUDIO_WAV: the samples handed to the device, through a lock-free ring to a writer thread.
class WavTap {
public:
    WavTap(std::string path, uint32_t rate, uint32_t channels)
        : channels_(channels), ring_(size_t{rate} * channels * 4), file_(std::fopen(path.c_str(), "wb")) {
        if (!file_) return;
        uint8_t h[58] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 18};
        const uint16_t tag = 3, ch = static_cast<uint16_t>(channels), align = static_cast<uint16_t>(4 * channels), bits = 32;
        const uint32_t bps = rate * align, fact = 4;
        std::memcpy(h + 20, &tag, 2); std::memcpy(h + 22, &ch, 2); std::memcpy(h + 24, &rate, 4);
        std::memcpy(h + 28, &bps, 4); std::memcpy(h + 32, &align, 2); std::memcpy(h + 34, &bits, 2);
        std::memcpy(h + 38, "fact", 4); std::memcpy(h + 42, &fact, 4);
        std::memcpy(h + 50, "data", 4);
        std::fwrite(h, 1, sizeof h, file_);
        thread_ = std::thread([this] {
            while (!stop_.load()) { usleep(50000); Drain(); }
            Drain();
        });
    }
    ~WavTap() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        if (file_) std::fclose(file_);
    }
    void Push(const float* s, size_t n) { // device thread
        const uint64_t w = w_.load(std::memory_order_relaxed);
        if (!file_ || ring_.size() - (w - r_.load(std::memory_order_acquire)) < n) return;
        for (size_t i = 0; i < n; ++i) ring_[(w + i) % ring_.size()] = s[i];
        w_.store(w + n, std::memory_order_release);
    }

private:
    void Drain() {
        const uint64_t w = w_.load(std::memory_order_acquire);
        uint64_t r = r_.load(std::memory_order_relaxed);
        if (r == w) return;
        while (r < w) {
            const size_t at = r % ring_.size(), n = std::min<uint64_t>(w - r, ring_.size() - at);
            std::fwrite(&ring_[at], 4, n, file_);
            r += n;
        }
        r_.store(r, std::memory_order_release);
        const uint32_t data = static_cast<uint32_t>(r * 4), riff = data + 50, frames = static_cast<uint32_t>(r / channels_);
        // The header follows the data so that a run that is killed still leaves a valid file.
        std::fseek(file_, 4, SEEK_SET); std::fwrite(&riff, 4, 1, file_);
        std::fseek(file_, 46, SEEK_SET); std::fwrite(&frames, 4, 1, file_);
        std::fseek(file_, 54, SEEK_SET); std::fwrite(&data, 4, 1, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
    }
    uint32_t channels_;
    std::vector<float> ring_;
    std::atomic<uint64_t> w_{0}, r_{0};
    std::FILE* file_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// The endpoint buffer: one producer (the guest, holding the token), one consumer (the device callback).
struct Pipe {
    uint32_t channels = 2, frames = 0; // capacity = the size GetBufferSize reports
    std::vector<float> ring;
    std::atomic<uint64_t> written{0}, read{0};
    std::atomic<uint64_t> position{0};     // frames the device consumed (IAudioClock)
    std::atomic<bool> due{false};          // the event is to be raised
    std::atomic<uint64_t> due_ns{0};
    std::atomic<float> gain{1.0f};
    std::shared_ptr<std::atomic<bool>> any_due; // some pipe has `due` set: what the wait poller tests first
    std::shared_ptr<Meter> meter;
    std::shared_ptr<WavTap> tap;

    uint32_t Padding() const { return static_cast<uint32_t>(written.load(std::memory_order_acquire) - read.load(std::memory_order_acquire)); }

    void Pull(float* out, uint32_t want) { // device thread
        const uint64_t w = written.load(std::memory_order_acquire), r = read.load(std::memory_order_relaxed);
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(w - r, want));
        const float g = gain.load(std::memory_order_relaxed);
        float peak = meter->peak.load(std::memory_order_relaxed);
        double sq = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const float* s = &ring[((r + i) % frames) * channels];
            for (uint32_t c = 0; c < channels; ++c) {
                const float v = s[c] * g;
                out[size_t{i} * channels + c] = v;
                peak = std::max(peak, std::fabs(v));
                sq += double{v} * v;
            }
        }
        std::memset(out + size_t{n} * channels, 0, size_t{want - n} * channels * 4);
        read.store(r + n, std::memory_order_release);
        AddTo<uint64_t>(position, n);
        AddTo<uint64_t>(meter->callbacks, 1);
        AddTo<uint64_t>(meter->frames_out, want);
        AddTo<uint64_t>(meter->samples, uint64_t{want} * channels);
        AddTo(meter->sum_sq, sq);
        meter->peak.store(peak, std::memory_order_relaxed);
        if (n < want && w != 0) {
            AddTo<uint64_t>(meter->underruns, 1);
            AddTo<uint64_t>(meter->missing, want - n);
            const uint64_t k = meter->late_n.load(std::memory_order_relaxed);
            meter->late_ns[k % std::size(meter->late_ns)].store(NowNs(), std::memory_order_relaxed);
            meter->late_n.store(k + 1, std::memory_order_release);
        }
        if (tap) tap->Push(out, size_t{want} * channels);
        due_ns.store(NowNs(), std::memory_order_relaxed);
        due.store(true, std::memory_order_release);
        any_due->store(true, std::memory_order_release);
    }
};

// ---- formats -------------------------------------------------------------------------------------------------

struct Format {
    enum Kind { Pcm, Float } kind = Float;
    uint32_t channels = 0, rate = 0, bits = 0, align = 0, mask = 0;
};

uint32_t DefaultMask(uint32_t ch) {
    switch (ch) {
        case 1: return 0x4;     // FC
        case 2: return 0x3;     // FL FR
        case 4: return 0x33;    // quad
        case 6: return 0x3F;    // 5.1
        case 8: return 0x63F;   // 7.1 surround
        default: return 0;
    }
}

constexpr uint8_t kSubFormatTail[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

// WAVEFORMATEX / WAVEFORMATEXTENSIBLE at `va`. False: unreadable (`hr` E_POINTER) or not a format this engine takes.
bool ReadFormat(E& e, uint64_t va, Format& f, uint32_t& hr) {
    uint8_t b[40] = {};
    hr = kEPointer;
    if (!va || !e.ReadMem(va, b, 18)) return false;
    auto u16 = [&](int o) { uint16_t v; std::memcpy(&v, b + o, 2); return v; };
    auto u32 = [&](int o) { uint32_t v; std::memcpy(&v, b + o, 4); return v; };
    uint32_t tag = u16(0);
    f.channels = u16(2); f.rate = u32(4); f.align = u16(12); f.bits = u16(14);
    if (tag == 0xFFFE) {
        if (u16(16) < 22) { hr = kEInvalidArg; return false; }
        if (!e.ReadMem(va, b, 40)) return false;
        f.mask = u32(20);
        tag = u16(24);
        if (std::memcmp(b + 26, kSubFormatTail, 14) != 0) { hr = kUnsupportedFormat; return false; }
    }
    hr = kUnsupportedFormat;
    if (tag == 1) f.kind = Format::Pcm;
    else if (tag == 3) f.kind = Format::Float;
    else return false;
    const bool bits_ok = f.kind == Format::Float ? f.bits == 32 : (f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32);
    if (!bits_ok || f.channels == 0 || f.channels > 32 || f.rate == 0 || f.align != f.channels * f.bits / 8) return false;
    hr = kSOk;
    return true;
}

float Sample(const uint8_t* p, const Format& f) {
    if (f.kind == Format::Float) { float v; std::memcpy(&v, p, 4); return v; }
    switch (f.bits) {
        case 8: return (static_cast<int>(*p) - 128) / 128.0f;
        case 16: { int16_t v; std::memcpy(&v, p, 2); return v / 32768.0f; }
        case 24: { const int32_t v = static_cast<int32_t>((uint32_t{p[0]} << 8) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 24)); return static_cast<float>(v / 2147483648.0); }
        default: { int32_t v; std::memcpy(&v, p, 4); return static_cast<float>(v / 2147483648.0); }
    }
}

// ---- interfaces ----------------------------------------------------------------------------------------------

enum Iface { IEnumerator, ICollection, IDevice, IEndpoint, IStore, IClient, IRender, IClock, IVolume, kIfaces };

Guid G(const char16_t* s) { Guid g{}; com::ParseGuid(s, g); return g; }
const Guid& IidUnknown() { static const Guid g = G(u"{00000000-0000-0000-C000-000000000046}"); return g; }
const Guid& IidClient2() { static const Guid g = G(u"{726778CD-F60A-4EDA-82DE-E47610CD78AA}"); return g; }
const Guid& Iid(Iface i) {
    static const Guid t[kIfaces] = {
        G(u"{A95664D2-9614-4F35-A746-DE8DB63617E6}"), G(u"{0BD7A1BE-7A1A-44DB-8397-CC5392387B5E}"),
        G(u"{D666063F-1587-4E43-81F1-B948E807363F}"), G(u"{1BE09788-6894-4089-8586-9A2A6C265AC5}"),
        G(u"{886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99}"), G(u"{1CB9AD4C-DBFA-4C32-B178-C2F568A703B2}"),
        G(u"{F294ACFC-3146-4483-A7BF-ADDCA7C260E2}"), G(u"{CD63314F-3FBA-4A1B-812C-EF96358728E7}"),
        G(u"{87CE5498-68D6-44E5-9215-6DA47EF883D8}")};
    return t[i];
}

// An endpoint as the guest knows it.
struct Endpoint {
    host_audio::Device dev;
    std::string guid; // "{8-4-4-4-12}"
    std::string Id() const { return "{0.0.0.00000000}." + guid; }
    uint32_t channels = 2; // of its mix format (host_audio::OfferedChannels)
};

struct Com {
    explicit Com(Iface p) : primary(p) {}
    virtual ~Com() = default;
    const Iface primary;
    uint32_t refs = 1; // one count for every interface of the object
    uint64_t va[kIfaces] = {};
};
struct Enumerator : Com { Enumerator() : Com(IEnumerator) {} };
struct Collection : Com { Collection() : Com(ICollection) {} std::vector<Endpoint> items; };
struct DeviceObj : Com { DeviceObj() : Com(IDevice) {} Endpoint ep; };
struct Store : Com { Store() : Com(IStore) {} Endpoint ep; };
struct Client : Com {
    Client() : Com(IClient) {}
    ~Client() override { stream.reset(); } // the callback ends before the pipe it reads
    Endpoint ep;
    bool initialized = false, started = false, lost = false;
    uint32_t flags = 0;
    Format fmt;
    uint64_t event = 0;
    std::shared_ptr<Pipe> pipe;
    std::unique_ptr<host_audio::Stream> stream;
    uint64_t block_va = 0;   // guest memory GetBuffer hands out
    uint32_t pending = 0;    // frames of the open GetBuffer (0: none)
    float volume = 1.0f;
    bool mute = false;
    std::vector<uint8_t> bytes; // scratch of ReleaseBuffer
    // Mixer timing.
    bool woke = false;
    uint64_t start_ns = 0, start_wait = 0, start_steps = 0;
    uint32_t mixer_tid = 0;
};

struct Notification {
    enum Kind { StateChanged, Added, Removed, DefaultChanged } kind;
    std::string id; // empty: no device (NULL)
    uint32_t state = 0;
};

constexpr const char* kNotifyWorker = "MackyAudioNotifyWorker";

double Pick(std::vector<uint32_t>& v, double q) {
    if (v.empty()) return 0;
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<long>(i), v.end());
    return v[i];
}

class ModuleImpl final : public Module, public std::enable_shared_from_this<ModuleImpl> {
public:
    explicit ModuleImpl(X64WasapiOptions o) : opts_(std::move(o)), meter_(std::make_shared<Meter>()) {
        spatial_ = host_audio::SpatialModeFromEnv();
        if (const char* s = std::getenv("MACKY_AUDIO_STATS")) stats_every_s_ = std::atof(s);
    }
    ~ModuleImpl() override {
        if (out_) out_->SetListener({});
        objs_.clear();
    }
    void Register(E& ex, com::Registry& registry);

    Stats GetStats() const override {
        Stats s;
        s.callbacks = meter_->callbacks; s.frames_out = meter_->frames_out; s.underruns = meter_->underruns; s.missing_frames = meter_->missing;
        s.peak = meter_->peak;
        s.spatial_frames = bed_stats_->spatial_frames; s.convert_max_us = static_cast<double>(bed_stats_->max_us);
        const uint64_t n = meter_->samples;
        s.rms = n ? std::sqrt(meter_->sum_sq / static_cast<double>(n)) : 0;
        s.frames_in = frames_in_; s.blocks = blocks_; s.deadline_us = deadline_us_;
        auto dist = [](std::vector<uint32_t> v) { return Stats::Dist{Pick(v, 0.5), Pick(v, 0.99), Pick(v, 1.0)}; };
        s.wake = dist(wake_us_); s.block = dist(block_us_); s.token = dist(token_us_); s.run = dist(run_us_); s.steps = dist(steps_);
        return s;
    }
    void ResetStats() override {
        meter_->callbacks = meter_->frames_out = meter_->underruns = meter_->missing = meter_->samples = 0;
        meter_->sum_sq = 0; meter_->peak = 0;
        bed_stats_->spatial_frames = 0; bed_stats_->max_us = 0;
        frames_in_ = blocks_ = 0;
        for (auto* v : {&wake_us_, &block_us_, &token_us_, &run_us_, &steps_}) v->clear();
    }

private:
    using Method = uint32_t (ModuleImpl::*)(E&, X64CpuState&, Com&);
    struct MethodDef { const char* name; Method fn; };
    struct IfaceDef { const char* name; std::vector<MethodDef> methods; };
    static const IfaceDef& Def(Iface i);

    host_audio::Output& Out() {
        if (!out_) {
            out_ = opts_.output ? opts_.output : host_audio::CreateCoreAudioOutput();
            known_ = out_->Devices();
            known_default_ = UidOf(known_, out_->DefaultDevice());
            out_->SetListener([weak = weak_from_this()] { // host thread
                if (auto m = weak.lock()) m->changed_.store(true, std::memory_order_release);
            });
        }
        return *out_;
    }
    static std::string UidOf(const std::vector<host_audio::Device>& l, uint32_t id) {
        for (const auto& d : l) if (d.id == id) return d.uid;
        return {};
    }
    std::string GuidOf(const std::string& uid) {
        if (!salt_) salt_ = opts_.salt ? *opts_.salt : X64IdentitySalt();
        std::string in(salt_->begin(), salt_->end());
        in += "audio-endpoint:" + uid;
        uint8_t d[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(in.data(), static_cast<CC_LONG>(in.size()), d);
        Guid g;
        std::memcpy(g.data(), d, 16);
        g[7] = static_cast<uint8_t>((g[7] & 0x0F) | 0x40);
        g[8] = static_cast<uint8_t>((g[8] & 0x3F) | 0x80);
        const auto s = com::FormatGuid(g);
        std::string a(s.begin(), s.end());
        for (char& c : a) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); // MMDevice ids are lower case
        return a;
    }
    std::vector<Endpoint> Endpoints() {
        std::vector<Endpoint> v;
        for (auto& d : Out().Devices()) {
            Endpoint ep;
            ep.guid = GuidOf(d.uid);
            ep.channels = host_audio::OfferedChannels(d, spatial_);
            ep.dev = std::move(d);
            v.push_back(std::move(ep));
        }
        return v;
    }

    // ---- guest objects
    uint64_t Pointer(E& e, const std::shared_ptr<Com>& c, Iface i) {
        if (c->va[i]) return c->va[i];
        if (!vtables_[i]) {
            const IfaceDef& d = Def(i);
            const uint64_t vt = e.HeapAlloc(8 * d.methods.size(), true);
            if (!vt) return 0;
            for (size_t k = 0; k < d.methods.size(); ++k)
                e.WriteU64(vt + 8 * k, e.AddImportTrampoline("mmdevapi.dll", std::string(d.name) + "::" + d.methods[k].name));
            vtables_[i] = vt;
        }
        const uint64_t p = e.HeapAlloc(16, true);
        if (!p) return 0;
        e.WriteU64(p, vtables_[i]);
        c->va[i] = p;
        objs_[p] = c;
        return p;
    }
    uint32_t Give(E& e, std::shared_ptr<Com> c, uint64_t out) { // a new object (its first reference) to *out
        const uint64_t p = Pointer(e, c, c->primary);
        if (!p) return kEOutOfMemory;
        return e.WriteU64(out, p) ? kSOk : kEPointer;
    }
    // Which of its interfaces `c` answers to `iid`; kIfaces: none.
    static Iface Resolve(const Com& c, const Guid& iid) {
        if (iid == IidUnknown() || iid == Iid(c.primary)) return c.primary;
        if (c.primary == IDevice && iid == Iid(IEndpoint)) return IEndpoint;
        if (c.primary == IClient && iid == IidClient2()) return IClient; // IAudioClient2 extends IAudioClient: one vtable
        return kIfaces;
    }
    void LogUnsupported(const char* what, const Guid& iid) {
        if (!logged_.insert(std::string(what) + std::string(iid.begin(), iid.end())).second) return;
        const auto s = com::FormatGuid(iid);
        std::fprintf(stderr, "[wasapi] %s: interface %s not supported\n", what, std::string(s.begin(), s.end()).c_str());
    }

    // ---- IUnknown
    uint32_t QueryInterface(E& e, X64CpuState&, Com& c) {
        const uint64_t ppv = e.Arg(2);
        Guid iid;
        if (!ppv || !e.WriteU64(ppv, 0) || !e.ReadMem(e.Arg(1), iid.data(), 16)) return kEPointer;
        const Iface i = Resolve(c, iid);
        if (i == kIfaces) { LogUnsupported("QueryInterface", iid); return kENoInterface; }
        const uint64_t p = Pointer(e, objs_[e.Arg(0)], i);
        if (!p) return kEOutOfMemory;
        ++c.refs;
        e.WriteU64(ppv, p);
        return kSOk;
    }
    uint32_t AddRef(E&, X64CpuState&, Com& c) { return ++c.refs; }
    uint32_t Release(E& e, X64CpuState&, Com& c) {
        if (--c.refs) return c.refs;
        if (auto* cl = dynamic_cast<Client*>(&c)) {
            cl->stream.reset();
            if (cl->block_va) e.HeapFree(cl->block_va);
        }
        const auto keep = objs_[e.Arg(0)];
        for (uint64_t p : c.va)
            if (p) { objs_.erase(p); e.HeapFree(p); }
        return 0;
    }

    // ---- IMMDeviceEnumerator
    uint32_t EnumAudioEndpoints(E& e, X64CpuState&, Com&) {
        const uint32_t flow = static_cast<uint32_t>(e.Arg(1)), mask = static_cast<uint32_t>(e.Arg(2));
        const uint64_t out = e.Arg(3);
        if (!out || !e.WriteU64(out, 0)) return kEPointer;
        if (flow > kAll || mask == 0 || (mask & ~0xFu)) return kEInvalidArg;
        auto c = std::make_shared<Collection>();
        if (flow != kCapture && (mask & kStateActive)) c->items = Endpoints();
        return Give(e, c, out);
    }
    uint32_t GetDefaultAudioEndpoint(E& e, X64CpuState&, Com&) {
        const uint32_t flow = static_cast<uint32_t>(e.Arg(1)), role = static_cast<uint32_t>(e.Arg(2));
        const uint64_t out = e.Arg(3);
        if (!out || !e.WriteU64(out, 0)) return kEPointer;
        if (flow > kCapture || role > 2) return kEInvalidArg;
        if (flow == kCapture) return kENotFound; // no capture endpoint is reported (see the header)
        const uint32_t def = Out().DefaultDevice();
        for (auto& ep : Endpoints())
            if (ep.dev.id == def) {
                auto d = std::make_shared<DeviceObj>();
                d->ep = std::move(ep);
                return Give(e, d, out);
            }
        return kENotFound;
    }
    uint32_t GetDevice(E& e, X64CpuState&, Com&) {
        const uint64_t out = e.Arg(2);
        if (!out || !e.WriteU64(out, 0)) return kEPointer;
        std::string id;
        for (uint64_t p = e.Arg(1); p && id.size() < 128; p += 2) {
            uint16_t ch = 0;
            if (!e.ReadMem(p, &ch, 2)) return kEPointer;
            if (!ch) break;
            id.push_back(ch < 0x80 ? static_cast<char>(std::tolower(ch)) : '?');
        }
        if (!e.Arg(1)) return kEPointer;
        for (auto& ep : Endpoints())
            if (ep.Id() == id) {
                auto d = std::make_shared<DeviceObj>();
                d->ep = std::move(ep);
                return Give(e, d, out);
            }
        return kENotFound;
    }
    uint32_t RegisterCallback(E& e, X64CpuState&, Com&) {
        const uint64_t cb = e.Arg(1);
        if (!cb) return kEPointer;
        Out(); // the device list the first change is compared with
        sinks_.push_back(cb);
        if (!worker_) worker_ = e.CreateGuestThread(e.AddImportTrampoline("mmdevapi.dll", kNotifyWorker), 0, {}) != nullptr;
        return worker_ ? kSOk : kEOutOfMemory;
    }
    uint32_t UnregisterCallback(E& e, X64CpuState&, Com&) {
        const uint64_t cb = e.Arg(1);
        if (!cb) return kEPointer;
        const auto it = std::find(sinks_.begin(), sinks_.end(), cb);
        if (it == sinks_.end()) return kENotFound;
        sinks_.erase(it);
        // The caller may destroy the sink as soon as this returns: a call into it on the worker ends first.
        if (calling_ == cb && e.CurrentThreadId() != worker_tid_)
            e.BlockCurrentThread([this, cb] { return calling_ != cb; }, true, 0, "UnregisterEndpointNotificationCallback");
        return kSOk;
    }

    // ---- IMMDeviceCollection
    uint32_t GetCount(E& e, X64CpuState&, Com& c) {
        return e.Arg(1) && e.WriteU32(e.Arg(1), static_cast<uint32_t>(static_cast<Collection&>(c).items.size())) ? kSOk : kEPointer;
    }
    uint32_t Item(E& e, X64CpuState&, Com& c) {
        const auto& items = static_cast<Collection&>(c).items;
        const uint32_t n = static_cast<uint32_t>(e.Arg(1));
        if (!e.Arg(2) || !e.WriteU64(e.Arg(2), 0)) return kEPointer;
        if (n >= items.size()) return kEInvalidArg;
        auto d = std::make_shared<DeviceObj>();
        d->ep = items[n];
        return Give(e, d, e.Arg(2));
    }

    // ---- IMMDevice / IMMEndpoint
    uint32_t Activate(E& e, X64CpuState&, Com& c) {
        const uint64_t out = e.Arg(4);
        Guid iid;
        if (!out || !e.WriteU64(out, 0) || !e.ReadMem(e.Arg(1), iid.data(), 16)) return kEPointer;
        if (iid != Iid(IClient) && iid != IidClient2()) { LogUnsupported("IMMDevice::Activate", iid); return kENoInterface; }
        const auto& ep = static_cast<DeviceObj&>(c).ep;
        if (!Present(ep.dev.uid)) return kDeviceInvalidated;
        auto cl = std::make_shared<Client>();
        cl->ep = ep;
        return Give(e, cl, out);
    }
    uint32_t OpenPropertyStore(E& e, X64CpuState&, Com& c) {
        if (!e.Arg(2) || !e.WriteU64(e.Arg(2), 0)) return kEPointer;
        if (static_cast<uint32_t>(e.Arg(1)) > 2) return kEInvalidArg;   // STGM_READ, WRITE, READWRITE
        if (static_cast<uint32_t>(e.Arg(1)) != 0) return 0x80070005;    // E_ACCESSDENIED: writing needs an administrator
        auto s = std::make_shared<Store>();
        s->ep = static_cast<DeviceObj&>(c).ep;
        return Give(e, s, e.Arg(2));
    }
    uint32_t GetId(E& e, X64CpuState&, Com& c) {
        if (!e.Arg(1) || !e.WriteU64(e.Arg(1), 0)) return kEPointer;
        const uint64_t s = Wide(e, static_cast<DeviceObj&>(c).ep.Id());
        if (!s) return kEOutOfMemory;
        e.WriteU64(e.Arg(1), s);
        return kSOk;
    }
    uint32_t GetState(E& e, X64CpuState&, Com& c) {
        if (!e.Arg(1)) return kEPointer;
        return e.WriteU32(e.Arg(1), Present(static_cast<DeviceObj&>(c).ep.dev.uid) ? kStateActive : kStateNotPresent) ? kSOk : kEPointer;
    }
    uint32_t GetDataFlow(E& e, X64CpuState&, Com&) { return e.Arg(1) && e.WriteU32(e.Arg(1), kRender) ? kSOk : kEPointer; }
    bool Present(const std::string& uid) {
        for (const auto& d : Out().Devices()) if (d.uid == uid) return true;
        return false;
    }

    // ---- IPropertyStore. Keys: PROPERTYKEY {GUID fmtid; DWORD pid}.
    struct Key { const char16_t* fmtid; uint32_t pid; };
    static constexpr Key kKeys[] = {
        {u"{A45C254E-DF1C-4EFD-8020-67D146A850E0}", 14}, // PKEY_Device_FriendlyName
        {u"{A45C254E-DF1C-4EFD-8020-67D146A850E0}", 2},  // PKEY_Device_DeviceDesc
        {u"{026E516E-B814-414B-83CD-856D6FEF4822}", 2},  // PKEY_DeviceInterface_FriendlyName
        {u"{1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}", 4},  // PKEY_AudioEndpoint_GUID
        {u"{1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}", 0},  // PKEY_AudioEndpoint_FormFactor
        {u"{F19F064D-082C-4E27-BC73-6882A1BB8E4C}", 0},  // PKEY_AudioEngine_DeviceFormat
        {u"{1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}", 3},  // PKEY_AudioEndpoint_PhysicalSpeakers
    };
    uint32_t StoreCount(E& e, X64CpuState&, Com&) { return e.Arg(1) && e.WriteU32(e.Arg(1), std::size(kKeys)) ? kSOk : kEPointer; }
    uint32_t StoreAt(E& e, X64CpuState&, Com&) {
        const uint32_t i = static_cast<uint32_t>(e.Arg(1));
        if (!e.Arg(2)) return kEPointer;
        if (i >= std::size(kKeys)) return kEInvalidArg;
        const Guid g = G(kKeys[i].fmtid);
        return e.WriteMem(e.Arg(2), g.data(), 16) && e.WriteU32(e.Arg(2) + 16, kKeys[i].pid) ? kSOk : kEPointer;
    }
    uint32_t StoreValue(E& e, X64CpuState&, Com& c) {
        const Endpoint& ep = static_cast<Store&>(c).ep;
        const uint64_t key = e.Arg(1), pv = e.Arg(2);
        Guid g;
        uint32_t pid = 0;
        const uint8_t zero[24] = {};
        if (!key || !pv || !e.ReadMem(key, g.data(), 16) || !e.ReadU32(key + 16, pid) || !e.WriteMem(pv, zero, 24)) return kEPointer;
        size_t i = 0;
        while (i < std::size(kKeys) && !(G(kKeys[i].fmtid) == g && kKeys[i].pid == pid)) ++i;
        auto text = [&](const std::string& s) -> uint32_t {
            const uint64_t p = Wide(e, s);
            if (!p) return kEOutOfMemory;
            e.WriteU32(pv, 31); // VT_LPWSTR
            e.WriteU64(pv + 8, p);
            return kSOk;
        };
        switch (i) {
            case 0: case 1: case 2: return text(ep.dev.name);
            case 3: return text(ep.guid);
            case 4: { // EndpointFormFactor
                static constexpr uint32_t kForm[] = {1 /*Speakers*/, 3 /*Headphones*/, 9 /*DigitalAudioDisplayDevice*/, 0 /*RemoteNetworkDevice*/, 10 /*Unknown*/};
                e.WriteU32(pv, 19); // VT_UI4
                e.WriteU32(pv + 8, kForm[static_cast<size_t>(ep.dev.form)]);
                return kSOk;
            }
            case 5: {
                const uint64_t p = MixFormat(e, ep);
                if (!p) return kEOutOfMemory;
                e.WriteU32(pv, 65); // VT_BLOB
                e.WriteU32(pv + 8, 40);
                e.WriteU64(pv + 16, p);
                return kSOk;
            }
            case 6: // KSAUDIO_CHANNEL_CONFIG
                e.WriteU32(pv, 19); // VT_UI4
                e.WriteU32(pv + 8, DefaultMask(ep.channels));
                return kSOk;
            default: return kSOk; // a property the device does not have: S_OK and VT_EMPTY
        }
    }
    uint32_t StoreReadOnly(E&, X64CpuState&, Com&) { return 0x80030005; } // STG_E_ACCESSDENIED: opened STGM_READ

    // ---- IAudioClient
    uint32_t Check(Client& c) {
        Poll();
        if (c.lost) return kDeviceInvalidated;
        return c.initialized ? kSOk : kNotInitialized;
    }
    // Whether the shared engine takes `f` on this endpoint.
    static bool Accepts(const Endpoint& ep, const Format& f, uint32_t flags) {
        if (flags & kFlagAutoConvert) return f.rate >= 8000 && f.rate <= 384000;
        return f.rate == ep.dev.rate && (f.channels == ep.channels || f.channels <= 2);
    }
    uint32_t Initialize(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        Poll();
        if (c.lost) return kDeviceInvalidated;
        if (c.initialized) return kAlreadyInitialized;
        const uint32_t mode = static_cast<uint32_t>(e.Arg(1)), flags = static_cast<uint32_t>(e.Arg(2));
        const int64_t duration = static_cast<int64_t>(e.Arg(3));
        if (mode > 1 || duration < 0) return kEInvalidArg;
        if (flags & ~(kFlagLoopback | kFlagEventCallback | kFlagNoPersist | kFlagRateAdjust | kFlagSrcDefaultQuality | kFlagAutoConvert | 0x00010000u | 0x70000000u)) // CROSSPROCESS, session flags
            return kInvalidStreamFlag;
        Format f;
        uint32_t hr = kSOk;
        if (!ReadFormat(e, e.Arg(5), f, hr)) return hr;
        if (mode == 1) return kExclusiveNotAllowed;
        if (flags & kFlagLoopback) { // recording what the Mac plays is not modelled
            std::fprintf(stderr, "[wasapi] pending: loopback stream\n");
            return kEndpointCreateFailed;
        }
        if (flags & kFlagRateAdjust) { // IAudioClockAdjustment is not modelled
            std::fprintf(stderr, "[wasapi] pending: AUDCLNT_STREAMFLAGS_RATEADJUST\n");
            return kEndpointCreateFailed;
        }
        if (!Accepts(c.ep, f, flags)) return kUnsupportedFormat;
        auto pipe = std::make_shared<Pipe>();
        pipe->channels = f.channels;
        // At least two engine periods, and two device callbacks plus one period: a callback asks for its whole I/O buffer at
        // once (512 frames = 10.7 ms at 48 kHz), which would drain a two-period buffer. The client reads the size back.
        const uint64_t period = uint64_t{f.rate} * kPeriodUs / 1000000;
        const uint64_t io = (uint64_t{c.ep.dev.io_frames} * f.rate + c.ep.dev.rate - 1) / c.ep.dev.rate;
        const uint64_t asked = (static_cast<uint64_t>(std::min<int64_t>(duration, 100000000)) * f.rate + 9999999) / 10000000;
        pipe->frames = static_cast<uint32_t>(std::max({asked, 2 * period, 2 * io + period}));
        pipe->ring.assign(size_t{pipe->frames} * pipe->channels, 0.0f);
        pipe->meter = meter_;
        pipe->any_due = any_due_;
        pipe->gain = c.mute ? 0.0f : c.volume;
        std::function<void(const float*, uint32_t)> heard;
        if (const char* wav = std::getenv("MACKY_AUDIO_WAV"); wav && *wav && !tapped_) {
            tapped_ = true;
            const uint32_t out = host_audio::StreamChannels(c.ep.dev);
            heard = [tap = std::make_shared<WavTap>(wav, f.rate, out), out](const float* s, uint32_t n) { tap->Push(s, size_t{n} * out); };
            if (f.channels > 2) pipe->tap = std::make_shared<WavTap>(std::string(wav) + ".bed.wav", f.rate, f.channels);
        }
        std::string err;
        auto stream = host_audio::OpenBed(Out(), c.ep.dev, f.rate, f.channels, f.mask, spatial_,
                                          [pipe](float* out, uint32_t n) { pipe->Pull(out, n); }, std::move(heard), bed_stats_, &err);
        if (!stream) {
            std::fprintf(stderr, "[wasapi] the output stream did not open: %s\n", err.c_str());
            return kEndpointCreateFailed;
        }
        const uint64_t block = e.HeapAlloc(uint64_t{pipe->frames} * f.align, true);
        if (!block) return kEOutOfMemory;
        c.fmt = f; c.flags = flags; c.pipe = std::move(pipe); c.stream = std::move(stream); c.block_va = block;
        c.initialized = true;
        std::fprintf(stderr, "[wasapi] stream open: %u Hz, %u channel(s) to %u, %u-bit %s, buffer %u frames (%.1f ms), device I/O %u frames\n",
                     f.rate, f.channels, host_audio::StreamChannels(c.ep.dev), f.bits, f.kind == Format::Float ? "float" : "PCM", c.pipe->frames,
                     1000.0 * c.pipe->frames / f.rate, c.ep.dev.io_frames);
        return kSOk;
    }
    uint32_t GetBufferSize(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        return e.WriteU32(e.Arg(1), c.pipe->frames) ? kSOk : kEPointer;
    }
    uint32_t GetStreamLatency(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        return e.WriteU64(e.Arg(1), 10000000ull * (c.ep.dev.latency_frames + c.ep.dev.io_frames) / c.ep.dev.rate) ? kSOk : kEPointer;
    }
    uint32_t GetCurrentPadding(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        if (c.woke) {
            c.woke = false;
            const uint64_t now = NowNs(), due = c.pipe->due_ns.load(std::memory_order_relaxed);
            Note(wake_us_, now > due ? (now - due) / 1000 : 0);
            Mark(e, c, now);
        }
        c.mixer_tid = e.CurrentThreadId();
        return e.WriteU32(e.Arg(1), c.pipe->Padding()) ? kSOk : kEPointer;
    }
    uint32_t IsFormatSupported(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        const uint32_t mode = static_cast<uint32_t>(e.Arg(1));
        const uint64_t closest = e.Arg(3);
        if (mode > 1) return kEInvalidArg;
        if (!e.Arg(2) || (mode == 0 && !closest)) return kEPointer;
        if (closest) e.WriteU64(closest, 0);
        Poll();
        if (c.lost) return kDeviceInvalidated;
        Format f;
        uint32_t hr = kSOk;
        const bool ok = ReadFormat(e, e.Arg(2), f, hr);
        if (!ok && hr != kUnsupportedFormat) return hr;
        if (mode == 1) return kExclusiveNotAllowed;
        if (ok && Accepts(c.ep, f, 0)) return kSOk;
        const uint64_t p = MixFormat(e, c.ep);
        if (!p) return kEOutOfMemory;
        e.WriteU64(closest, p);
        return kSFalse;
    }
    uint32_t GetMixFormat(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1) || !e.WriteU64(e.Arg(1), 0)) return kEPointer;
        Poll();
        if (c.lost) return kDeviceInvalidated;
        const uint64_t p = MixFormat(e, c.ep);
        if (!p) return kEOutOfMemory;
        e.WriteU64(e.Arg(1), p);
        return kSOk;
    }
    uint32_t GetDevicePeriod(E& e, X64CpuState&, Com& com) {
        if (!e.Arg(1) && !e.Arg(2)) return kEPointer;
        if (static_cast<Client&>(com).lost) return kDeviceInvalidated;
        if (e.Arg(1)) e.WriteU64(e.Arg(1), kPeriodUs * 10ull);
        if (e.Arg(2)) e.WriteU64(e.Arg(2), kMinPeriodUs * 10ull);
        return kSOk;
    }
    uint32_t Start(E&, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (const uint32_t hr = Check(c)) return hr;
        if (c.started) return kNotStopped;
        if ((c.flags & kFlagEventCallback) && !c.event) return kEventHandleNotSet;
        if (!c.stream->Start()) return kEndpointCreateFailed;
        c.started = true;
        return kSOk;
    }
    uint32_t Stop(E&, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (const uint32_t hr = Check(c)) return hr;
        if (!c.started) return kSFalse;
        c.stream->Stop();
        c.started = false;
        return kSOk;
    }
    uint32_t ResetClient(E&, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (const uint32_t hr = Check(c)) return hr;
        if (c.started) return kNotStopped;
        if (c.pending) return kBufferOperationPending;
        c.pipe->written = 0;
        c.pipe->read = 0;
        c.pipe->position = 0;
        return kSOk;
    }
    uint32_t SetEventHandle(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEInvalidArg;
        if (const uint32_t hr = Check(c)) return hr;
        if (!(c.flags & kFlagEventCallback)) return kEventHandleNotExpected;
        c.event = e.Arg(1);
        return kSOk;
    }
    uint32_t GetService(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        const uint64_t out = e.Arg(2);
        Guid iid;
        if (!out || !e.WriteU64(out, 0) || !e.ReadMem(e.Arg(1), iid.data(), 16)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        for (Iface i : {IRender, IClock, IVolume}) {
            if (iid != Iid(i)) continue;
            const uint64_t p = Pointer(e, objs_[e.Arg(0)], i);
            if (!p) return kEOutOfMemory;
            ++c.refs; // a service keeps its client alive
            e.WriteU64(out, p);
            return kSOk;
        }
        LogUnsupported("IAudioClient::GetService", iid);
        return kENoInterface;
    }
    // ---- IAudioClient2
    uint32_t IsOffloadCapable(E& e, X64CpuState&, Com&) { return e.Arg(2) && e.WriteU32(e.Arg(2), 0) ? kSOk : kEPointer; }
    uint32_t SetClientProperties(E& e, X64CpuState&, Com& com) {
        // AudioClientProperties {UINT32 cbSize; BOOL bIsOffload; AUDIO_STREAM_CATEGORY eCategory; AUDCLNT_STREAMOPTIONS Options}
        uint32_t size = 0, offload = 0;
        if (!e.Arg(1) || !e.ReadU32(e.Arg(1), size) || !e.ReadU32(e.Arg(1) + 4, offload)) return kEPointer;
        if (size != 12 && size != 16) return kEInvalidArg;
        if (static_cast<Client&>(com).initialized) return kAlreadyInitialized;
        return offload ? kOffloadNotCapable : kSOk;
    }
    uint32_t GetBufferSizeLimits(E&, X64CpuState&, Com&) { return kOffloadNotCapable; } // offload streams only

    // ---- IAudioRenderClient
    uint32_t GetBuffer(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        const uint32_t n = static_cast<uint32_t>(e.Arg(1));
        if (!e.Arg(2) || !e.WriteU64(e.Arg(2), 0)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        if (c.pending) return kOutOfOrder;
        if (n == 0) return kSOk;
        if (n > c.pipe->frames - c.pipe->Padding()) return kBufferTooLarge;
        c.pending = n;
        e.WriteU64(e.Arg(2), c.block_va);
        return kSOk;
    }
    uint32_t ReleaseBuffer(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        const uint32_t n = static_cast<uint32_t>(e.Arg(1)), flags = static_cast<uint32_t>(e.Arg(2));
        if (c.lost) { c.pending = 0; return kDeviceInvalidated; }
        if (flags & ~7u) return kEInvalidArg;
        if (n == 0) { c.pending = 0; return kSOk; }
        if (!c.pending) return kOutOfOrder;
        if (n > c.pending) return kInvalidSize;
        Pipe& p = *c.pipe;
        const uint64_t w = p.written.load(std::memory_order_relaxed);
        const uint32_t align = c.fmt.align, ci = c.fmt.channels, step = align / ci;
        const bool silent = (flags & kBufferFlagSilent) != 0;
        if (!silent) {
            c.bytes.resize(size_t{n} * align);
            if (!e.ReadMem(c.block_va, c.bytes.data(), c.bytes.size())) return kEPointer;
        }
        for (uint32_t i = 0; i < n; ++i) {
            float* dst = &p.ring[((w + i) % p.frames) * p.channels];
            if (silent) { std::fill(dst, dst + p.channels, 0.0f); continue; }
            const uint8_t* src = c.bytes.data() + size_t{i} * align;
            for (uint32_t k = 0; k < ci; ++k) dst[k] = Sample(src + k * step, c.fmt);
        }
        p.written.store(w + n, std::memory_order_release);
        c.pending = 0;
        frames_in_ += n;
        if (c.started) {
            ++blocks_;
            deadline_us_ = 1e6 * n / c.fmt.rate;
            const uint64_t now = NowNs();
            if (c.start_ns && c.mixer_tid == e.CurrentThreadId()) {
                const uint64_t block = (now - c.start_ns) / 1000, token = (e.CurrentThreadTokenWaitNs() - c.start_wait) / 1000;
                Note(block_us_, block);
                Note(token_us_, token);
                Note(run_us_, block > token ? block - token : 0);
                Note(steps_, e.CurrentThreadSteps() - c.start_steps);
            }
            Mark(e, c, now);
            Report(now);
        }
        return kSOk;
    }

    // ---- IAudioClock: frames at the stream's rate
    uint32_t GetFrequency(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        return e.WriteU64(e.Arg(1), c.fmt.rate) ? kSOk : kEPointer;
    }
    uint32_t GetPosition(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        if (e.Arg(2)) e.WriteU64(e.Arg(2), e.VirtualNow() * 10); // QueryPerformanceCounter in 100 ns units
        return e.WriteU64(e.Arg(1), c.pipe->position.load()) ? kSOk : kEPointer;
    }
    uint32_t GetCharacteristics(E& e, X64CpuState&, Com&) { return e.Arg(1) && e.WriteU32(e.Arg(1), 1) ? kSOk : kEPointer; } // FIXED_FREQ

    // ---- ISimpleAudioVolume (this stream's gain; the Mac's volume is never touched)
    void ApplyGain(Client& c) { if (c.pipe) c.pipe->gain = c.mute ? 0.0f : c.volume; }
    uint32_t SetMasterVolume(E&, X64CpuState& cpu, Com& com) {
        auto& c = static_cast<Client&>(com);
        float v;
        std::memcpy(&v, cpu.ymm[1], 4); // XMM1
        if (!(v >= 0.0f && v <= 1.0f)) return kEInvalidArg;
        if (const uint32_t hr = Check(c)) return hr;
        c.volume = v;
        ApplyGain(c);
        return kSOk;
    }
    uint32_t GetMasterVolume(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        return e.WriteMem(e.Arg(1), &c.volume, 4) ? kSOk : kEPointer;
    }
    uint32_t SetMute(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (const uint32_t hr = Check(c)) return hr;
        const bool m = static_cast<uint32_t>(e.Arg(1)) != 0;
        const uint32_t hr = m == c.mute ? kSFalse : kSOk;
        c.mute = m;
        ApplyGain(c);
        return hr;
    }
    uint32_t GetMute(E& e, X64CpuState&, Com& com) {
        auto& c = static_cast<Client&>(com);
        if (!e.Arg(1)) return kEPointer;
        if (const uint32_t hr = Check(c)) return hr;
        return e.WriteU32(e.Arg(1), c.mute) ? kSOk : kEPointer;
    }

    // ---- helpers
    static uint64_t Wide(E& e, const std::string& utf8) { // CoTaskMem copy
        std::vector<uint16_t> w;
        for (size_t i = 0; i < utf8.size();) {
            const uint8_t b = static_cast<uint8_t>(utf8[i]);
            const int len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
            uint32_t cp = len == 1 ? b : b & (0xFF >> (len + 1));
            for (int k = 1; k < len && i + k < utf8.size(); ++k) cp = cp << 6 | (static_cast<uint8_t>(utf8[i + k]) & 0x3F);
            i += static_cast<size_t>(len);
            if (cp >= 0x10000) {
                cp -= 0x10000;
                w.push_back(static_cast<uint16_t>(0xD800 | cp >> 10));
                w.push_back(static_cast<uint16_t>(0xDC00 | (cp & 0x3FF)));
            } else {
                w.push_back(static_cast<uint16_t>(cp));
            }
        }
        w.push_back(0);
        const uint64_t p = e.HeapAlloc(w.size() * 2, false);
        return p && e.WriteMem(p, w.data(), w.size() * 2) ? p : 0;
    }
    static uint64_t MixFormat(E& e, const Endpoint& ep) { // WAVEFORMATEXTENSIBLE, float32
        uint8_t b[40] = {};
        auto p16 = [&](int o, uint32_t v) { const uint16_t x = static_cast<uint16_t>(v); std::memcpy(b + o, &x, 2); };
        auto p32 = [&](int o, uint32_t v) { std::memcpy(b + o, &v, 4); };
        const uint32_t ch = ep.channels;
        p16(0, 0xFFFE); p16(2, ch); p32(4, ep.dev.rate); p32(8, ep.dev.rate * ch * 4); p16(12, ch * 4); p16(14, 32); p16(16, 22);
        p16(18, 32); p32(20, DefaultMask(ch)); p16(24, 3);
        std::memcpy(b + 26, kSubFormatTail, 14);
        const uint64_t p = e.HeapAlloc(40, false);
        return p && e.WriteMem(p, b, 40) ? p : 0;
    }
    void Mark(E& e, Client& c, uint64_t now) {
        c.start_ns = now;
        c.start_wait = e.CurrentThreadTokenWaitNs();
        c.start_steps = e.CurrentThreadSteps();
    }
    static void Note(std::vector<uint32_t>& v, uint64_t x) { if (v.size() < 1u << 18) v.push_back(static_cast<uint32_t>(std::min<uint64_t>(x, ~0u))); }
    void Report(uint64_t now) {
        if (stats_every_s_ <= 0) return;
        if (!reported_ns_) { reported_ns_ = first_ns_ = now; return; }
        if (static_cast<double>(now - reported_ns_) < stats_every_s_ * 1e9) return;
        reported_ns_ = now;
        const Stats s = GetStats();
        std::fprintf(stderr,
                     "[audio] t=%.1fs callbacks=%llu underruns=%llu missing=%llu/%llu frames blocks=%llu deadline=%.0fus "
                     "wake p50/p99/max=%.0f/%.0f/%.0fus mix=%.0f/%.0f/%.0fus token=%.0f/%.0f/%.0fus run=%.0f/%.0f/%.0fus steps=%.0f/%.0f/%.0f "
                     "peak=%.4f rms=%.5f spatial=%llu frames convert max=%.0fus\n",
                     static_cast<double>(now - first_ns_) / 1e9, static_cast<unsigned long long>(s.callbacks),
                     static_cast<unsigned long long>(s.underruns), static_cast<unsigned long long>(s.missing_frames),
                     static_cast<unsigned long long>(s.frames_out), static_cast<unsigned long long>(s.blocks), s.deadline_us, s.wake.p50, s.wake.p99,
                     s.wake.max, s.block.p50, s.block.p99, s.block.max, s.token.p50, s.token.p99, s.token.max, s.run.p50, s.run.p99, s.run.max,
                     s.steps.p50, s.steps.p99, s.steps.max, s.peak, s.rms, static_cast<unsigned long long>(s.spatial_frames), s.convert_max_us);
        ResetStats();
    }

    // Token held: hands the callbacks' events to the guest and takes in device changes.
    void Poll() {
        if (late_trace_) // MACKY_X64_TOKEN_TRACE
            for (const uint64_t n = meter_->late_n.load(std::memory_order_acquire); late_shown_ < n; ++late_shown_)
                std::fprintf(stderr, "[audio] underrun at %llu\n",
                             static_cast<unsigned long long>(meter_->late_ns[late_shown_ % std::size(meter_->late_ns)].load(std::memory_order_relaxed) / 1000));
        if (any_due_->load(std::memory_order_relaxed) && any_due_->exchange(false, std::memory_order_acquire)) {
            for (auto& [va, c] : objs_) {
                if (c->primary != IClient) continue;
                auto& cl = static_cast<Client&>(*c);
                if (cl.started && cl.pipe->due.exchange(false, std::memory_order_acquire)) {
                    cl.woke = true;
                    if (cl.event) X64SetEventHandleState(*ex_, cl.event, true);
                }
            }
        }
        if (!changed_.load(std::memory_order_relaxed) || !changed_.exchange(false, std::memory_order_acquire)) return;
        const auto now = out_->Devices();
        const std::string def = UidOf(now, out_->DefaultDevice());
        auto has = [](const std::vector<host_audio::Device>& l, const std::string& uid) {
            return std::any_of(l.begin(), l.end(), [&](const auto& d) { return d.uid == uid; });
        };
        auto id = [this](const std::string& uid) { return uid.empty() ? uid : "{0.0.0.00000000}." + GuidOf(uid); };
        for (const auto& d : known_)
            if (!has(now, d.uid)) queue_.push_back({Notification::StateChanged, id(d.uid), kStateNotPresent});
        for (const auto& d : now)
            if (!has(known_, d.uid)) queue_.push_back({Notification::StateChanged, id(d.uid), kStateActive});
        if (def != known_default_) queue_.push_back({Notification::DefaultChanged, id(def), 0});
        known_ = now;
        known_default_ = def;
        for (auto& [va, c] : objs_) {
            if (c->primary != IClient) continue;
            auto& cl = static_cast<Client&>(*c);
            if (cl.lost || has(now, cl.ep.dev.uid)) continue;
            cl.lost = true; // every later call answers AUDCLNT_E_DEVICE_INVALIDATED
            if (cl.stream) cl.stream->Stop();
            cl.started = false;
            if (cl.event) X64SetEventHandleState(*ex_, cl.event, true); // a waiting mixer finds out now
        }
    }
    bool Wakeable(uint32_t tid) const {
        for (const auto& [va, c] : objs_) {
            if (c->primary != IClient) continue;
            const auto& cl = static_cast<const Client&>(*c);
            if (cl.started && cl.event && (cl.mixer_tid == 0 || cl.mixer_tid == tid)) return true;
        }
        return false;
    }
    bool NotifyWorker(E& e) {
        worker_tid_ = e.CurrentThreadId();
        for (;;) {
            if (e.BlockCurrentThread([this] { Poll(); return !queue_.empty(); }, true, 0, "audio endpoint notifications") !=
                E::WaitResult::Ready)
                return false;
            const Notification n = queue_.front();
            queue_.erase(queue_.begin());
            const uint64_t id = n.id.empty() ? 0 : Wide(e, n.id);
            for (uint64_t sink : std::vector<uint64_t>(sinks_)) {
                if (std::find(sinks_.begin(), sinks_.end(), sink) == sinks_.end()) continue; // unregistered meanwhile
                uint64_t vt = 0, fn = 0;
                const uint32_t slot = n.kind == Notification::StateChanged ? 3 : 6;
                if (!e.ReadU64(sink, vt) || !e.ReadU64(vt + 8 * slot, fn)) continue;
                calling_ = sink;
                if (n.kind == Notification::StateChanged) {
                    e.CallGuest(fn, {sink, id, n.state});
                    if (e.GuestCallFailed()) return false;
                } else {
                    for (uint64_t role = 0; role < 3; ++role) {
                        e.CallGuest(fn, {sink, kRender, role, id});
                        if (e.GuestCallFailed()) return false;
                    }
                }
                calling_ = 0;
            }
            if (id) e.HeapFree(id);
        }
    }

    X64WasapiOptions opts_;
    std::optional<std::array<uint8_t, 16>> salt_;
    std::shared_ptr<host_audio::Output> out_;
    E* ex_ = nullptr;
    std::unordered_map<uint64_t, std::shared_ptr<Com>> objs_; // interface pointer -> object
    uint64_t vtables_[kIfaces] = {};
    std::set<std::string> logged_;
    // Device changes.
    std::atomic<bool> changed_{false};
    std::vector<host_audio::Device> known_;
    std::string known_default_;
    std::vector<Notification> queue_;
    std::vector<uint64_t> sinks_;
    uint64_t calling_ = 0;
    bool worker_ = false;
    uint32_t worker_tid_ = 0;
    // Statistics.
    std::shared_ptr<Meter> meter_;
    std::shared_ptr<host_audio::BedStats> bed_stats_ = std::make_shared<host_audio::BedStats>();
    host_audio::SpatialMode spatial_ = host_audio::SpatialMode::kAuto;
    std::shared_ptr<std::atomic<bool>> any_due_ = std::make_shared<std::atomic<bool>>(false);
    bool tapped_ = false;
    const bool late_trace_ = std::getenv("MACKY_X64_TOKEN_TRACE") != nullptr;
    uint64_t late_shown_ = 0;
    double stats_every_s_ = 0;
    uint64_t reported_ns_ = 0, first_ns_ = 0;
    uint64_t frames_in_ = 0, blocks_ = 0;
    double deadline_us_ = 0;
    std::vector<uint32_t> wake_us_, block_us_, token_us_, run_us_, steps_;
};

const ModuleImpl::IfaceDef& ModuleImpl::Def(Iface i) {
    using M = ModuleImpl;
    auto with = [](const char* name, std::vector<MethodDef> rest) {
        std::vector<MethodDef> m = {{"QueryInterface", &M::QueryInterface}, {"AddRef", &M::AddRef}, {"Release", &M::Release}};
        m.insert(m.end(), rest.begin(), rest.end());
        return IfaceDef{name, std::move(m)};
    };
    static const IfaceDef t[kIfaces] = {
        with("IMMDeviceEnumerator", {{"EnumAudioEndpoints", &M::EnumAudioEndpoints}, {"GetDefaultAudioEndpoint", &M::GetDefaultAudioEndpoint},
                                     {"GetDevice", &M::GetDevice}, {"RegisterEndpointNotificationCallback", &M::RegisterCallback},
                                     {"UnregisterEndpointNotificationCallback", &M::UnregisterCallback}}),
        with("IMMDeviceCollection", {{"GetCount", &M::GetCount}, {"Item", &M::Item}}),
        with("IMMDevice", {{"Activate", &M::Activate}, {"OpenPropertyStore", &M::OpenPropertyStore}, {"GetId", &M::GetId}, {"GetState", &M::GetState}}),
        with("IMMEndpoint", {{"GetDataFlow", &M::GetDataFlow}}),
        with("IPropertyStore", {{"GetCount", &M::StoreCount}, {"GetAt", &M::StoreAt}, {"GetValue", &M::StoreValue}, {"SetValue", &M::StoreReadOnly},
                                {"Commit", &M::StoreReadOnly}}),
        with("IAudioClient", {{"Initialize", &M::Initialize}, {"GetBufferSize", &M::GetBufferSize}, {"GetStreamLatency", &M::GetStreamLatency},
                              {"GetCurrentPadding", &M::GetCurrentPadding}, {"IsFormatSupported", &M::IsFormatSupported}, {"GetMixFormat", &M::GetMixFormat},
                              {"GetDevicePeriod", &M::GetDevicePeriod}, {"Start", &M::Start}, {"Stop", &M::Stop}, {"Reset", &M::ResetClient},
                              {"SetEventHandle", &M::SetEventHandle}, {"GetService", &M::GetService}, {"IsOffloadCapable", &M::IsOffloadCapable},
                              {"SetClientProperties", &M::SetClientProperties}, {"GetBufferSizeLimits", &M::GetBufferSizeLimits}}),
        with("IAudioRenderClient", {{"GetBuffer", &M::GetBuffer}, {"ReleaseBuffer", &M::ReleaseBuffer}}),
        with("IAudioClock", {{"GetFrequency", &M::GetFrequency}, {"GetPosition", &M::GetPosition}, {"GetCharacteristics", &M::GetCharacteristics}}),
        with("ISimpleAudioVolume", {{"SetMasterVolume", &M::SetMasterVolume}, {"GetMasterVolume", &M::GetMasterVolume}, {"SetMute", &M::SetMute},
                                    {"GetMute", &M::GetMute}}),
    };
    return t[i];
}

void ModuleImpl::Register(E& ex, com::Registry& registry) {
    ex_ = &ex;
    auto self = shared_from_this();
    for (int i = 0; i < kIfaces; ++i) {
        const IfaceDef& d = Def(static_cast<Iface>(i));
        for (const MethodDef& m : d.methods)
            ex.RegisterImport(std::string(d.name) + "::" + m.name, [self, fn = m.fn](X64CpuState& cpu, E& e) {
                const auto it = self->objs_.find(e.Arg(0));
                if (it == self->objs_.end()) { cpu.gpr[R::RAX] = kEPointer; return true; } // not one of ours, or already released
                const auto keep = it->second;
                cpu.gpr[R::RAX] = ((*self).*fn)(e, cpu, *keep);
                return true;
            });
    }
    ex.RegisterImport(kNotifyWorker, [self](X64CpuState&, E& e) { return self->NotifyWorker(e); });
    const std::weak_ptr<ModuleImpl> weak = self;
    X64AddWaitPoller(ex, [weak](E&) { if (auto m = weak.lock()) m->Poll(); });
    ex.AddHostWakeSource([weak](uint32_t tid) { const auto m = weak.lock(); return m && m->Wakeable(tid); });
    registry.RegisterFactory(G(u"{BCDE0395-E52F-467C-8E3D-C4579291692E}"), [self](E& e, uint64_t outer, const Guid& iid, uint64_t* obj) -> uint32_t {
        if (outer) return 0x80040110; // CLASS_E_NOAGGREGATION
        if (iid != IidUnknown() && iid != Iid(IEnumerator)) { self->LogUnsupported("MMDeviceEnumerator", iid); return kENoInterface; }
        *obj = self->Pointer(e, std::make_shared<Enumerator>(), IEnumerator);
        return *obj ? kSOk : kEOutOfMemory;
    });
}

} // namespace
} // namespace wasapi

std::shared_ptr<wasapi::Module> RegisterX64WasapiShims(X64HybridExecutor& ex, com::Registry& registry, X64WasapiOptions options) {
    auto m = std::make_shared<wasapi::ModuleImpl>(std::move(options));
    m->Register(ex, registry);
    return m;
}

} // namespace macky
