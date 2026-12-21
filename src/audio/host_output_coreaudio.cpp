// Host audio output over the CoreAudio HAL (see the header): AUHAL output units bound to one device.

#include "macky/audio/host_output.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <mutex>

namespace macky::host_audio {

namespace {

constexpr AudioObjectPropertyAddress Addr(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return {sel, scope, kAudioObjectPropertyElementMain};
}

template <class T> bool Get(AudioObjectID obj, AudioObjectPropertyAddress a, T& out) {
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(obj, &a, 0, nullptr, &size, &out) == noErr;
}

std::string GetString(AudioObjectID obj, AudioObjectPropertyAddress a) {
    CFStringRef s = nullptr;
    if (!Get(obj, a, s) || !s) return {};
    char buf[512];
    const bool ok = CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
    CFRelease(s);
    return ok ? buf : "";
}

uint32_t OutputChannels(AudioObjectID dev) {
    const auto a = Addr(kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) != noErr || size < sizeof(UInt32)) return 0;
    std::vector<uint8_t> bytes(size);
    auto* list = reinterpret_cast<AudioBufferList*>(bytes.data());
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, list) != noErr) return 0;
    uint32_t n = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) n += list->mBuffers[i].mNumberChannels;
    return n;
}

bool Describe(AudioObjectID id, Device& d) {
    d.id = id;
    d.channels = OutputChannels(id);
    if (d.channels == 0) return false; // input only
    UInt32 hidden = 0;
    if (Get(id, Addr(kAudioDevicePropertyIsHidden), hidden) && hidden) return false;
    d.uid = GetString(id, Addr(kAudioDevicePropertyDeviceUID));
    d.name = GetString(id, Addr(kAudioObjectPropertyName));
    Float64 rate = 0;
    if (Get(id, Addr(kAudioDevicePropertyNominalSampleRate), rate) && rate >= 1) d.rate = static_cast<uint32_t>(rate + 0.5);
    UInt32 v = 0;
    if (Get(id, Addr(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput), v)) d.latency_frames = v;
    if (Get(id, Addr(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput), v)) d.latency_frames += v;
    if (Get(id, Addr(kAudioDevicePropertyBufferFrameSize), v) && v) d.io_frames = v;
    UInt32 transport = 0;
    Get(id, Addr(kAudioDevicePropertyTransportType), transport);
    switch (transport) {
        case kAudioDeviceTransportTypeBuiltIn: {
            UInt32 source = 0;
            const bool hp = Get(id, Addr(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput), source) && source == 'hdpn';
            d.form = hp ? FormFactor::Headphones : FormFactor::Speakers;
            break;
        }
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE: d.form = FormFactor::Headphones; break;
        case kAudioDeviceTransportTypeHDMI:
        case kAudioDeviceTransportTypeDisplayPort: d.form = FormFactor::Digital; break;
        case kAudioDeviceTransportTypeAirPlay: d.form = FormFactor::Remote; break;
        case kAudioDeviceTransportTypeUSB: d.form = FormFactor::Speakers; break;
        default: d.form = FormFactor::Unknown; break;
    }
    return !d.uid.empty();
}

// AudioChannelLabel of each output channel, in device order; empty when the device does not say.
std::vector<uint32_t> SpeakerLabels(AudioObjectID dev) {
    const auto a = Addr(kAudioDevicePropertyPreferredChannelLayout, kAudioObjectPropertyScopeOutput);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) != noErr || size < sizeof(AudioChannelLayout)) return {};
    std::vector<uint8_t> bytes(size);
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, bytes.data()) != noErr) return {};
    auto* l = reinterpret_cast<AudioChannelLayout*>(bytes.data());
    if (l->mChannelLayoutTag != kAudioChannelLayoutTag_UseChannelDescriptions) {
        const bool bitmap = l->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelBitmap;
        const UInt32 key = bitmap ? static_cast<UInt32>(l->mChannelBitmap) : l->mChannelLayoutTag;
        const auto prop = bitmap ? kAudioFormatProperty_ChannelLayoutForBitmap : kAudioFormatProperty_ChannelLayoutForTag;
        if (AudioFormatGetPropertyInfo(prop, sizeof key, &key, &size) != noErr || size < sizeof(AudioChannelLayout)) return {};
        std::vector<uint8_t> full(size);
        if (AudioFormatGetProperty(prop, sizeof key, &key, &size, full.data()) != noErr) return {};
        bytes.swap(full);
        l = reinterpret_cast<AudioChannelLayout*>(bytes.data());
    }
    std::vector<uint32_t> out;
    for (UInt32 i = 0; i < l->mNumberChannelDescriptions; ++i) out.push_back(l->mChannelDescriptions[i].mChannelLabel);
    return out;
}

class HalStream final : public Stream {
public:
    static std::unique_ptr<Stream> Open(const Device& dev, uint32_t rate, uint32_t channels, RenderFn render, std::string* error) {
        auto s = std::unique_ptr<HalStream>(new HalStream);
        s->render_ = std::move(render);
        s->channels_ = channels;
        auto fail = [&](const char* what, OSStatus st) -> std::unique_ptr<Stream> {
            if (error) *error = std::string(what) + ": OSStatus " + std::to_string(st);
            return nullptr;
        };
        AudioComponentDescription cd{kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(nullptr, &cd);
        if (!comp) return fail("no HAL output unit", -1);
        OSStatus st = AudioComponentInstanceNew(comp, &s->au_); // output is enabled and input disabled by default
        if (st) return fail("AudioComponentInstanceNew", st);
        AudioDeviceID id = dev.id;
        st = AudioUnitSetProperty(s->au_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &id, sizeof id);
        if (st) return fail("CurrentDevice", st);
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate; // AUHAL converts when the device runs at another rate
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagsNativeEndian;
        f.mChannelsPerFrame = channels;
        f.mBitsPerChannel = 32;
        f.mFramesPerPacket = 1;
        f.mBytesPerFrame = f.mBytesPerPacket = 4 * channels;
        st = AudioUnitSetProperty(s->au_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
        if (st) return fail("StreamFormat", st);
        if (channels > 2) {
            const std::vector<int32_t> map = SpeakerMap(SpeakerLabels(dev.id), dev.channels, channels);
            st = AudioUnitSetProperty(s->au_, kAudioOutputUnitProperty_ChannelMap, kAudioUnitScope_Input, 0, map.data(),
                                      static_cast<UInt32>(map.size() * sizeof(SInt32)));
            if (st) return fail("ChannelMap", st);
        }
        AURenderCallbackStruct cb{&HalStream::Render, s.get()};
        st = AudioUnitSetProperty(s->au_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
        if (st) return fail("SetRenderCallback", st);
        st = AudioUnitInitialize(s->au_);
        if (st) return fail("AudioUnitInitialize", st);
        s->ready_ = true;
        return s;
    }
    ~HalStream() override {
        Stop();
        if (ready_) AudioUnitUninitialize(au_);
        if (au_) AudioComponentInstanceDispose(au_);
    }
    bool Start() override { return AudioOutputUnitStart(au_) == noErr; }
    void Stop() override { if (au_) AudioOutputUnitStop(au_); }

private:
    HalStream() = default;
    static OSStatus Render(void* self, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* io) {
        auto* s = static_cast<HalStream*>(self);
        if (!io || io->mNumberBuffers == 0) return noErr;
        const UInt32 fit = io->mBuffers[0].mDataByteSize / (4 * s->channels_);
        s->render_(static_cast<float*>(io->mBuffers[0].mData), std::min(frames, fit));
        return noErr;
    }
    AudioUnit au_ = nullptr;
    bool ready_ = false;
    uint32_t channels_ = 2;
    RenderFn render_;
};

class CoreAudioOutput final : public Output {
public:
    CoreAudioOutput() : queue_(dispatch_queue_create("com.mackygames.audio-devices", DISPATCH_QUEUE_SERIAL)) {}
    ~CoreAudioOutput() override {
        SetListener({});
        dispatch_release(queue_);
    }
    std::vector<Device> Devices() override {
        const auto a = Addr(kAudioHardwarePropertyDevices);
        UInt32 size = 0;
        std::vector<Device> out;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr) return out;
        std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, ids.data()) != noErr) return out;
        ids.resize(size / sizeof(AudioObjectID));
        for (AudioObjectID id : ids) {
            Device d;
            if (Describe(id, d)) out.push_back(std::move(d));
        }
        return out;
    }
    uint32_t DefaultDevice() override {
        AudioObjectID id = kAudioObjectUnknown;
        return Get(kAudioObjectSystemObject, Addr(kAudioHardwarePropertyDefaultOutputDevice), id) ? id : 0;
    }
    std::unique_ptr<Stream> Open(const Device& dev, uint32_t rate, uint32_t channels, RenderFn render, std::string* error) override {
        return HalStream::Open(dev, rate, channels, std::move(render), error);
    }
    void SetListener(std::function<void()> changed) override {
        static constexpr AudioObjectPropertySelector kSel[] = {kAudioHardwarePropertyDefaultOutputDevice, kAudioHardwarePropertyDevices};
        if (block_) {
            for (auto sel : kSel) {
                const auto a = Addr(sel);
                AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &a, queue_, block_);
            }
            dispatch_sync(queue_, ^{}); // a notification already running ends before the callback goes away
            Block_release(block_);
            block_ = nullptr;
        }
        if (!changed) return;
        auto fn = std::make_shared<std::function<void()>>(std::move(changed));
        block_ = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { (*fn)(); });
        for (auto sel : kSel) {
            const auto a = Addr(sel);
            AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &a, queue_, block_);
        }
    }

private:
    dispatch_queue_t queue_;
    AudioObjectPropertyListenerBlock block_ = nullptr;
};

} // namespace

std::shared_ptr<Output> CreateCoreAudioOutput() { return std::make_shared<CoreAudioOutput>(); }

} // namespace macky::host_audio
