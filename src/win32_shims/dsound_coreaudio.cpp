#include "macky/dsound.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace macky {

namespace {

uint32_t QueryDefaultOutputChannels() {
    AudioDeviceID device_id = kAudioObjectUnknown;
    UInt32 size = sizeof(device_id);
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, &device_id) != noErr ||
        device_id == kAudioObjectUnknown) {
        return 2;
    }

    AudioObjectPropertyAddress stream_addr{
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 prop_size = 0;
    if (AudioObjectGetPropertyDataSize(device_id, &stream_addr, 0, nullptr, &prop_size) != noErr || prop_size == 0) {
        return 2;
    }

    std::vector<uint8_t> buf(prop_size);
    auto* list = reinterpret_cast<AudioBufferList*>(buf.data());
    if (AudioObjectGetPropertyData(device_id, &stream_addr, 0, nullptr, &prop_size, list) != noErr) {
        return 2;
    }

    uint32_t total_channels = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
        total_channels += list->mBuffers[i].mNumberChannels;
    }

    if (total_channels >= 8) return 8;
    if (total_channels >= 6) return 6;
    return 2;
}

struct ListenerState {
    D3DVECTOR pos{0.0f, 0.0f, 0.0f};
    D3DVECTOR front{0.0f, 0.0f, 1.0f};
    D3DVECTOR top{0.0f, 1.0f, 0.0f};
    float distance_factor = 1.0f;
    float rolloff_factor = 1.0f;
};

struct Source3DState {
    bool enabled = false;
    DWORD mode = DS3DMODE_NORMAL;
    D3DVECTOR pos{0.0f, 0.0f, 0.0f};
    float min_distance = 1.0f;
    float max_distance = 1000.0f;
};

D3DVECTOR NormalizeVec(D3DVECTOR v) {
    const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len < 1e-6f) return {0.0f, 0.0f, 1.0f};
    return {v.x / len, v.y / len, v.z / len};
}

D3DVECTOR CrossVec(D3DVECTOR a, D3DVECTOR b) {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

float DotVec(D3DVECTOR a, D3DVECTOR b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

class CoreAudioMixer;

class DirectSoundBufferImpl final : public IDirectSoundBuffer, public IDirectSound3DBuffer, public IDirectSound3DListener {
public:
    DirectSoundBufferImpl(CoreAudioMixer* mixer, const WAVEFORMATEX& fmt, DWORD size_bytes, bool primary, bool ctrl3d)
        : mixer_(mixer), format_(fmt), buffer_(size_bytes, 0), is_primary_(primary) {
        src3d_.enabled = ctrl3d;
    }

    ~DirectSoundBufferImpl() override;

    HRESULT Lock(DWORD offset, DWORD bytes, void** audio_ptr1, DWORD* audio_bytes1, void** audio_ptr2, DWORD* audio_bytes2, DWORD /*flags*/) override {
        if (buffer_.empty() || !audio_ptr1 || !audio_bytes1) {
            return DSERR_INVALIDPARAM;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const DWORD total = static_cast<DWORD>(buffer_.size());
        const DWORD off = offset % total;
        const DWORD len = std::min(bytes, total);
        const DWORD first = std::min(len, total - off);
        *audio_ptr1 = buffer_.data() + off;
        *audio_bytes1 = first;

        if (audio_ptr2 && audio_bytes2) {
            if (len > first) {
                *audio_ptr2 = buffer_.data();
                *audio_bytes2 = len - first;
            } else {
                *audio_ptr2 = nullptr;
                *audio_bytes2 = 0;
            }
        }
        return DS_OK;
    }

    HRESULT Unlock(void* /*audio_ptr1*/, DWORD /*audio_bytes1*/, void* /*audio_ptr2*/, DWORD /*audio_bytes2*/) override {
        return DS_OK;
    }

    HRESULT Play(DWORD /*reserved1*/, DWORD /*priority*/, DWORD flags) override {
        looping_.store((flags & DSBPLAY_LOOPING) != 0);
        if (!playing_.exchange(true)) {
            std::lock_guard<std::mutex> lock(mutex_);
            play_start_time_ = std::chrono::steady_clock::now();
            play_start_byte_ = play_byte_pos_;
        }
        return DS_OK;
    }

    HRESULT Stop() override {
        if (playing_.exchange(false)) {
            std::lock_guard<std::mutex> lock(mutex_);
            play_start_byte_ = play_byte_pos_;
        }
        return DS_OK;
    }

    HRESULT SetVolume(LONG volume_hundredths_db) override {
        const float db = static_cast<float>(std::clamp<LONG>(volume_hundredths_db, -10000, 0)) / 100.0f;
        gain_.store(db <= -99.0f ? 0.0f : std::pow(10.0f, db / 20.0f));
        return DS_OK;
    }

    HRESULT SetPan(LONG pan_hundredths_db) override {
        pan_.store(std::clamp(static_cast<float>(pan_hundredths_db) / 10000.0f, -1.0f, 1.0f));
        return DS_OK;
    }

    HRESULT SetFrequency(DWORD frequency) override {
        if (frequency == 0) {
            return DSERR_INVALIDPARAM;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        format_.nSamplesPerSec = frequency;
        return DS_OK;
    }

    HRESULT SetCurrentPosition(DWORD new_position) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!buffer_.empty()) {
            play_byte_pos_ = new_position % buffer_.size();
            const uint32_t align = format_.nBlockAlign ? format_.nBlockAlign : 4u;
            play_frame_pos_ = static_cast<double>(play_byte_pos_ / align);
            play_start_byte_ = play_byte_pos_;
            play_start_time_ = std::chrono::steady_clock::now();
        }
        return DS_OK;
    }

    HRESULT GetCurrentPosition(DWORD* current_play_cursor, DWORD* current_write_cursor) override {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t pos = play_byte_pos_;
        const size_t total = buffer_.size();
        const uint32_t align = format_.nBlockAlign ? format_.nBlockAlign : 4u;
        const uint32_t bps = format_.nAvgBytesPerSec ? format_.nAvgBytesPerSec : 176400u;
        if (playing_.load() && total > 0) {
            const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - play_start_time_).count();
            if (elapsed_ns > 0) {
                const uint64_t adv_bytes = ((static_cast<uint64_t>(elapsed_ns) * bps) / 1000000000ull / align) * align;
                const uint64_t wall_pos = play_start_byte_ + adv_bytes;
                const size_t wrapped = looping_.load() ? static_cast<size_t>(wall_pos % total)
                                                       : static_cast<size_t>(std::min<uint64_t>(wall_pos, total));
                if (wrapped > pos || looping_.load()) {
                    pos = wrapped;
                }
            }
        }
        size_t write_pos = pos;
        if (total > 0) {
            const size_t lead = std::min<size_t>(total / 4u, ((bps / 50u) / align) * align);
            write_pos = (pos + (lead > 0 ? lead : align)) % total;
        }
        if (current_play_cursor) *current_play_cursor = static_cast<DWORD>(pos);
        if (current_write_cursor) *current_write_cursor = static_cast<DWORD>(write_pos);
        return DS_OK;
    }

    HRESULT GetStatus(DWORD* status) override {
        if (!status) return DSERR_INVALIDPARAM;
        DWORD s = 0;
        if (playing_.load()) {
            s |= DSBSTATUS_PLAYING;
            if (looping_.load()) {
                s |= DSBSTATUS_LOOPING;
            }
        }
        *status = s;
        return DS_OK;
    }

    IDirectSound3DBuffer* As3DBuffer() override { return this; }
    IDirectSound3DListener* As3DListener() override { return this; }

    HRESULT SetPosition(float x, float y, float z, DWORD apply) override;
    HRESULT SetVelocity(float /*x*/, float /*y*/, float /*z*/, DWORD /*apply*/) override { return DS_OK; }
    HRESULT SetMinDistance(float min_distance, DWORD /*apply*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        src3d_.min_distance = std::max(0.01f, min_distance);
        return DS_OK;
    }
    HRESULT SetMaxDistance(float max_distance, DWORD /*apply*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        src3d_.max_distance = std::max(0.01f, max_distance);
        return DS_OK;
    }
    HRESULT SetMode(DWORD mode, DWORD /*apply*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        src3d_.mode = mode;
        return DS_OK;
    }

    HRESULT SetOrientation(float xf, float yf, float zf, float xt, float yt, float zt, DWORD apply) override;
    HRESULT SetDistanceFactor(float distance_factor, DWORD apply) override;
    HRESULT SetRolloffFactor(float rolloff_factor, DWORD apply) override;
    HRESULT CommitDeferredSettings() override;

    void Release() override {
        delete this;
    }

    // Mixes into 8-channel 7.1 surround: [0]=FL, [1]=FR, [2]=C, [3]=LFE, [4]=Ls, [5]=Rs, [6]=Lb, [7]=Rb
    void MixIntoSurround8(float* out_8ch, uint32_t frame_count, uint32_t output_rate, const ListenerState& listener) {
        if (is_primary_ || !playing_.load() || buffer_.empty() || format_.nBlockAlign == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const float base_gain = gain_.load();
        const float pan = pan_.load();

        float ch_gain[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        if (src3d_.enabled && src3d_.mode != DS3DMODE_DISABLE) {
            D3DVECTOR rel = src3d_.pos;
            if (src3d_.mode == DS3DMODE_NORMAL) {
                rel.x -= listener.pos.x;
                rel.y -= listener.pos.y;
                rel.z -= listener.pos.z;
            }
            const float dist = std::sqrt(rel.x * rel.x + rel.y * rel.y + rel.z * rel.z) * listener.distance_factor;
            float atten = 1.0f;
            if (dist > src3d_.min_distance) {
                const float clamped = std::min(dist, src3d_.max_distance);
                atten = src3d_.min_distance / (src3d_.min_distance + listener.rolloff_factor * (clamped - src3d_.min_distance));
            }
            const D3DVECTOR dir = NormalizeVec(rel);
            const D3DVECTOR fwd = NormalizeVec(listener.front);
            const D3DVECTOR up = NormalizeVec(listener.top);
            const D3DVECTOR right = NormalizeVec(CrossVec(up, fwd));

            const float x_pan = DotVec(dir, right); // -1 left .. +1 right
            const float z_fwd = DotVec(dir, fwd);   // +1 front .. -1 back

            const float front_w = std::clamp(z_fwd, 0.0f, 1.0f);
            const float side_w = 1.0f - std::abs(z_fwd);
            const float back_w = std::clamp(-z_fwd, 0.0f, 1.0f);

            const float left_w = std::clamp((1.0f - x_pan) * 0.5f, 0.0f, 1.0f);
            const float right_w = std::clamp((1.0f + x_pan) * 0.5f, 0.0f, 1.0f);

            const float total_g = base_gain * atten;
            ch_gain[0] = total_g * front_w * left_w;
            ch_gain[1] = total_g * front_w * right_w;
            ch_gain[2] = total_g * front_w * (1.0f - std::abs(x_pan)) * 0.5f;
            ch_gain[3] = total_g * 0.25f;
            ch_gain[4] = total_g * side_w * left_w;
            ch_gain[5] = total_g * side_w * right_w;
            ch_gain[6] = total_g * back_w * left_w;
            ch_gain[7] = total_g * back_w * right_w;
        } else {
            ch_gain[0] = base_gain * (pan > 0.0f ? (1.0f - pan) : 1.0f);
            ch_gain[1] = base_gain * (pan < 0.0f ? (1.0f + pan) : 1.0f);
        }

        const double step = static_cast<double>(format_.nSamplesPerSec) / static_cast<double>(output_rate);
        const size_t total_frames = buffer_.size() / format_.nBlockAlign;
        if (total_frames == 0) return;

        for (uint32_t i = 0; i < frame_count; ++i) {
            const size_t frame_idx = static_cast<size_t>(play_frame_pos_);
            if (frame_idx >= total_frames) {
                if (looping_.load()) {
                    play_frame_pos_ = std::fmod(play_frame_pos_, static_cast<double>(total_frames));
                } else {
                    playing_.store(false);
                    break;
                }
            }

            const size_t idx = static_cast<size_t>(play_frame_pos_) % total_frames;
            const uint8_t* sample_ptr = buffer_.data() + idx * format_.nBlockAlign;

            float l = 0.0f, r = 0.0f;
            if (format_.wBitsPerSample == 16) {
                int16_t s0 = 0, s1 = 0;
                std::memcpy(&s0, sample_ptr, 2);
                l = static_cast<float>(s0) / 32768.0f;
                if (format_.nChannels >= 2) {
                    std::memcpy(&s1, sample_ptr + 2, 2);
                    r = static_cast<float>(s1) / 32768.0f;
                } else {
                    r = l;
                }
            } else if (format_.wBitsPerSample == 8) {
                l = (static_cast<float>(sample_ptr[0]) - 128.0f) / 128.0f;
                r = (format_.nChannels >= 2) ? ((static_cast<float>(sample_ptr[1]) - 128.0f) / 128.0f) : l;
            }

            const float mono = 0.5f * (l + r);
            if (src3d_.enabled && src3d_.mode != DS3DMODE_DISABLE) {
                for (int c = 0; c < 8; ++c) {
                    out_8ch[i * 8 + c] += mono * ch_gain[c];
                }
            } else {
                out_8ch[i * 8 + 0] += l * ch_gain[0];
                out_8ch[i * 8 + 1] += r * ch_gain[1];
            }

            play_frame_pos_ += step;
            play_byte_pos_ = (static_cast<size_t>(play_frame_pos_) % total_frames) * format_.nBlockAlign;
        }
    }

private:
    CoreAudioMixer* mixer_ = nullptr;
    WAVEFORMATEX format_{};
    std::vector<uint8_t> buffer_;
    bool is_primary_ = false;
    std::atomic<bool> playing_{false};
    std::atomic<bool> looping_{false};
    std::atomic<float> gain_{1.0f};
    std::atomic<float> pan_{0.0f};
    Source3DState src3d_;
    double play_frame_pos_ = 0.0;
    size_t play_byte_pos_ = 0;
    size_t play_start_byte_ = 0;
    std::chrono::steady_clock::time_point play_start_time_{std::chrono::steady_clock::now()};
    std::mutex mutex_;
};

class CoreAudioMixer {
public:
    static constexpr uint32_t kSampleRate = 44100;

    CoreAudioMixer() : output_channels_(QueryDefaultOutputChannels()) {
        AudioStreamBasicDescription desc{};
        desc.mSampleRate = kSampleRate;
        desc.mFormatID = kAudioFormatLinearPCM;
        desc.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        desc.mBitsPerChannel = 32;
        desc.mChannelsPerFrame = output_channels_;
        desc.mFramesPerPacket = 1;
        desc.mBytesPerFrame = output_channels_ * 4;
        desc.mBytesPerPacket = output_channels_ * 4;

        OSStatus st = AudioQueueNewOutput(&desc, AudioQueueCallback, this, nullptr, nullptr, 0, &queue_);
        if (st == noErr && queue_) {
            if (output_channels_ == 8 || output_channels_ == 6) {
                AudioChannelLayout layout{};
                layout.mChannelLayoutTag = (output_channels_ == 8)
                    ? kAudioChannelLayoutTag_MPEG_7_1_A
                    : kAudioChannelLayoutTag_MPEG_5_1_A;
                AudioQueueSetProperty(queue_, kAudioQueueProperty_ChannelLayout, &layout, sizeof(layout));
            }
            const uint32_t byte_sz = 2048 * desc.mBytesPerFrame;
            for (int i = 0; i < 3; ++i) {
                AudioQueueBufferRef buf = nullptr;
                if (AudioQueueAllocateBuffer(queue_, byte_sz, &buf) == noErr && buf) {
                    buf->mAudioDataByteSize = byte_sz;
                    std::memset(buf->mAudioData, 0, byte_sz);
                    AudioQueueEnqueueBuffer(queue_, buf, 0, nullptr);
                }
            }
            AudioQueueStart(queue_, nullptr);
        }
    }

    ~CoreAudioMixer() {
        if (queue_) {
            AudioQueueStop(queue_, true);
            AudioQueueDispose(queue_, true);
            queue_ = nullptr;
        }
    }

    uint32_t OutputChannels() const { return output_channels_; }

    void RegisterBuffer(DirectSoundBufferImpl* buf) {
        std::lock_guard<std::mutex> lock(list_mutex_);
        buffers_.push_back(buf);
    }

    void UnregisterBuffer(DirectSoundBufferImpl* buf) {
        std::lock_guard<std::mutex> lock(list_mutex_);
        buffers_.erase(std::remove(buffers_.begin(), buffers_.end(), buf), buffers_.end());
    }

    void UpdateListener(const ListenerState& state) {
        std::lock_guard<std::mutex> lock(listener_mutex_);
        listener_ = state;
    }

    ListenerState GetListener() {
        std::lock_guard<std::mutex> lock(listener_mutex_);
        return listener_;
    }

private:
    static void AudioQueueCallback(void* user_data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
        auto* self = static_cast<CoreAudioMixer*>(user_data);
        const uint32_t frame_bytes = self->output_channels_ * 4;
        const uint32_t frames = buffer->mAudioDataBytesCapacity / frame_bytes;
        auto* out = static_cast<float*>(buffer->mAudioData);

        std::vector<float> surround8(frames * 8, 0.0f);
        const ListenerState listener = self->GetListener();

        {
            std::lock_guard<std::mutex> lock(self->list_mutex_);
            for (auto* b : self->buffers_) {
                b->MixIntoSurround8(surround8.data(), frames, kSampleRate, listener);
            }
        }

        if (self->output_channels_ == 8) {
            for (uint32_t i = 0; i < frames * 8; ++i) {
                out[i] = std::clamp(surround8[i], -1.0f, 1.0f);
            }
        } else if (self->output_channels_ == 6) {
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

        buffer->mAudioDataByteSize = frames * frame_bytes;
        AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
    }

    uint32_t output_channels_ = 2;
    AudioQueueRef queue_ = nullptr;
    std::mutex list_mutex_;
    std::vector<DirectSoundBufferImpl*> buffers_;
    std::mutex listener_mutex_;
    ListenerState listener_;
};

DirectSoundBufferImpl::~DirectSoundBufferImpl() {
    if (mixer_) {
        mixer_->UnregisterBuffer(this);
    }
}

HRESULT DirectSoundBufferImpl::SetPosition(float x, float y, float z, DWORD /*apply*/) {
    if (is_primary_ && mixer_) {
        ListenerState st = mixer_->GetListener();
        st.pos = {x, y, z};
        mixer_->UpdateListener(st);
        return DS_OK;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    src3d_.pos = {x, y, z};
    return DS_OK;
}

HRESULT DirectSoundBufferImpl::SetOrientation(float xf, float yf, float zf, float xt, float yt, float zt, DWORD /*apply*/) {
    if (mixer_) {
        ListenerState st = mixer_->GetListener();
        st.front = {xf, yf, zf};
        st.top = {xt, yt, zt};
        mixer_->UpdateListener(st);
    }
    return DS_OK;
}

HRESULT DirectSoundBufferImpl::SetDistanceFactor(float distance_factor, DWORD /*apply*/) {
    if (mixer_) {
        ListenerState st = mixer_->GetListener();
        st.distance_factor = distance_factor;
        mixer_->UpdateListener(st);
    }
    return DS_OK;
}

HRESULT DirectSoundBufferImpl::SetRolloffFactor(float rolloff_factor, DWORD /*apply*/) {
    if (mixer_) {
        ListenerState st = mixer_->GetListener();
        st.rolloff_factor = rolloff_factor;
        mixer_->UpdateListener(st);
    }
    return DS_OK;
}

HRESULT DirectSoundBufferImpl::CommitDeferredSettings() {
    return DS_OK;
}

class DirectSoundImpl final : public IDirectSound {
public:
    DirectSoundImpl() : mixer_(std::make_unique<CoreAudioMixer>()) {
        const uint32_t ch = mixer_->OutputChannels();
        speaker_config_ = (ch >= 8) ? DSSPEAKER_7POINT1 : (ch >= 6 ? DSSPEAKER_5POINT1 : DSSPEAKER_STEREO);
    }

    HRESULT SetCooperativeLevel(void* /*hwnd*/, DWORD /*level*/) override {
        return DS_OK;
    }

    HRESULT CreateSoundBuffer(const DSBUFFERDESC* desc, IDirectSoundBuffer** pp_dsb, void* /*unk_outer*/) override {
        if (!desc || !pp_dsb) {
            return DSERR_INVALIDPARAM;
        }
        const bool is_primary = (desc->dwFlags & DSBCAPS_PRIMARYBUFFER) != 0;
        const bool ctrl3d = (desc->dwFlags & DSBCAPS_CTRL3D) != 0;
        WAVEFORMATEX fmt{};
        if (desc->lpwfxFormat) {
            fmt = *desc->lpwfxFormat;
        } else {
            fmt.wFormatTag = 1;
            fmt.nChannels = 2;
            fmt.nSamplesPerSec = 44100;
            fmt.wBitsPerSample = 16;
            fmt.nBlockAlign = 4;
            fmt.nAvgBytesPerSec = 44100 * 4;
        }
        const DWORD size = is_primary ? 4096u : desc->dwBufferBytes;
        auto* buf = new DirectSoundBufferImpl(mixer_.get(), fmt, size, is_primary, ctrl3d);
        mixer_->RegisterBuffer(buf);
        *pp_dsb = buf;
        return DS_OK;
    }

    HRESULT SetSpeakerConfig(DWORD speaker_config) override {
        speaker_config_ = speaker_config;
        return DS_OK;
    }

    HRESULT GetSpeakerConfig(DWORD* speaker_config) override {
        if (!speaker_config) return DSERR_INVALIDPARAM;
        *speaker_config = speaker_config_;
        return DS_OK;
    }

    HRESULT GetCaps(DSCAPS* caps) override {
        if (!caps) return DSERR_INVALIDPARAM;
        std::memset(caps, 0, sizeof(DSCAPS));
        caps->dwSize = sizeof(DSCAPS);
        caps->dwMinSecondarySampleRate = 8000;
        caps->dwMaxSecondarySampleRate = 192000;
        caps->dwPrimaryBuffers = 1;
        caps->dwMaxHwMixingAllBuffers = 64;
        caps->dwFreeHwMixingAllBuffers = 64;
        return DS_OK;
    }

    void Release() override {
        delete this;
    }

private:
    std::unique_ptr<CoreAudioMixer> mixer_;
    DWORD speaker_config_ = DSSPEAKER_7POINT1;
};

} // namespace

HRESULT DirectSoundCreate(const void* /*guid_device*/, IDirectSound** pp_ds, void* /*unk_outer*/) {
    if (!pp_ds) {
        return DSERR_INVALIDPARAM;
    }
    *pp_ds = new DirectSoundImpl();
    return DS_OK;
}

} // namespace macky
