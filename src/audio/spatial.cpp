// The output stage every audio path shares (see the header).
// Written against the public AudioToolbox API (AudioUnitProperties.h); MetalHorizon's patch 0023
// (GPL-3.0, not copied) only showed that the mixer takes a surround bed this way.

#include "macky/audio/spatial.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace macky::host_audio {

namespace {

// SPEAKER_* of WAVEFORMATEXTENSIBLE.dwChannelMask.
constexpr uint32_t kFrontLeft = 0x1, kFrontRight = 0x2, kFrontCenter = 0x4, kLowFrequency = 0x8, kBackLeft = 0x10, kBackRight = 0x20,
                   kFrontLeftOfCenter = 0x40, kFrontRightOfCenter = 0x80, kBackCenter = 0x100, kSideLeft = 0x200, kSideRight = 0x400;

std::atomic<uint64_t> g_spatial_frames{0}; // see SpatialFrames()
std::atomic<int> g_spatial_fail{0};        // see FailSpatialForTests()

} // namespace

// Windows' speakers for a multichannel WAVE_FORMAT_PCM buffer (no mask) by channel count.
uint32_t DefaultChannelMask(uint16_t channels) {
    switch (channels) {
    case 3: return 0x7u;   // FL FR FC
    case 4: return 0x33u;  // quad: FL FR BL BR
    case 5: return 0x37u;  // FL FR FC BL BR
    case 6: return 0x3Fu;  // 5.1: FL FR FC LFE BL BR
    case 7: return 0x13Fu; // 5.1 + back centre
    case 8: return 0x63Fu; // 7.1 surround: FL FR FC LFE BL BR SL SR
    default: return 0x3u;
    }
}

// Channel n takes the n-th set bit of the mask, as on Windows; channels past the mask's bits and
// speakers the mix has no place for (top speakers) stay silent.
std::vector<ChannelTap> BuildChannelTaps(uint16_t channels, uint32_t mask) {
    std::vector<ChannelTap> taps(channels);
    const bool side = (mask & (kSideLeft | kSideRight)) != 0;
    uint16_t ch = 0;
    for (uint32_t bit = 0; bit < 32 && ch < channels; ++bit) {
        const uint32_t speaker = 1u << bit;
        if (!(mask & speaker)) continue;
        ChannelTap& t = taps[ch++];
        auto one = [&t](int8_t d) { t.dest[0] = d; t.weight[0] = 1.0f; };
        switch (speaker) {
        case kFrontLeft: case kFrontLeftOfCenter: one(0); break;
        case kFrontRight: case kFrontRightOfCenter: one(1); break;
        case kFrontCenter: one(2); break;
        case kLowFrequency: one(3); break;
        case kSideLeft: one(4); break;
        case kSideRight: one(5); break;
        // A layout without side speakers (quad, 5.1 "back") has its surrounds at the back: they
        // are the mix's Ls/Rs (a 5.1 device plays them at full level, the spatial mixer places
        // them at +-110 degrees). With side speakers too (7.1) the backs are Lb/Rb.
        case kBackLeft: one(side ? 6 : 4); break;
        case kBackRight: one(side ? 7 : 5); break;
        case kBackCenter:
            t.dest[0] = 6; t.dest[1] = 7; t.weight[0] = t.weight[1] = 0.707f;
            break;
        default: break;
        }
    }
    return taps;
}

// MACKY_AUDIO_ESPACIAL: 0 = never, 1 = always on a stereo device, auto (default) = while the mix
// has surround content.
SpatialMode SpatialModeFromEnv() {
    const char* v = std::getenv("MACKY_AUDIO_ESPACIAL");
    if (!v || v[0] == '\0' || std::strcmp(v, "auto") == 0) return SpatialMode::kAuto;
    if (std::strcmp(v, "0") == 0) return SpatialMode::kOff;
    if (std::strcmp(v, "1") == 0) return SpatialMode::kAlways;
    std::fprintf(stderr, "[audio] MACKY_AUDIO_ESPACIAL=%s not recognised (0, 1 or auto): using auto\n", v);
    return SpatialMode::kAuto;
}

// MACKY_AUDIO_ESPACIAL_SALIDA=speakers|headphones|external; 0 = follow the device.
uint32_t SpatialOutputFromEnv() {
    const char* v = std::getenv("MACKY_AUDIO_ESPACIAL_SALIDA");
    if (!v || v[0] == '\0') return 0;
    if (std::strcmp(v, "speakers") == 0) return kSpatialMixerOutputType_BuiltInSpeakers;
    if (std::strcmp(v, "headphones") == 0) return kSpatialMixerOutputType_Headphones;
    if (std::strcmp(v, "external") == 0) return kSpatialMixerOutputType_ExternalSpeakers;
    std::fprintf(stderr, "[audio] MACKY_AUDIO_ESPACIAL_SALIDA=%s not recognised (speakers, headphones or external)\n", v);
    return 0;
}

const char* SpatialOutputName(uint32_t type) {
    switch (type) {
    case kSpatialMixerOutputType_BuiltInSpeakers: return "Mac speakers";
    case kSpatialMixerOutputType_Headphones: return "headphones";
    case kSpatialMixerOutputType_ExternalSpeakers: return "external speakers";
    default: return "?";
    }
}

uint32_t DefaultOutputDevice() {
    AudioDeviceID id = kAudioObjectUnknown;
    UInt32 size = sizeof(id);
    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, &id) != noErr) {
        return kAudioObjectUnknown;
    }
    return id;
}

// Built-in speakers; headphones on the built-in jack, Bluetooth or USB; anything else (HDMI,
// DisplayPort, AirPlay, Thunderbolt interfaces...) as external speakers.
uint32_t SpatialOutputTypeOf(uint32_t dev) {
    if (dev == kAudioObjectUnknown) return kSpatialMixerOutputType_Headphones;
    UInt32 transport = 0;
    UInt32 size = sizeof(transport);
    AudioObjectPropertyAddress addr{kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, &transport);
    switch (transport) {
    case kAudioDeviceTransportTypeBuiltIn: {
        UInt32 source = 0;
        size = sizeof(source);
        addr = {kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, &source) == noErr && source == 'hdpn') {
            return kSpatialMixerOutputType_Headphones;
        }
        return kSpatialMixerOutputType_BuiltInSpeakers;
    }
    case kAudioDeviceTransportTypeBluetooth:
    case kAudioDeviceTransportTypeBluetoothLE:
    case kAudioDeviceTransportTypeUSB:
        return kSpatialMixerOutputType_Headphones;
    default:
        return kSpatialMixerOutputType_ExternalSpeakers;
    }
}

std::string OutputDeviceName(uint32_t dev) {
    if (dev == kAudioObjectUnknown) return "no device";
    CFStringRef name = nullptr;
    UInt32 size = sizeof(name);
    AudioObjectPropertyAddress addr{kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(dev, &addr, 0, nullptr, &size, &name) != noErr || !name) return "?";
    char buf[256] = {};
    CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
    CFRelease(name);
    return buf;
}

uint64_t SpatialFrames() { return g_spatial_frames.load(std::memory_order_relaxed); }
void FailSpatialForTests(int mode) { g_spatial_fail.store(mode, std::memory_order_relaxed); }

// One AUSpatialMixer with one input: the 8-channel mix (FL FR C LFE Ls Rs Lb Rb) as an ambience
// bed, stereo out. Rendered offline (AudioUnitRender) by whoever owns it, one thread at a time;
// Render() never allocates.
class SpatialStage::Renderer {
public:
    static constexpr uint32_t kMaxSlice = 4096;
    static constexpr float kLfeToFronts = 0.5f; // -6 dB into each front on the Mac's speakers

    ~Renderer() {
        if (au_) {
            AudioUnitUninitialize(au_);
            AudioComponentInstanceDispose(au_);
        }
    }

    // False (and nothing to dispose) when the mixer cannot be made: the caller keeps the flat fold.
    bool Create(double sample_rate, UInt32 output_type) {
        if (g_spatial_fail.load(std::memory_order_relaxed) == 1) return Fail("creation forced to fail (test)", 0);
        AudioComponentDescription desc{kAudioUnitType_Mixer, kAudioUnitSubType_SpatialMixer,
                                       kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (!comp) return Fail("no AUSpatialMixer", 0);
        OSStatus st = AudioComponentInstanceNew(comp, &au_);
        if (st != noErr || !au_) { au_ = nullptr; return Fail("AudioComponentInstanceNew", st); }

        AudioStreamBasicDescription in{};
        in.mSampleRate = sample_rate;
        in.mFormatID = kAudioFormatLinearPCM;
        in.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
        in.mBytesPerPacket = 4;
        in.mFramesPerPacket = 1;
        in.mBytesPerFrame = 4;
        in.mChannelsPerFrame = 8;
        in.mBitsPerChannel = 32;
        AudioStreamBasicDescription out = in;
        out.mChannelsPerFrame = 2;

        // The 8-channel mix, labelled speaker by speaker.
        static constexpr AudioChannelLabel kLabels[8] = {
            kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_Center,
            kAudioChannelLabel_LFEScreen, kAudioChannelLabel_LeftSurround, kAudioChannelLabel_RightSurround,
            kAudioChannelLabel_RearSurroundLeft, kAudioChannelLabel_RearSurroundRight};
        const size_t layout_size = offsetof(AudioChannelLayout, mChannelDescriptions) + 8 * sizeof(AudioChannelDescription);
        std::vector<uint8_t> layout_mem(layout_size, 0);
        auto* layout = reinterpret_cast<AudioChannelLayout*>(layout_mem.data());
        layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        layout->mNumberChannelDescriptions = 8;
        for (int c = 0; c < 8; ++c) layout->mChannelDescriptions[c].mChannelLabel = kLabels[c];

        const UInt32 one = 1, slice = kMaxSlice, algorithm = kSpatializationAlgorithm_UseOutputType,
                     mode = kSpatialMixerSourceMode_AmbienceBed;
        AURenderCallbackStruct cb{InputProc, this};
        if ((st = AudioUnitSetProperty(au_, kAudioUnitProperty_ElementCount, kAudioUnitScope_Input, 0, &one, sizeof(one))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &slice, sizeof(slice))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &in, sizeof(in))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0, layout,
                                       static_cast<UInt32>(layout_size))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &out, sizeof(out))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_SpatializationAlgorithm, kAudioUnitScope_Input, 0,
                                       &algorithm, sizeof(algorithm))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_SpatialMixerSourceMode, kAudioUnitScope_Input, 0, &mode,
                                       sizeof(mode))) ||
            (st = AudioUnitSetProperty(au_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb)))) {
            return Fail("configuration", st);
        }
        if (!SetOutputType(output_type)) return Fail("output type", 0);
        if ((st = AudioUnitInitialize(au_))) return Fail("AudioUnitInitialize", st);
        in_planar_.assign(static_cast<size_t>(kMaxSlice) * 8u, 0.0f);
        out_planar_.assign(static_cast<size_t>(kMaxSlice) * 2u, 0.0f);
        return true;
    }

    // Owner thread. kSpatialMixerOutputType_*; the LFE fold follows it.
    bool SetOutputType(UInt32 type) {
        if (AudioUnitSetProperty(au_, kAudioUnitProperty_SpatialMixerOutputType, kAudioUnitScope_Global, 0, &type,
                                 sizeof(type)) != noErr) {
            return false;
        }
        output_type_ = type;
        // On the Mac's own speakers the mixer leaves the LFE out: it goes to the fronts instead.
        fold_lfe_ = type == kSpatialMixerOutputType_BuiltInSpeakers;
        return true;
    }
    UInt32 OutputType() const { return output_type_; }

    // Owner thread: forgets the filter tails of the last render (before playing again after a pause).
    void Reset() { AudioUnitReset(au_, kAudioUnitScope_Global, 0); }

    // Owner thread. Interleaved 8-channel `surround8` -> interleaved stereo `stereo` (clamped).
    bool Render(const float* surround8, float* stereo, uint32_t frames) {
        if (g_spatial_fail.load(std::memory_order_relaxed) == 2) return false;
        struct {
            AudioBufferList list;
            AudioBuffer second;
        } abl{};
        for (uint32_t done = 0; done < frames;) {
            const uint32_t n = std::min(kMaxSlice, frames - done);
            src_ = surround8 + static_cast<size_t>(done) * 8u;
            src_frames_ = n;
            abl.list.mNumberBuffers = 2;
            AudioBuffer* bufs = abl.list.mBuffers;
            for (uint32_t c = 0; c < 2; ++c) {
                bufs[c].mNumberChannels = 1;
                bufs[c].mDataByteSize = n * 4u;
                bufs[c].mData = &out_planar_[static_cast<size_t>(c) * kMaxSlice];
            }
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp ts{};
            ts.mSampleTime = sample_time_;
            ts.mFlags = kAudioTimeStampSampleTimeValid;
            if (AudioUnitRender(au_, &flags, &ts, 0, n, &abl.list) != noErr) return false;
            sample_time_ += n;
            const auto* l = static_cast<const float*>(bufs[0].mData);
            const auto* r = static_cast<const float*>(bufs[1].mData);
            float* o = stereo + static_cast<size_t>(done) * 2u;
            for (uint32_t i = 0; i < n; ++i) {
                o[i * 2 + 0] = std::clamp(l[i], -1.0f, 1.0f);
                o[i * 2 + 1] = std::clamp(r[i], -1.0f, 1.0f);
            }
            done += n;
        }
        return true;
    }

private:
    bool Fail(const char* what, OSStatus st) {
        std::fprintf(stderr, "[audio] espacial: AUSpatialMixer unavailable (%s, %d): staying on the flat stereo mix\n",
                     what, static_cast<int>(st));
        if (au_) {
            AudioComponentInstanceDispose(au_);
            au_ = nullptr;
        }
        return false;
    }

    // The mixer pulls its input: de-interleaves the slice Render() is working on.
    static OSStatus InputProc(void* ref, AudioUnitRenderActionFlags* /*flags*/, const AudioTimeStamp* /*ts*/,
                              UInt32 /*bus*/, UInt32 frames, AudioBufferList* data) {
        auto* self = static_cast<Renderer*>(ref);
        const uint32_t avail = std::min<uint32_t>(frames, self->src_frames_);
        float* ch[8] = {};
        for (UInt32 c = 0; c < 8; ++c) {
            if (c >= data->mNumberBuffers) {
                ch[c] = nullptr;
                continue;
            }
            AudioBuffer& b = data->mBuffers[c];
            if (!b.mData) b.mData = &self->in_planar_[static_cast<size_t>(c) * kMaxSlice];
            b.mDataByteSize = frames * 4u;
            ch[c] = static_cast<float*>(b.mData);
        }
        for (UInt32 c = 0; c < 8; ++c) {
            if (!ch[c]) continue;
            for (uint32_t i = 0; i < avail; ++i) ch[c][i] = self->src_[i * 8u + c];
            for (uint32_t i = avail; i < frames; ++i) ch[c][i] = 0.0f;
        }
        if (self->fold_lfe_ && ch[0] && ch[1] && ch[3]) {
            for (uint32_t i = 0; i < frames; ++i) {
                const float lfe = ch[3][i] * kLfeToFronts;
                ch[0][i] += lfe;
                ch[1][i] += lfe;
                ch[3][i] = 0.0f;
            }
        }
        return noErr;
    }

    AudioUnit au_ = nullptr;
    UInt32 output_type_ = 0;
    bool fold_lfe_ = false;
    double sample_time_ = 0.0;
    const float* src_ = nullptr;
    uint32_t src_frames_ = 0;
    std::vector<float> in_planar_;  // 8 x kMaxSlice, when the mixer hands us no buffers
    std::vector<float> out_planar_; // 2 x kMaxSlice
};

// Anything in the mix beyond FL/FR: centre, LFE, surrounds (3D sources always reach them).
// Returns the channels that carry it as a bitmask (bit c = channel c of the 8-channel mix).
uint32_t SurroundChannels(const float* surround8, uint32_t frames) {
    constexpr float kFloor = 1e-5f; // -100 dB
    uint32_t mask = 0;
    for (uint32_t i = 0; i < frames; ++i) {
        const float* s = &surround8[i * 8u];
        for (uint32_t c = 2; c < 8; ++c) {
            if (std::fabs(s[c]) > kFloor) mask |= 1u << c;
        }
    }
    return mask;
}

void FoldBed(const float* surround8, float* out, uint32_t frames, uint32_t channels) {
    if (channels == 8) {
        for (uint32_t i = 0; i < frames * 8; ++i) {
            out[i] = std::clamp(surround8[i], -1.0f, 1.0f);
        }
    } else if (channels == 6) {
        // Downmix 7.1 -> 5.1 (fold Lb/Rb into Ls/Rs)
        for (uint32_t i = 0; i < frames; ++i) {
            const float* s = &surround8[i * 8];
            out[i * 6 + 0] = std::clamp(s[0], -1.0f, 1.0f);
            out[i * 6 + 1] = std::clamp(s[1], -1.0f, 1.0f);
            out[i * 6 + 2] = std::clamp(s[2], -1.0f, 1.0f);
            out[i * 6 + 3] = std::clamp(s[3], -1.0f, 1.0f);
            out[i * 6 + 4] = std::clamp(s[4] + 0.707f * s[6], -1.0f, 1.0f);
            out[i * 6 + 5] = std::clamp(s[5] + 0.707f * s[7], -1.0f, 1.0f);
        }
    } else {
        // Downmix 7.1 -> Stereo
        for (uint32_t i = 0; i < frames; ++i) {
            const float* s = &surround8[i * 8];
            const float l = s[0] + 0.707f * s[2] + 0.707f * s[4] + 0.707f * s[6];
            const float r = s[1] + 0.707f * s[2] + 0.707f * s[5] + 0.707f * s[7];
            out[i * 2 + 0] = std::clamp(l, -1.0f, 1.0f);
            out[i * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
        }
    }
}

SpatialStage::SpatialStage() = default;
SpatialStage::~SpatialStage() = default;

bool SpatialStage::Create(double sample_rate, uint32_t output_type, uint32_t max_frames) {
    auto r = std::make_unique<Renderer>();
    if (!r->Create(sample_rate, output_type)) return false;
    renderer_ = std::move(r);
    want_ = seen_ = output_type;
    hold_frames_ = static_cast<uint32_t>(10.0 * sample_rate);
    Reserve(max_frames);
    return true;
}

void SpatialStage::Reserve(uint32_t frames) { out_.resize(std::max(out_.size(), size_t{frames} * 2)); }

uint32_t SpatialStage::OutputType() const { return renderer_->OutputType(); }

SpatialStage::Event SpatialStage::Process(const float* bed, float* out, uint32_t frames, bool keep) {
    Event event = Event::None;
    if (want_ != seen_) { // one try per change: a refused type keeps the old one
        seen_ = want_;
        if (renderer_->SetOutputType(want_) && announced_) event = Event::OutputChanged;
    }
    const bool was_active = active_;
    if (!was_active) renderer_->Reset(); // no tail of the previous time it played
    float* sp = out_.data();
    if (!renderer_->Render(bed, sp, frames)) {
        failed_ = true;
        active_ = false;
        std::fprintf(stderr, "[audio] espacial: AUSpatialMixer failed to render: staying on the flat stereo mix\n");
        return Event::None;
    }
    g_spatial_frames.fetch_add(frames, std::memory_order_relaxed);
    if (!was_active) {
        active_ = true;
        if (!announced_) {
            announced_ = true;
            event = Event::Activated;
        }
    }
    if (keep) hold_ = hold_frames_;
    else hold_ = hold_ > frames ? hold_ - frames : 0;
    const bool ending = hold_ == 0;
    if (was_active && !ending) {
        std::memcpy(out, sp, static_cast<size_t>(frames) * 2u * sizeof(float));
    } else {
        const float g0 = was_active ? 1.0f : 0.0f, g1 = ending ? 0.0f : 1.0f;
        for (uint32_t i = 0; i < frames; ++i) {
            const float g = g0 + (g1 - g0) * static_cast<float>(i + 1) / static_cast<float>(frames);
            out[i * 2 + 0] = sp[i * 2 + 0] * g + out[i * 2 + 0] * (1.0f - g);
            out[i * 2 + 1] = sp[i * 2 + 1] * g + out[i * 2 + 1] * (1.0f - g);
        }
    }
    if (ending) active_ = false;
    return event;
}

} // namespace macky::host_audio
