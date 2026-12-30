#pragma once

// The output stage every audio path shares (DirectSound, WASAPI...): an 8-channel bed, in the order FL FR C LFE Ls Rs Lb Rb,
// goes straight to a 5.1 / 7.1 device, or to a one- or two-channel one through Apple's AUSpatialMixer while it carries
// something beyond FL/FR. A bed with only FL/FR keeps the flat fold, bit for bit: stereo is never upmixed.
// Needs no permission and no entitlement.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace macky::host_audio {

enum class SpatialMode { kOff, kAuto, kAlways };

// MACKY_AUDIO_ESPACIAL: 0 = never, 1 = always on a stereo device, auto (default) = while the mix has surround content.
SpatialMode SpatialModeFromEnv();
// MACKY_AUDIO_ESPACIAL_SALIDA=speakers|headphones|external as a kSpatialMixerOutputType_*; 0 = follow the device.
uint32_t SpatialOutputFromEnv();
uint32_t SpatialOutputTypeOf(uint32_t device); // of an AudioDeviceID
const char* SpatialOutputName(uint32_t type);
uint32_t DefaultOutputDevice();
std::string OutputDeviceName(uint32_t device); // for the console line only

// Where one channel of a Windows layout lands in the bed. A back centre feeds both backs.
struct ChannelTap {
    int8_t dest[2] = {-1, -1};
    float weight[2] = {0.0f, 0.0f};
};
uint32_t DefaultChannelMask(uint16_t channels);
std::vector<ChannelTap> BuildChannelTaps(uint16_t channels, uint32_t mask);

// Channels of the bed beyond FL/FR that carry sound (bit c = channel c).
uint32_t SurroundChannels(const float* bed, uint32_t frames);
// The bed without the spatial mixer: 8 channels as they are, 6 with the backs folded into the surrounds, else stereo. Clamped.
void FoldBed(const float* bed, float* out, uint32_t frames, uint32_t channels);

uint64_t SpatialFrames();           // frames rendered by AUSpatialMixer in this process
void FailSpatialForTests(int mode); // 1 = the mixer cannot be made, 2 = it stops rendering, 0 = normal

// AUSpatialMixer over a stereo fold. One thread at a time (the device callback); Process does not allocate.
class SpatialStage {
public:
    enum class Event { None, Activated, OutputChanged }; // worth a console line
    SpatialStage();
    ~SpatialStage();
    // False: the mixer cannot be made, and the caller keeps the flat fold.
    bool Create(double sample_rate, uint32_t output_type, uint32_t max_frames);
    void Reserve(uint32_t frames); // not on the audio thread
    void SetOutputType(uint32_t type) { want_ = type; } // applied by the next Process
    uint32_t OutputType() const;
    // `bed` holds the frames `out` has folded to stereo. Renders them and crossfades over this buffer when the mixer turns on
    // or off; it stays on for 10 s after the last call with `keep`, or a game with its clicks in the centre and its music in
    // FL/FR would flip the sound of the music at every click. After an error `out` keeps the fold from then on (Failed).
    Event Process(const float* bed, float* out, uint32_t frames, bool keep);
    bool Active() const { return active_; }
    bool Failed() const { return failed_; }

private:
    class Renderer;
    std::unique_ptr<Renderer> renderer_;
    std::vector<float> out_;
    uint32_t want_ = 0, seen_ = 0, hold_ = 0, hold_frames_ = 0;
    bool active_ = false, failed_ = false, announced_ = false;
};

} // namespace macky::host_audio
