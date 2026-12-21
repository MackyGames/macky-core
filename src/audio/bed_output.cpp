// From a client's channels to the device's (see host_output.hpp), over the shared spatial stage.

#include "macky/audio/host_output.hpp"

#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macky::host_audio {

namespace {

constexpr uint32_t kChunk = 4096;

// Headphones going into the jack or out of it change how the mixer renders, on the same device.
class SourceWatch {
public:
    SourceWatch(uint32_t device, std::shared_ptr<std::atomic<uint32_t>> type) : device_(device) {
        if (!AudioObjectHasProperty(device_, &kAddr)) return;
        queue_ = dispatch_queue_create("com.mackygames.audio-source", DISPATCH_QUEUE_SERIAL);
        block_ = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { type->store(SpatialOutputTypeOf(device)); });
        AudioObjectAddPropertyListenerBlock(device_, &kAddr, queue_, block_);
    }
    ~SourceWatch() {
        if (!block_) return;
        AudioObjectRemovePropertyListenerBlock(device_, &kAddr, queue_, block_);
        Block_release(block_);
        dispatch_release(queue_);
    }

private:
    static constexpr AudioObjectPropertyAddress kAddr{kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput,
                                                      kAudioObjectPropertyElementMain};
    uint32_t device_;
    dispatch_queue_t queue_ = nullptr;
    AudioObjectPropertyListenerBlock block_ = nullptr;
};

// The device thread's side.
struct Converter {
    uint32_t in = 2, out = 2;
    RenderFn render;
    std::function<void(const float*, uint32_t)> heard;
    std::shared_ptr<BedStats> stats;
    std::vector<ChannelTap> taps;
    std::vector<float> client, bed, folded;
    bool always = false;
    std::unique_ptr<SpatialStage> stage;
    std::shared_ptr<std::atomic<uint32_t>> type;

    void Run(float* dst, uint32_t frames) {
        for (uint32_t done = 0; done < frames;) {
            const uint32_t n = std::min(kChunk, frames - done);
            float* o = dst + size_t{done} * out;
            render(client.data(), n);
            const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            Convert(o, n);
            const uint64_t us = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000;
            if (us > stats->max_us.load(std::memory_order_relaxed)) stats->max_us.store(us, std::memory_order_relaxed);
            if (heard) heard(o, n);
            done += n;
        }
    }
    void Convert(float* o, uint32_t n) {
        std::fill(bed.begin(), bed.begin() + size_t{n} * 8, 0.0f);
        for (uint32_t c = 0; c < in; ++c)
            for (int k = 0; k < 2; ++k) {
                const int d = taps[c].dest[k];
                if (d < 0) continue;
                const float w = taps[c].weight[k];
                for (uint32_t i = 0; i < n; ++i) bed[i * 8 + static_cast<uint32_t>(d)] += w * client[i * in + c];
            }
        float* f = out == 1 ? folded.data() : o;
        FoldBed(bed.data(), f, n, out == 1 ? 2 : out);
        if (stage && !stage->Failed()) {
            const bool keep = always || SurroundChannels(bed.data(), n) != 0;
            if (keep || stage->Active()) {
                stage->SetOutputType(type->load(std::memory_order_relaxed));
                const auto event = stage->Process(bed.data(), f, n, keep);
                if (!stage->Failed()) stats->spatial_frames.fetch_add(n, std::memory_order_relaxed);
                if (event != SpatialStage::Event::None) // rare: the first activation, a change of output
                    std::fprintf(stderr, "[audio] espacial: AUSpatialMixer %s, output %s\n",
                                 event == SpatialStage::Event::Activated ? "active" : "output changed", SpatialOutputName(stage->OutputType()));
            }
        }
        if (out == 1)
            for (uint32_t i = 0; i < n; ++i) o[i] = 0.5f * (f[i * 2] + f[i * 2 + 1]);
    }
};

class BedStream final : public Stream {
public:
    BedStream(std::unique_ptr<SourceWatch> w, std::unique_ptr<Stream> s) : watch_(std::move(w)), stream_(std::move(s)) {}
    bool Start() override { return stream_->Start(); }
    void Stop() override { stream_->Stop(); }

private:
    std::unique_ptr<SourceWatch> watch_;
    std::unique_ptr<Stream> stream_;
};

} // namespace

uint32_t StreamChannels(const Device& dev) { return dev.channels >= 8 ? 8 : dev.channels >= 6 ? 6 : dev.channels == 1 ? 1 : 2; }

uint32_t OfferedChannels(const Device& dev, SpatialMode mode) {
    const uint32_t n = StreamChannels(dev);
    return n <= 2 && mode != SpatialMode::kOff ? 8 : n;
}

std::vector<int32_t> SpeakerMap(const std::vector<uint32_t>& labels, uint32_t device_channels, uint32_t stream_channels) {
    std::vector<int32_t> map(device_channels, -1);
    const auto place = [&](uint32_t stream, std::initializer_list<uint32_t> wanted) {
        for (uint32_t label : wanted)
            for (size_t i = 0; i < labels.size() && i < map.size(); ++i)
                if (labels[i] == label && map[i] < 0) { map[i] = static_cast<int32_t>(stream); return true; }
        return false;
    };
    // The surrounds of a 5.1 device may be labelled as rears; on a 7.1 one the rears are the backs of the bed.
    const bool eight = stream_channels == 8;
    bool ok = place(0, {kAudioChannelLabel_Left}) && place(1, {kAudioChannelLabel_Right}) && place(2, {kAudioChannelLabel_Center}) &&
              place(3, {kAudioChannelLabel_LFEScreen});
    if (eight) ok = ok && place(6, {kAudioChannelLabel_RearSurroundLeft}) && place(7, {kAudioChannelLabel_RearSurroundRight});
    ok = ok && place(4, {kAudioChannelLabel_LeftSurround, kAudioChannelLabel_LeftSurroundDirect, kAudioChannelLabel_RearSurroundLeft}) &&
         place(5, {kAudioChannelLabel_RightSurround, kAudioChannelLabel_RightSurroundDirect, kAudioChannelLabel_RearSurroundRight});
    if (ok) return map;
    for (uint32_t i = 0; i < device_channels; ++i) map[i] = i < stream_channels ? static_cast<int32_t>(i) : -1;
    return map;
}

std::unique_ptr<Stream> OpenBed(Output& output, const Device& dev, uint32_t rate, uint32_t channels, uint32_t mask, SpatialMode mode,
                                RenderFn render, std::function<void(const float*, uint32_t)> heard, std::shared_ptr<BedStats> stats,
                                std::string* error) {
    const uint32_t out = StreamChannels(dev);
    const bool spatial = out <= 2 && (channels > 2 ? mode != SpatialMode::kOff : mode == SpatialMode::kAlways);
    if (channels == out && out <= 2 && !spatial) { // the client's samples as they are
        if (!heard) return output.Open(dev, rate, out, std::move(render), error);
        return output.Open(dev, rate, out, [render = std::move(render), heard = std::move(heard)](float* o, uint32_t n) { render(o, n); heard(o, n); }, error);
    }
    auto c = std::make_shared<Converter>();
    c->in = channels; c->out = out;
    c->render = std::move(render); c->heard = std::move(heard); c->stats = std::move(stats);
    c->always = mode == SpatialMode::kAlways;
    c->taps = channels == 1 ? std::vector<ChannelTap>{ChannelTap{{0, 1}, {1.0f, 1.0f}}} // mono plays on both fronts
                            : BuildChannelTaps(static_cast<uint16_t>(channels), mask ? mask : DefaultChannelMask(static_cast<uint16_t>(channels)));
    c->client.assign(size_t{kChunk} * channels, 0.0f);
    c->bed.assign(size_t{kChunk} * 8, 0.0f);
    c->folded.assign(size_t{kChunk} * 2, 0.0f);
    std::unique_ptr<SourceWatch> watch;
    if (spatial) {
        const uint32_t forced = SpatialOutputFromEnv(), type = forced ? forced : SpatialOutputTypeOf(dev.id);
        auto stage = std::make_unique<SpatialStage>();
        if (stage->Create(rate, type, kChunk)) { // or the flat fold
            c->stage = std::move(stage);
            c->type = std::make_shared<std::atomic<uint32_t>>(type);
            if (!forced) watch = std::make_unique<SourceWatch>(dev.id, c->type);
        }
    }
    auto s = output.Open(dev, rate, out, [c](float* o, uint32_t n) { c->Run(o, n); }, error);
    return s ? std::make_unique<BedStream>(std::move(watch), std::move(s)) : nullptr;
}

} // namespace macky::host_audio
