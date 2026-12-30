#include "macky/dsound.hpp"

#include "macky/audio/spatial.hpp"
#include "macky/dev_console.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace macky {

using host_audio::BuildChannelTaps;
using host_audio::ChannelTap;
using host_audio::DefaultChannelMask;
using host_audio::DefaultOutputDevice;
using host_audio::OutputDeviceName;
using host_audio::SpatialMode;
using host_audio::SpatialOutputName;
using host_audio::SpatialOutputTypeOf;
using host_audio::SurroundChannels;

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

// DirectSound levels are attenuations in hundredths of a decibel; DSBVOLUME_MIN and a fully
// panned side are silence, not -100 dB.
float AttenuationToGain(LONG hundredths_db) {
    if (hundredths_db <= DSBVOLUME_MIN) return 0.0f;
    if (hundredths_db >= 0) return 1.0f;
    return std::pow(10.0f, static_cast<float>(hundredths_db) / 2000.0f);
}

// Pan attenuates only the opposite side: +N mutes the left by N/100 dB, -N the right.
void PanToGains(LONG pan, float& left, float& right) {
    left = AttenuationToGain(pan > 0 ? -pan : 0);
    right = AttenuationToGain(pan < 0 ? pan : 0);
}

bool AudioDisabledByEnv() {
    const char* v = std::getenv("MACKY_NO_AUDIO");
    return v && v[0] != '\0' && std::strcmp(v, "0") != 0;
}

// MACKY_DUMP_AUDIO=<file.wav>: diagnostic capture, 16-bit stereo 44.1 kHz.
//   <file.wav>          what the device plays (FIFO drained on the wall clock), i.e. what you hear
//   <file>.virtual.wav  every frame the mixer produced on the guest's virtual clock, uncapped
// plus one stderr line per wall second with the virtual/wall rate, drops and underruns.
class WavDump {
public:
    explicit WavDump(const std::string& path) : f_(std::fopen(path.c_str(), "wb")) {
        if (!f_) return;
        uint8_t hdr[44] = {};
        std::fwrite(hdr, 1, sizeof(hdr), f_);
        Patch();
    }
    ~WavDump() {
        if (!f_) return;
        Patch();
        std::fclose(f_);
    }
    bool Ok() const { return f_ != nullptr; }
    // `channels`-interleaved floats; keeps FL/FR.
    void Write(const float* in, uint32_t frames, uint32_t channels) {
        if (!f_ || frames == 0) return;
        tmp_.resize(static_cast<size_t>(frames) * 2u);
        for (uint32_t i = 0; i < frames; ++i) {
            for (uint32_t c = 0; c < 2; ++c) {
                const float s = std::clamp(in[i * channels + std::min(c, channels - 1u)], -1.0f, 1.0f);
                tmp_[i * 2u + c] = static_cast<int16_t>(std::lrint(s * 32767.0f));
            }
        }
        std::fwrite(tmp_.data(), sizeof(int16_t), tmp_.size(), f_);
        data_bytes_ += frames * 4u;
        if ((data_bytes_ & ~0xFFFFull) != ((data_bytes_ - frames * 4u) & ~0xFFFFull)) Patch();
    }

private:
    void Patch() {
        const long pos = std::ftell(f_);
        auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f_); };
        auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f_); };
        std::fseek(f_, 0, SEEK_SET);
        std::fwrite("RIFF", 1, 4, f_); u32(static_cast<uint32_t>(36u + data_bytes_));
        std::fwrite("WAVEfmt ", 1, 8, f_); u32(16); u16(1); u16(2); u32(44100); u32(44100u * 4u); u16(4); u16(16);
        std::fwrite("data", 1, 4, f_); u32(static_cast<uint32_t>(data_bytes_));
        std::fseek(f_, pos, SEEK_SET);
        std::fflush(f_);
    }
    std::FILE* f_ = nullptr;
    uint64_t data_bytes_ = 0;
    std::vector<int16_t> tmp_;
};

const char* AudioDumpPath() {
    const char* v = std::getenv("MACKY_DUMP_AUDIO");
    return (v && v[0] != '\0') ? v : nullptr;
}

class CoreAudioMixer;

std::atomic<uint64_t> g_host_wait_us{0}; // see DirectSoundHostWaitMicros()
std::atomic<uint64_t> g_dropped_frames{0}; // see DirectSoundDroppedFrames()
std::atomic<uint64_t> g_underruns{0}; // see DirectSoundUnderruns()
std::atomic<int64_t> g_last_pump_us{0};     // see DirectSoundTakeMaxPumpGapMicros()
std::atomic<uint64_t> g_max_pump_gap_us{0};

int64_t SteadyMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A producer call (the guest pumped its clock into the FIFO): the longest real-time gap between two.
void NotePump() {
    const int64_t now = SteadyMicros();
    const int64_t last = g_last_pump_us.exchange(now, std::memory_order_relaxed);
    if (last == 0 || now <= last) return;
    const uint64_t gap = static_cast<uint64_t>(now - last);
    uint64_t cur = g_max_pump_gap_us.load(std::memory_order_relaxed);
    while (gap > cur && !g_max_pump_gap_us.compare_exchange_weak(cur, gap, std::memory_order_relaxed)) {
    }
}
std::atomic<bool> g_dump_device_paused{false}; // see DirectSoundPauseDumpDevice()

class DirectSoundBufferImpl final : public IDirectSoundBuffer, public IDirectSound3DBuffer, public IDirectSound3DListener {
public:
    // `channel_mask` is WAVEFORMATEXTENSIBLE::dwChannelMask, 0 for the default of the channel count.
    DirectSoundBufferImpl(std::shared_ptr<CoreAudioMixer> mixer, const WAVEFORMATEX& fmt, DWORD size_bytes, bool primary, bool ctrl3d,
                          DWORD channel_mask = 0)
        : mixer_(std::move(mixer)), format_(fmt), original_rate_(fmt.nSamplesPerSec), buffer_(size_bytes, 0), is_primary_(primary) {
        src3d_.enabled = ctrl3d;
        if (format_.nChannels > 2) {
            taps_ = BuildChannelTaps(format_.nChannels, channel_mask ? channel_mask : DefaultChannelMask(format_.nChannels));
        }
    }

    ~DirectSoundBufferImpl() override;

    HRESULT Lock(DWORD offset, DWORD bytes, void** audio_ptr1, DWORD* audio_bytes1, void** audio_ptr2, DWORD* audio_bytes2, DWORD flags) override {
        if (buffer_.empty() || !audio_ptr1 || !audio_bytes1) {
            return DSERR_INVALIDPARAM;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const DWORD total = static_cast<DWORD>(buffer_.size());
        if (flags & DSBLOCK_FROMWRITECURSOR) {
            DWORD play = 0;
            CursorsLocked(&play, &offset);
        }
        if (flags & DSBLOCK_ENTIREBUFFER) {
            bytes = total;
        }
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
        if (volume_hundredths_db < DSBVOLUME_MIN || volume_hundredths_db > DSBVOLUME_MAX) {
            return DSERR_INVALIDPARAM;
        }
        volume_.store(volume_hundredths_db);
        gain_.store(AttenuationToGain(volume_hundredths_db));
        return DS_OK;
    }

    HRESULT SetPan(LONG pan_hundredths_db) override {
        if (pan_hundredths_db < DSBPAN_LEFT || pan_hundredths_db > DSBPAN_RIGHT) {
            return DSERR_INVALIDPARAM;
        }
        float l = 1.0f, r = 1.0f;
        PanToGains(pan_hundredths_db, l, r);
        pan_.store(pan_hundredths_db);
        pan_left_.store(l);
        pan_right_.store(r);
        return DS_OK;
    }

    HRESULT SetFrequency(DWORD frequency) override {
        if (frequency == DSBFREQUENCY_ORIGINAL) {
            frequency = original_rate_;
        }
        if (frequency < DSBFREQUENCY_MIN || frequency > DSBFREQUENCY_MAX) {
            return DSERR_INVALIDPARAM;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        format_.nSamplesPerSec = frequency;
        return DS_OK;
    }

    HRESULT GetVolume(LONG* volume_hundredths_db) override {
        if (!volume_hundredths_db) return DSERR_INVALIDPARAM;
        *volume_hundredths_db = volume_.load();
        return DS_OK;
    }

    HRESULT GetPan(LONG* pan_hundredths_db) override {
        if (!pan_hundredths_db) return DSERR_INVALIDPARAM;
        *pan_hundredths_db = pan_.load();
        return DS_OK;
    }

    HRESULT GetFrequency(DWORD* frequency) override {
        if (!frequency) return DSERR_INVALIDPARAM;
        std::lock_guard<std::mutex> lock(mutex_);
        *frequency = format_.nSamplesPerSec;
        return DS_OK;
    }

    HRESULT SetCurrentPosition(DWORD new_position) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!buffer_.empty()) {
            const uint32_t align = format_.nBlockAlign ? format_.nBlockAlign : 4u;
            play_byte_pos_ = ((new_position % buffer_.size()) / align) * align;
            play_frame_pos_ = static_cast<double>(play_byte_pos_ / align);
            play_start_byte_ = play_byte_pos_;
            play_start_time_ = std::chrono::steady_clock::now();
        }
        return DS_OK;
    }

    HRESULT GetCurrentPosition(DWORD* current_play_cursor, DWORD* current_write_cursor) override {
        std::lock_guard<std::mutex> lock(mutex_);
        CursorsLocked(current_play_cursor, current_write_cursor);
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

    // Mixes into 8-channel 7.1 surround: [0]=FL, [1]=FR, [2]=C, [3]=LFE, [4]=Ls, [5]=Rs, [6]=Lb, [7]=Rb.
    // out_8ch == nullptr only advances the play position (output the FIFO had no room for).
    void MixIntoSurround8(float* out_8ch, uint32_t frame_count, uint32_t output_rate, const ListenerState& listener) {
        if (is_primary_ || !playing_.load() || buffer_.empty() || format_.nBlockAlign == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t total_frames = buffer_.size() / format_.nBlockAlign;
        if (total_frames == 0) return;
        const double total = static_cast<double>(total_frames);
        const double step = static_cast<double>(format_.nSamplesPerSec) / static_cast<double>(output_rate);
        const bool looping = looping_.load();

        if (!out_8ch) {
            play_frame_pos_ += step * frame_count;
            if (play_frame_pos_ >= total) {
                if (!looping) {
                    StopAtEndLocked();
                    return;
                }
                play_frame_pos_ = std::fmod(play_frame_pos_, total);
            }
            SyncBytePosLocked(total_frames);
            return;
        }

        const float base_gain = gain_.load();
        float ch_gain[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        const bool spatial = src3d_.enabled && src3d_.mode != DS3DMODE_DISABLE;
        if (spatial) {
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
            ch_gain[0] = base_gain * pan_left_.load();
            ch_gain[1] = base_gain * pan_right_.load();
        }

        for (uint32_t i = 0; i < frame_count; ++i) {
            if (play_frame_pos_ >= total) {
                if (!looping) {
                    StopAtEndLocked();
                    return;
                }
                play_frame_pos_ = std::fmod(play_frame_pos_, total);
            }

            // Linear interpolation between neighbouring source frames (22050 -> 44100, etc.).
            const size_t idx = static_cast<size_t>(play_frame_pos_);
            const float frac = static_cast<float>(play_frame_pos_ - static_cast<double>(idx));
            const size_t next = (idx + 1 < total_frames) ? idx + 1 : (looping ? 0 : idx);
            if (!taps_.empty()) {
                MixMultichannelFrameLocked(idx, next, frac, spatial, base_gain, ch_gain, &out_8ch[i * 8]);
                play_frame_pos_ += step;
                continue;
            }
            float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
            DecodeFrameLocked(idx, l0, r0);
            DecodeFrameLocked(next, l1, r1);
            const float l = l0 + (l1 - l0) * frac;
            const float r = r0 + (r1 - r0) * frac;

            if (spatial) {
                const float mono = 0.5f * (l + r);
                for (int c = 0; c < 8; ++c) {
                    out_8ch[i * 8 + c] += mono * ch_gain[c];
                }
            } else {
                out_8ch[i * 8 + 0] += l * ch_gain[0];
                out_8ch[i * 8 + 1] += r * ch_gain[1];
            }
            play_frame_pos_ += step;
        }
        if (play_frame_pos_ >= total) {
            if (!looping) {
                StopAtEndLocked();
                return;
            }
            play_frame_pos_ = std::fmod(play_frame_pos_, total);
        }
        SyncBytePosLocked(total_frames);
    }

private:
    float DecodeSampleLocked(size_t idx, uint32_t ch) const {
        const uint8_t* p = buffer_.data() + idx * format_.nBlockAlign;
        if (format_.wBitsPerSample == 16) {
            int16_t s = 0;
            std::memcpy(&s, p + ch * 2u, 2);
            return static_cast<float>(s) / 32768.0f;
        }
        if (format_.wBitsPerSample == 8) return (static_cast<float>(p[ch]) - 128.0f) / 128.0f;
        return 0.0f;
    }

    // A frame of a buffer with more than two channels: each channel goes to its speaker (taps_).
    // Pan is a stereo control (DirectSound refuses CTRLPAN on these buffers), so only the volume
    // applies. A 3D buffer hears the average of its non-LFE channels (DirectSound wants them mono).
    void MixMultichannelFrameLocked(size_t idx, size_t next, float frac, bool spatial, float base_gain,
                                    const float* spatial_gain, float* out) const {
        const uint32_t channels = static_cast<uint32_t>(taps_.size());
        if (static_cast<uint32_t>(format_.wBitsPerSample / 8u) * channels > format_.nBlockAlign) return;
        float mono = 0.0f;
        uint32_t mono_n = 0;
        for (uint32_t c = 0; c < channels; ++c) {
            const ChannelTap& t = taps_[c];
            if (t.dest[0] < 0) continue;
            const float s0 = DecodeSampleLocked(idx, c);
            const float s = s0 + (DecodeSampleLocked(next, c) - s0) * frac;
            if (spatial) {
                if (t.dest[0] != 3) { mono += s; ++mono_n; }
                continue;
            }
            for (int k = 0; k < 2 && t.dest[k] >= 0; ++k) out[t.dest[k]] += s * t.weight[k] * base_gain;
        }
        if (spatial && mono_n > 0) {
            mono /= static_cast<float>(mono_n);
            for (int c = 0; c < 8; ++c) out[c] += mono * spatial_gain[c];
        }
    }

    void DecodeFrameLocked(size_t idx, float& l, float& r) const {
        const uint8_t* p = buffer_.data() + idx * format_.nBlockAlign;
        if (format_.wBitsPerSample == 16) {
            int16_t s0 = 0, s1 = 0;
            std::memcpy(&s0, p, 2);
            l = static_cast<float>(s0) / 32768.0f;
            if (format_.nChannels >= 2) {
                std::memcpy(&s1, p + 2, 2);
                r = static_cast<float>(s1) / 32768.0f;
            } else {
                r = l;
            }
        } else if (format_.wBitsPerSample == 8) {
            l = (static_cast<float>(p[0]) - 128.0f) / 128.0f;
            r = (format_.nChannels >= 2) ? ((static_cast<float>(p[1]) - 128.0f) / 128.0f) : l;
        } else {
            l = r = 0.0f;
        }
    }

    void SyncBytePosLocked(size_t total_frames) {
        play_byte_pos_ = (static_cast<size_t>(play_frame_pos_) % total_frames) * format_.nBlockAlign;
    }

    // A one-shot buffer stops after its last sample and rewinds to 0, so the next Play() starts over.
    void StopAtEndLocked() {
        playing_.store(false);
        play_frame_pos_ = 0.0;
        play_byte_pos_ = 0;
        play_start_byte_ = 0;
    }

    void CursorsLocked(DWORD* current_play_cursor, DWORD* current_write_cursor);

    std::shared_ptr<CoreAudioMixer> mixer_;
    WAVEFORMATEX format_{};
    DWORD original_rate_ = 0;
    std::vector<uint8_t> buffer_;
    std::vector<ChannelTap> taps_; // empty for mono and stereo (DecodeFrameLocked)
    bool is_primary_ = false;
    std::atomic<bool> playing_{false};
    std::atomic<bool> looping_{false};
    std::atomic<float> gain_{1.0f};
    std::atomic<float> pan_left_{1.0f};
    std::atomic<float> pan_right_{1.0f};
    std::atomic<LONG> volume_{0};
    std::atomic<LONG> pan_{0};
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
    // Latency budget (what a UI click waits between the game's Play() and the speaker):
    // FIFO level (kPrebufferFrames at a 1.0x guest clock, at most kHighWaterFrames when it runs
    // ahead) + the AudioQueue (3 x kQueueFrames). It was 250-300 ms + 70 ms, and the Sims 2
    // menu clicks lagged audibly; now 50-80 ms + 35 ms.
    static constexpr uint32_t kQueueFrames = 512;      // 3 device buffers of ~11.6 ms
    // External-clock jitter buffer. The guest's virtual clock can run well below real time
    // (0.35x-0.6x while loading), so the FIFO starves. An underrun never cuts hard: it fades
    // out, waits for kPrebufferFrames of audio and fades back in. A small prebuffer means more
    // (clean) gaps while loading at <1x, the price of a responsive menu.
    static constexpr uint32_t kFifoFrames = 6615;       // 150 ms storage (> prebuffer + one step)
    static constexpr uint32_t kPrebufferFrames = 2205;  // 50 ms before (re)starting the device
    static constexpr uint32_t kFadeFrames = 441;        // 10 ms linear ramps at every cut
    // One AdvanceClock() step mixes at most 50 ms. A bigger step means the virtual clock jumped
    // (every guest thread asleep) and the game had no chance to refill its ring: mixing it all
    // would loop stale ring bytes as a buzz. The rest only moves the cursors.
    static constexpr uint32_t kMaxMixStepFrames = 2205;
    static constexpr uint32_t kMixChunkFrames = 512;
    // Backpressure. Whenever the guest threads idle, the virtual clock jumps ahead of real time
    // (1.4x-2.8x in the menu, up to 770x with only the SND thread awake), so the FIFO stayed full
    // and the rest was skipped: 5.1 s of 42 s of music dropped in splices, and ~99.9% at 770x
    // (MACKY_DUMP_AUDIO capture of Sims2EP9.exe, 2026-11-30). A real sound card never drops: the game simply
    // cannot get ahead of it. So while a device drains the FIFO, the producer waits (wall clock,
    // host side only: the virtual clock and the guest state are untouched) until the FIFO is
    // below the high-water mark. While the device is priming the producer never waits below the
    // prebuffer (WaitForRoom), so the mark does not need to cover prebuffer + a full step.
    // That wait is only for a guest clock that can run ahead of real time (deterministic policy).
    // Under the executor's wall-sync policy the clock already follows real time, and the guest's
    // threads are fibers on one host thread: the same wait froze every guest thread (65-85 % of the
    // host in this sleep while Sims 2 opened a panel). The x86 bridge then uses AdvanceNoWait.
    static constexpr uint32_t kHighWaterFrames = 3528; // 80 ms
    static_assert(kHighWaterFrames > kPrebufferFrames, "high-water mark below the prebuffer");
    static_assert(kPrebufferFrames + kMaxMixStepFrames <= kFifoFrames, "FIFO cannot hold a priming step");
    // A device that stops draining (output paused, device lost) must not freeze the game: after
    // this long the producer falls back to skipping, as before.
    static constexpr int kMaxBackpressureMs = 250;

    CoreAudioMixer()
        : headless_(AudioDisabledByEnv()),
          output_channels_(headless_ ? 2u : QueryDefaultOutputChannels()),
          callback_scratch_(kQueueFrames * 8u, 0.0f),
          fifo_(kFifoFrames * output_channels_, 0.0f) {
        if (const char* dump = AudioDumpPath()) {
            // One pair of files per IDirectSound: the game recreates it (Sims 2 does at ~8 s).
            static std::atomic<int> instances{0};
            const int n = instances.fetch_add(1);
            const std::string base = n == 0 ? std::string(dump) : std::string(dump) + "." + std::to_string(n) + ".wav";
            dump_heard_ = std::make_unique<WavDump>(base);
            dump_virtual_ = std::make_unique<WavDump>(base + ".virtual.wav");
            if (!dump_heard_->Ok()) { dump_heard_.reset(); dump_virtual_.reset(); }
        }
        SetupSpatial();
        if (headless_) {
            if (dump_heard_) StartDumpDevice();
            return;
        }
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
        if (st != noErr || !queue_) {
            queue_ = nullptr; // no output device (CI): stay silent, FIFO readable headless
            return;
        }
        if (output_channels_ == 8 || output_channels_ == 6) {
            AudioChannelLayout layout{};
            layout.mChannelLayoutTag = (output_channels_ == 8)
                ? kAudioChannelLayoutTag_MPEG_7_1_A
                : kAudioChannelLayoutTag_MPEG_5_1_A;
            AudioQueueSetProperty(queue_, kAudioQueueProperty_ChannelLayout, &layout, sizeof(layout));
        }
        const uint32_t byte_sz = kQueueFrames * desc.mBytesPerFrame;
        for (int i = 0; i < 3; ++i) {
            AudioQueueBufferRef buf = nullptr;
            if (AudioQueueAllocateBuffer(queue_, byte_sz, &buf) == noErr && buf) {
                buf->mAudioDataByteSize = byte_sz;
                std::memset(buf->mAudioData, 0, byte_sz);
                AudioQueueEnqueueBuffer(queue_, buf, 0, nullptr);
            }
        }
        if (AudioQueueStart(queue_, nullptr) != noErr) {
            AudioQueueDispose(queue_, true);
            queue_ = nullptr;
            return;
        }
        consumer_live_.store(true, std::memory_order_release);
    }

    ~CoreAudioMixer() {
        UnwatchRoute();
        consumer_live_.store(false, std::memory_order_release);
        if (dump_thread_.joinable()) {
            dump_stop_.store(true);
            dump_thread_.join();
        }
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

    bool External() const { return external_.load(std::memory_order_acquire); }
    void SetExternal() { external_.store(true, std::memory_order_release); }

    // Producer side (caller's thread). Mixes as much as the FIFO can take; the rest only
    // advances the buffers, as a real device would keep playing while nobody listens.
    void Advance(uint32_t frames) {
        WaitForRoom(std::min(frames, kMaxMixStepFrames));
        MixOrSkip(frames, kFifoFrames);
    }

    // Producer side, never waits (IDirectSound::AdvanceClockNoWait): mixes what fits under the
    // high-water mark and returns how many frames it consumed; the caller keeps the rest pending.
    // When more than `max_pending` would be left, the excess is consumed too, skipped as in a cut
    // (fade-out on what was mixed, fade-in on the next segment). A cut needs mixed frames to carry
    // the fade-out, so it may go up to kFadeFrames past the mark (the FIFO holds 150 ms).
    uint32_t AdvanceNoWait(uint32_t frames, uint32_t max_pending) {
        if (frames == 0) return 0;
        if (!consumer_live_.load(std::memory_order_acquire)) { // headless: nobody drains, as Advance
            MixOrSkip(frames, kFifoFrames);
            return frames;
        }
        const uint64_t queued = fifo_write_.load(std::memory_order_relaxed) - fifo_read_.load(std::memory_order_acquire);
        const uint32_t below_mark = queued < kHighWaterFrames ? kHighWaterFrames - static_cast<uint32_t>(queued) : 0u;
        const uint32_t fit = std::min({frames, below_mark, kMaxMixStepFrames});
        if (frames - fit <= max_pending) {
            if (fit > 0) MixOrSkip(fit, fit);
            return fit;
        }
        const uint32_t consume = frames - max_pending;
        MixOrSkip(consume, std::max(fit, kFadeFrames));
        return consume;
    }

private:
    // Cumulative since start (never reset, unlike the [audio-dump] stats) and published to the dev
    // console as audio.dropped.ms / audio.dropped.count. Producer thread only, under list_mutex_:
    // no new lock, and with the console off this is one relaxed load and a branch.
    void PublishDropCounters(uint32_t dropped_frames) {
        if (dropped_frames > 0) {
            g_dropped_frames.fetch_add(dropped_frames, std::memory_order_relaxed);
            total_dropped_frames_ += dropped_frames;
            ++total_drop_events_;
        }
        if (!devconsole::CountersEnabled()) return;
        const auto now = std::chrono::steady_clock::now();
        if (dropped_frames == 0 && now - last_drop_publish_ < std::chrono::milliseconds(100)) return;
        last_drop_publish_ = now;
        devconsole::PublishCounter("audio.dropped.ms", 1000.0 * static_cast<double>(total_dropped_frames_) / kSampleRate);
        devconsole::PublishCounter("audio.dropped.count", static_cast<double>(total_drop_events_));
    }

    // Mixes min(frames, FIFO room, mix_limit, one step) into the FIFO and moves the buffers past
    // the rest without mixing it (a cut, with fades).
    void MixOrSkip(uint32_t frames, uint32_t mix_limit) {
        const ListenerState listener = GetListener();
        std::lock_guard<std::mutex> lock(list_mutex_); // never taken by the callback in external mode
        const uint64_t w = fifo_write_.load(std::memory_order_relaxed);
        const uint64_t r = fifo_read_.load(std::memory_order_acquire);
        const uint32_t room = kFifoFrames - static_cast<uint32_t>(w - r);
        const uint32_t mix_frames = std::min({frames, room, kMaxMixStepFrames, mix_limit});
        st_produced_.fetch_add(frames, std::memory_order_relaxed);
        st_drop_full_.fetch_add(std::min(frames, kMaxMixStepFrames) - mix_frames, std::memory_order_relaxed);
        st_drop_cap_.fetch_add(frames - std::min(frames, kMaxMixStepFrames), std::memory_order_relaxed);
        PublishDropCounters(frames - mix_frames);

        mix_scratch_.resize(kMixChunkFrames * 8u);
        out_scratch_.resize(kMixChunkFrames * output_channels_);
        uint64_t pos = w;
        for (uint32_t done = 0; done < mix_frames;) {
            const uint32_t n = std::min(kMixChunkFrames, mix_frames - done);
            std::fill(mix_scratch_.begin(), mix_scratch_.begin() + n * 8u, 0.0f);
            for (auto* b : buffers_) {
                b->MixIntoSurround8(mix_scratch_.data(), n, kSampleRate, listener);
            }
            host_audio::FoldBed(mix_scratch_.data(), out_scratch_.data(), n, output_channels_);
            if (dump_virtual_) dump_virtual_->Write(out_scratch_.data(), n, output_channels_);
            if (spatial_) {
                // The same frames, unfolded, for the spatial mixer on the consumer side.
                for (uint32_t i = 0; i < n; ++i) {
                    std::memcpy(&fifo8_[((pos + i) % kFifoFrames) * 8u], &mix_scratch_[i * 8u], 8u * sizeof(float));
                }
                if (const uint32_t m = SurroundChannels(mix_scratch_.data(), n)) {
                    surround_mask_.fetch_or(m, std::memory_order_relaxed);
                    surround_end_.store(pos + n, std::memory_order_release);
                }
            }
            for (uint32_t i = 0; i < n; ++i, ++pos) {
                std::memcpy(&fifo_[(pos % kFifoFrames) * output_channels_],
                            &out_scratch_[i * output_channels_], output_channels_ * sizeof(float));
            }
            done += n;
        }
        // Frames past the cap or the FIFO room are skipped: the written audio ends with a fade-out
        // and the next segment starts with a fade-in, so the splice never clicks.
        const bool cut = frames > mix_frames;
        ApplyProducerFades(w, mix_frames, cut);
        fifo_write_.store(pos, std::memory_order_release);

        if (cut) {
            producer_fade_in_ = 0;
            if (dump_virtual_) { // same cursor advance as the nullptr path, but keep the audio
                for (uint32_t done = 0, left = frames - mix_frames; done < left;) {
                    const uint32_t n = std::min(kMixChunkFrames, left - done);
                    std::fill(mix_scratch_.begin(), mix_scratch_.begin() + n * 8u, 0.0f);
                    for (auto* b : buffers_) b->MixIntoSurround8(mix_scratch_.data(), n, kSampleRate, listener);
                    host_audio::FoldBed(mix_scratch_.data(), out_scratch_.data(), n, output_channels_);
                    dump_virtual_->Write(out_scratch_.data(), n, output_channels_);
                    done += n;
                }
            } else {
                for (auto* b : buffers_) {
                    b->MixIntoSurround8(nullptr, frames - mix_frames, kSampleRate, listener);
                }
            }
        }
    }

public:
    uint32_t ReadHeadless(float* out, uint32_t frames) {
        if (queue_ || !out) return 0;
        return PopFifo(out, frames);
    }

    uint32_t RenderHeadless(float* out, uint32_t frames) {
        if (queue_ || !out) return 0;
        if (spatial_ && consumer8_.size() < static_cast<size_t>(frames) * 8u) { // not the audio thread
            consumer8_.resize(static_cast<size_t>(frames) * 8u);
            spatial_->Reserve(frames);
        }
        return DrainForDevice(out, frames);
    }

private:
    // Producer side: blocks while a live device has more than kHighWaterFrames to play. A priming
    // device is not draining, so below the prebuffer the producer must write or nobody moves.
    void WaitForRoom(uint32_t frames) {
        if (!consumer_live_.load(std::memory_order_acquire)) return; // headless: nobody drains
        auto queued = [&] {
            return fifo_write_.load(std::memory_order_relaxed) - fifo_read_.load(std::memory_order_acquire);
        };
        auto must_wait = [&] {
            const uint64_t q = queued();
            if (q < kPrebufferFrames && priming_.load(std::memory_order_acquire)) return false;
            return q + frames > kHighWaterFrames;
        };
        if (!must_wait()) return;
        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::milliseconds(kMaxBackpressureMs);
        while (must_wait()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                st_wait_timeouts_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto waited_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0).count());
        st_wait_us_.fetch_add(waited_us, std::memory_order_relaxed);
        g_host_wait_us.fetch_add(waited_us, std::memory_order_relaxed);
    }

    void ScaleFrame(float* frame, float g) const {
        for (uint32_t c = 0; c < output_channels_; ++c) frame[c] *= g;
    }
    static void ScaleFrame8(float* frame, float g) {
        for (uint32_t c = 0; c < 8; ++c) frame[c] *= g;
    }
    // Producer: one FIFO frame, in both rings.
    void ScaleFifoFrame(uint64_t pos, float g) {
        ScaleFrame(&fifo_[(pos % kFifoFrames) * output_channels_], g);
        if (spatial_) ScaleFrame8(&fifo8_[(pos % kFifoFrames) * 8u], g);
    }

    // Producer only, on frames already in the FIFO but not yet published.
    void ApplyProducerFades(uint64_t start, uint32_t count, bool fade_out) {
        for (uint32_t i = 0; i < count && producer_fade_in_ < kFadeFrames; ++i, ++producer_fade_in_) {
            ScaleFifoFrame(start + i, static_cast<float>(producer_fade_in_ + 1) / kFadeFrames);
        }
        if (!fade_out || count == 0) return;
        const uint32_t span = std::min(count, kFadeFrames);
        for (uint32_t j = 0; j < span; ++j) { // j = distance from the last frame, which ends at 0
            ScaleFifoFrame(start + count - 1 - j, static_cast<float>(j) / span);
        }
    }

    // Consumer side (device callback, or the headless test path): fills exactly `frames`.
    // Plays only after kPrebufferFrames are queued, fades in on (re)start and, when the FIFO
    // cannot cover this buffer plus one fade, plays everything left fading it out to silence
    // (across two buffers when the ramp does not fit in this one).
    uint32_t DrainForDevice(float* out, uint32_t frames) {
        const uint32_t ch = output_channels_;
        // Spatial output: the 8-channel frames come along (same reads, same fades) when the mixer
        // is on or there is surround content ahead; otherwise this is exactly the flat path.
        const uint64_t r0 = fifo_read_.load(std::memory_order_relaxed);
        const bool surround_now = spatial_ && surround_end_.load(std::memory_order_acquire) > r0;
        const bool keep_spatial = surround_now || spatial_mode_ == SpatialMode::kAlways;
        float* s8 = (spatial_ && !spatial_->Failed() && (spatial_->Active() || keep_spatial)) ? consumer8_.data() : nullptr;
        auto scale = [&](uint32_t i, float g) {
            ScaleFrame(&out[i * ch], g);
            if (s8) ScaleFrame8(&s8[i * 8u], g);
        };
        const uint64_t avail = fifo_write_.load(std::memory_order_acquire) -
                               fifo_read_.load(std::memory_order_relaxed);
        bool priming = priming_.load(std::memory_order_relaxed);
        if (priming && avail >= kPrebufferFrames) {
            priming = false;
            priming_.store(false, std::memory_order_release);
            device_fade_in_ = 0;
        }
        uint32_t got = 0;
        if (device_tail_ > 0) {
            // Last frames of a fade-out that began in the previous buffer; then prime again.
            got = PopFifo(out, std::min(device_tail_, frames), s8);
            for (uint32_t j = 0; j < got; ++j) {
                scale(j, static_cast<float>(device_tail_ - 1 - j) / kFadeFrames);
            }
            device_tail_ = 0;
            priming_.store(true, std::memory_order_release);
        } else if (!priming) {
            const bool starving = avail < static_cast<uint64_t>(frames) + kFadeFrames;
            got = PopFifo(out, frames, s8);
            for (uint32_t i = 0; i < got && device_fade_in_ < kFadeFrames; ++i, ++device_fade_in_) {
                scale(i, static_cast<float>(device_fade_in_ + 1) / kFadeFrames);
            }
            if (starving && avail > frames) {
                // The 10 ms ramp ends on the last queued frame, past this buffer: start it here and
                // finish it next callback. Stopping at the buffer edge would strand up to 10 ms in
                // the FIFO, to be played glued to the front of the next sound.
                st_underruns_.fetch_add(1, std::memory_order_relaxed);
                g_underruns.fetch_add(1, std::memory_order_relaxed);
                const uint32_t last = static_cast<uint32_t>(avail) - 1;
                for (uint32_t k = last + 1 > kFadeFrames ? last + 1 - kFadeFrames : 0; k < got; ++k) {
                    scale(k, static_cast<float>(last - k) / kFadeFrames);
                }
                device_tail_ = static_cast<uint32_t>(avail) - frames;
            } else if (starving) {
                st_underruns_.fetch_add(1, std::memory_order_relaxed);
                g_underruns.fetch_add(1, std::memory_order_relaxed);
                const uint32_t span = std::min(got, kFadeFrames);
                for (uint32_t j = 0; j < span; ++j) {
                    scale(got - 1 - j, static_cast<float>(j) / span);
                }
                priming_.store(true, std::memory_order_release);
            }
        }
        std::fill(out + static_cast<size_t>(got) * ch, out + static_cast<size_t>(frames) * ch, 0.0f);
        if (s8) {
            std::fill(s8 + static_cast<size_t>(got) * 8u, s8 + static_cast<size_t>(frames) * 8u, 0.0f);
            SpatialStage(s8, out, frames, keep_spatial);
        }
        if (dump_heard_) {
            dump_heard_->Write(out, frames, ch);
            st_silent_.fetch_add(frames - got, std::memory_order_relaxed);
            st_device_.fetch_add(frames, std::memory_order_relaxed);
            ReportDumpStats();
        }
        return got;
    }

    // Consumer side, once per wall second while dumping.
    void ReportDumpStats() {
        const auto now = std::chrono::steady_clock::now();
        if (now - st_last_ < std::chrono::seconds(1)) return;
        const double wall = std::chrono::duration<double>(now - st_last_).count();
        st_last_ = now;
        const uint64_t prod = st_produced_.exchange(0), full = st_drop_full_.exchange(0),
                       cap = st_drop_cap_.exchange(0), und = st_underruns_.exchange(0),
                       sil = st_silent_.exchange(0), dev = st_device_.exchange(0),
                       wait_us = st_wait_us_.exchange(0), wait_to = st_wait_timeouts_.exchange(0);
        std::fprintf(stderr,
                     "[audio-dump] wall=%.2fs virtual/wall=%.2fx produced=%llu dropped_fifo_full=%llu "
                     "dropped_jump=%llu device=%llu silent=%llu (%.0f%%) underruns=%llu fifo=%llu backpressure=%.0fms timeouts=%llu\n",
                     wall, prod / (wall * kSampleRate), (unsigned long long)prod, (unsigned long long)full,
                     (unsigned long long)cap, (unsigned long long)dev, (unsigned long long)sil,
                     dev ? 100.0 * sil / dev : 0.0, (unsigned long long)und,
                     (unsigned long long)(fifo_write_.load() - fifo_read_.load()), wait_us / 1000.0,
                     (unsigned long long)wait_to);
    }

    // Headless + dump: a fake device that drains the FIFO on the wall clock exactly like the
    // AudioQueue callback (kQueueFrames buffers), so the dump is what a listener would hear.
    void StartDumpDevice() {
        consumer_live_.store(true, std::memory_order_release);
        dump_thread_ = std::thread([this] {
            std::vector<float> buf(kQueueFrames * output_channels_);
            auto next = std::chrono::steady_clock::now();
            const auto period = std::chrono::microseconds(1000000ull * kQueueFrames / kSampleRate);
            while (!dump_stop_.load()) {
                next += period;
                std::this_thread::sleep_until(next);
                if (External() && !g_dump_device_paused.load(std::memory_order_relaxed)) {
                    DrainForDevice(buf.data(), kQueueFrames);
                }
            }
        });
    }

    // Consumer side: copies up to `frames` FIFO frames into `out` (and their 8-channel mix into
    // `out8`, when given), returns how many.
    uint32_t PopFifo(float* out, uint32_t frames, float* out8 = nullptr) {
        const uint64_t r = fifo_read_.load(std::memory_order_relaxed);
        const uint64_t w = fifo_write_.load(std::memory_order_acquire);
        const uint32_t n = std::min<uint32_t>(frames, static_cast<uint32_t>(w - r));
        for (uint32_t i = 0; i < n; ++i) {
            std::memcpy(&out[i * output_channels_], &fifo_[((r + i) % kFifoFrames) * output_channels_],
                        output_channels_ * sizeof(float));
        }
        if (out8) {
            for (uint32_t i = 0; i < n; ++i) {
                std::memcpy(&out8[i * 8u], &fifo8_[((r + i) % kFifoFrames) * 8u], 8u * sizeof(float));
            }
        }
        fifo_read_.store(r + n, std::memory_order_release);
        return n;
    }

    static void AudioQueueCallback(void* user_data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
        auto* self = static_cast<CoreAudioMixer*>(user_data);
        const uint32_t ch = self->output_channels_;
        const uint32_t frame_bytes = ch * 4;
        const uint32_t frames = std::min(buffer->mAudioDataBytesCapacity / frame_bytes, kQueueFrames);
        auto* out = static_cast<float*>(buffer->mAudioData);

        if (self->External()) {
            self->DrainForDevice(out, frames); // lock-free
        } else {
            float* surround8 = self->callback_scratch_.data();
            std::fill(surround8, surround8 + frames * 8u, 0.0f);
            const ListenerState listener = self->GetListener();
            {
                std::lock_guard<std::mutex> lock(self->list_mutex_);
                for (auto* b : self->buffers_) {
                    b->MixIntoSurround8(surround8, frames, kSampleRate, listener);
                }
            }
            host_audio::FoldBed(surround8, out, frames, ch);
            if (self->spatial_ && !self->spatial_->Failed()) {
                const uint32_t m = SurroundChannels(surround8, frames);
                if (m) self->surround_mask_.fetch_or(m, std::memory_order_relaxed);
                const bool keep = m != 0 || self->spatial_mode_ == SpatialMode::kAlways;
                if (keep || self->spatial_->Active()) self->SpatialStage(surround8, out, frames, keep);
            }
        }

        buffer->mAudioDataByteSize = frames * frame_bytes;
        AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
    }

    // ---- Spatial output (see DirectSoundSpatialFrames in dsound.hpp; the mixer is shared: macky/audio/spatial.hpp) ----
    // Constructor, before the device starts. Only for a one- or two-channel output: a 5.1/7.1
    // device still gets the channels directly.
    void SetupSpatial() {
        spatial_mode_ = host_audio::SpatialModeFromEnv();
        if (spatial_mode_ == SpatialMode::kOff || output_channels_ > 2) return;
        forced_output_ = host_audio::SpatialOutputFromEnv();
        UInt32 type = forced_output_;
        if (headless_) {
            device_name_ = "no device (MACKY_NO_AUDIO)";
            if (!type) type = kSpatialMixerOutputType_Headphones;
        } else {
            route_device_ = DefaultOutputDevice();
            device_name_ = OutputDeviceName(route_device_);
            if (!type) type = SpatialOutputTypeOf(route_device_);
        }
        auto stage = std::make_unique<host_audio::SpatialStage>();
        if (!stage->Create(kSampleRate, type, kQueueFrames)) return;
        spatial_ = std::move(stage);
        pending_output_.store(type, std::memory_order_relaxed);
        fifo8_.assign(static_cast<size_t>(kFifoFrames) * 8u, 0.0f);
        consumer8_.assign(static_cast<size_t>(kQueueFrames) * 8u, 0.0f);
        if (!headless_) WatchRoute();
    }

    // Consumer side (device callback or the headless test path). `surround8` holds the same frames as the flat stereo in
    // `out` (same fades), unfolded: see host_audio::SpatialStage.
    void SpatialStage(const float* surround8, float* out, uint32_t frames, bool keep) {
        spatial_->SetOutputType(pending_output_.load(std::memory_order_relaxed));
        const auto event = spatial_->Process(surround8, out, frames, keep);
        if (event == host_audio::SpatialStage::Event::Activated) LogSpatial("active");
        else if (event == host_audio::SpatialStage::Event::OutputChanged) LogSpatial("output changed");
    }

    // Consumer side, rare (first activation, output type change): one stderr line.
    void LogSpatial(const char* what) {
        static constexpr const char* kNames[8] = {"FL", "FR", "C", "LFE", "Ls", "Rs", "Lb", "Rb"};
        char channels[64] = "FL FR";
        const uint32_t mask = surround_mask_.load(std::memory_order_relaxed);
        for (uint32_t c = 2; c < 8; ++c) {
            if (mask & (1u << c)) {
                std::strncat(channels, " ", sizeof(channels) - std::strlen(channels) - 1);
                std::strncat(channels, kNames[c], sizeof(channels) - std::strlen(channels) - 1);
            }
        }
        char device[160] = "?";
        if (route_mutex_.try_lock()) {
            std::snprintf(device, sizeof(device), "%s", device_name_.c_str());
            route_mutex_.unlock();
        }
        std::fprintf(stderr, "[audio] espacial: AUSpatialMixer %s · channels %s · output %s%s · device \"%s\" (%u channels)%s\n",
                     what, channels, SpatialOutputName(spatial_->OutputType()), forced_output_ ? " (forced)" : "",
                     device, output_channels_, spatial_mode_ == SpatialMode::kAlways ? " · MACKY_AUDIO_ESPACIAL=1" : "");
    }

    // A new default output device, or headphones plugged into / pulled from the jack: the
    // listener (a Core Audio notification thread) works out the new output type and the
    // consumer applies it before its next render.
    static OSStatus RouteListener(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* ref) {
        static_cast<CoreAudioMixer*>(ref)->OnRouteChanged();
        return noErr;
    }

    static AudioObjectPropertyAddress DefaultDeviceAddr() {
        return {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    }
    static AudioObjectPropertyAddress DataSourceAddr() {
        return {kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
    }

    void WatchRoute() {
        const AudioObjectPropertyAddress sys = DefaultDeviceAddr();
        route_watching_ = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &sys, RouteListener, this) == noErr;
        std::lock_guard<std::mutex> lock(route_mutex_);
        WatchDataSourceLocked(route_device_);
    }

    void WatchDataSourceLocked(AudioDeviceID dev) {
        const AudioObjectPropertyAddress ds = DataSourceAddr();
        if (dev != kAudioObjectUnknown && AudioObjectHasProperty(dev, &ds) &&
            AudioObjectAddPropertyListener(dev, &ds, RouteListener, this) == noErr) {
            source_watched_ = dev;
        }
    }

    void OnRouteChanged() {
        if (route_closing_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(route_mutex_);
        const AudioDeviceID dev = DefaultOutputDevice();
        if (dev != route_device_) {
            if (source_watched_ != kAudioObjectUnknown) {
                const AudioObjectPropertyAddress ds = DataSourceAddr();
                AudioObjectRemovePropertyListener(source_watched_, &ds, RouteListener, this);
                source_watched_ = kAudioObjectUnknown;
            }
            route_device_ = dev;
            WatchDataSourceLocked(dev);
        }
        device_name_ = OutputDeviceName(dev);
        if (!forced_output_) pending_output_.store(SpatialOutputTypeOf(dev), std::memory_order_relaxed);
    }

    void UnwatchRoute() {
        route_closing_.store(true, std::memory_order_release);
        if (route_watching_) {
            const AudioObjectPropertyAddress sys = DefaultDeviceAddr();
            AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &sys, RouteListener, this);
            route_watching_ = false;
        }
        AudioDeviceID watched = kAudioObjectUnknown;
        {
            std::lock_guard<std::mutex> lock(route_mutex_);
            watched = source_watched_;
            source_watched_ = kAudioObjectUnknown;
        }
        if (watched != kAudioObjectUnknown) {
            const AudioObjectPropertyAddress ds = DataSourceAddr();
            AudioObjectRemovePropertyListener(watched, &ds, RouteListener, this);
        }
    }

    bool headless_ = false;
    uint32_t output_channels_ = 2;
    AudioQueueRef queue_ = nullptr;
    // Spatial output. spatial_ is set in the constructor and never changes: when it exists the
    // producer also fills fifo8_ (same positions as fifo_, same fades).
    SpatialMode spatial_mode_ = SpatialMode::kOff;
    std::unique_ptr<host_audio::SpatialStage> spatial_; // rendered by the consumer only
    std::vector<float> fifo8_;
    std::atomic<uint64_t> surround_end_{0};    // FIFO position just past the last surround frame
    std::atomic<uint32_t> surround_mask_{0};   // channels that ever carried surround content
    std::atomic<UInt32> pending_output_{0};    // kSpatialMixerOutputType_* the consumer should use
    UInt32 forced_output_ = 0;                 // MACKY_AUDIO_ESPACIAL_SALIDA, 0 = follow the device
    std::vector<float> consumer8_;             // consumer only
    std::mutex route_mutex_;                   // device_name_, route_device_, source_watched_
    std::string device_name_;
    AudioDeviceID route_device_ = kAudioObjectUnknown;
    AudioDeviceID source_watched_ = kAudioObjectUnknown;
    bool route_watching_ = false;
    std::atomic<bool> route_closing_{false};
    std::atomic<bool> external_{false};
    std::atomic<bool> consumer_live_{false}; // a device (or the dump's fake one) drains the FIFO
    std::vector<float> callback_scratch_;  // audio thread only
    std::vector<float> mix_scratch_;       // producer only
    std::vector<float> out_scratch_;       // producer only
    std::vector<float> fifo_;
    std::atomic<uint64_t> fifo_write_{0};
    std::atomic<uint64_t> fifo_read_{0};
    std::atomic<bool> priming_{true};      // written by the consumer, read by WaitForRoom
    uint32_t device_fade_in_ = 0;          // consumer only
    uint32_t device_tail_ = 0;             // consumer only: fade-out frames left for the next buffer
    uint32_t producer_fade_in_ = kFadeFrames; // producer only; kFadeFrames = no ramp pending
    std::mutex list_mutex_;
    std::vector<DirectSoundBufferImpl*> buffers_;
    std::mutex listener_mutex_;
    ListenerState listener_;
    // MACKY_DUMP_AUDIO diagnostics
    std::unique_ptr<WavDump> dump_heard_;   // consumer only
    std::unique_ptr<WavDump> dump_virtual_; // producer only
    std::thread dump_thread_;
    std::atomic<bool> dump_stop_{false};
    std::atomic<uint64_t> st_produced_{0}, st_drop_full_{0}, st_drop_cap_{0}, st_underruns_{0},
        st_silent_{0}, st_device_{0}, st_wait_us_{0}, st_wait_timeouts_{0};
    uint64_t total_dropped_frames_ = 0, total_drop_events_ = 0; // producer only (see PublishDropCounters)
    std::chrono::steady_clock::time_point last_drop_publish_{};
    std::chrono::steady_clock::time_point st_last_{std::chrono::steady_clock::now()};
};

DirectSoundBufferImpl::~DirectSoundBufferImpl() {
    if (mixer_) {
        mixer_->UnregisterBuffer(this);
    }
}

void DirectSoundBufferImpl::CursorsLocked(DWORD* current_play_cursor, DWORD* current_write_cursor) {
    size_t pos = play_byte_pos_;
    const size_t total = buffer_.size();
    const uint32_t align = format_.nBlockAlign ? format_.nBlockAlign : 4u;
    const uint64_t bps = static_cast<uint64_t>(format_.nSamplesPerSec) * align;
    // Wall-clock extrapolation between callbacks only in the self-clocked mode; with an
    // external clock the position is exactly what AdvanceClock() consumed.
    if (!(mixer_ && mixer_->External()) && playing_.load() && total > 0) {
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
        // The write cursor runs ~15 ms ahead of the play cursor, as on real hardware.
        const size_t lead = std::min<size_t>(total / 4u, static_cast<size_t>((bps * 15u / 1000u) / align) * align);
        write_pos = (pos + (lead > 0 ? lead : align)) % total;
    }
    if (current_play_cursor) *current_play_cursor = static_cast<DWORD>(pos);
    if (current_write_cursor) *current_write_cursor = static_cast<DWORD>(write_pos);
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
    DirectSoundImpl() : mixer_(std::make_shared<CoreAudioMixer>()) {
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
        DWORD channel_mask = 0;
        if (desc->lpwfxFormat) {
            fmt = *desc->lpwfxFormat;
            if (fmt.wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt.cbSize >= 22) {
                channel_mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(desc->lpwfxFormat)->dwChannelMask;
            }
        } else {
            fmt.wFormatTag = 1;
            fmt.nChannels = 2;
            fmt.nSamplesPerSec = 44100;
            fmt.wBitsPerSample = 16;
            fmt.nBlockAlign = 4;
            fmt.nAvgBytesPerSec = 44100 * 4;
        }
        const DWORD size = is_primary ? 4096u : desc->dwBufferBytes;
        // Buffers share the mixer, so it outlives an IDirectSound released before them.
        auto* buf = new DirectSoundBufferImpl(mixer_, fmt, size, is_primary, ctrl3d, channel_mask);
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
        caps->dwMinSecondarySampleRate = DSBFREQUENCY_MIN;
        caps->dwMaxSecondarySampleRate = DSBFREQUENCY_MAX;
        caps->dwPrimaryBuffers = 1;
        caps->dwMaxHwMixingAllBuffers = 64;
        caps->dwFreeHwMixingAllBuffers = 64;
        return DS_OK;
    }

    void Release() override {
        delete this;
    }

    void UseExternalClock() override { mixer_->SetExternal(); }
    void AdvanceClock(uint32_t output_frames) override {
        NotePump();
        if (output_frames > 0) mixer_->Advance(output_frames);
    }
    uint32_t AdvanceClockNoWait(uint32_t output_frames, uint32_t max_pending) override {
        NotePump();
        return mixer_->AdvanceNoWait(output_frames, max_pending);
    }
    uint32_t OutputSampleRate() const override { return CoreAudioMixer::kSampleRate; }
    uint32_t OutputChannels() const override { return mixer_->OutputChannels(); }
    uint32_t ReadMixedOutput(float* out, uint32_t frames) override { return mixer_->ReadHeadless(out, frames); }
    uint32_t RenderDeviceOutput(float* out, uint32_t frames) override { return mixer_->RenderHeadless(out, frames); }

private:
    std::shared_ptr<CoreAudioMixer> mixer_;
    DWORD speaker_config_ = DSSPEAKER_7POINT1;
};

} // namespace

uint64_t DirectSoundDroppedFrames() { return g_dropped_frames.load(std::memory_order_relaxed); }

uint64_t DirectSoundHostWaitMicros() { return g_host_wait_us.load(std::memory_order_relaxed); }

uint64_t DirectSoundUnderruns() { return g_underruns.load(std::memory_order_relaxed); }

uint64_t DirectSoundTakeMaxPumpGapMicros() { return g_max_pump_gap_us.exchange(0, std::memory_order_relaxed); }

void DirectSoundPauseDumpDevice(bool paused) { g_dump_device_paused.store(paused, std::memory_order_relaxed); }

uint64_t DirectSoundSpatialFrames() { return host_audio::SpatialFrames(); }

void DirectSoundFailSpatialForTests(int mode) { host_audio::FailSpatialForTests(mode); }

HRESULT DirectSoundCreate(const void* /*guid_device*/, IDirectSound** pp_ds, void* /*unk_outer*/) {
    if (!pp_ds) {
        return DSERR_INVALIDPARAM;
    }
    *pp_ds = new DirectSoundImpl();
    return DS_OK;
}

} // namespace macky
