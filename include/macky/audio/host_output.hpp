#pragma once

// Host audio output seen by the guest-facing audio APIs (WASAPI for x64 guests): the Mac's real output devices and one
// pull stream per client. Output only: nothing here opens an input or needs the microphone permission, and nothing changes
// the user's volume, default device or device settings. Tests inject their own Output.

#include "macky/audio/spatial.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky::host_audio {

enum class FormFactor : uint8_t { Speakers, Headphones, Digital, Remote, Unknown };

struct Device {
    uint32_t id = 0;            // AudioDeviceID (this boot only)
    std::string uid;            // stable; may hold a Bluetooth address: never logged, never handed out as is
    std::string name;           // user-visible name (may hold the user's name: never logged)
    uint32_t rate = 48000;      // nominal sample rate
    uint32_t channels = 2;      // output channels
    uint32_t latency_frames = 0; // device latency + safety offset
    uint32_t io_frames = 512;   // frames the device asks for per callback
    FormFactor form = FormFactor::Speakers;
};

// Fills `frames` interleaved float32 frames. Runs on the audio device's real-time thread: no locks, no allocation.
using RenderFn = std::function<void(float* out, uint32_t frames)>;

class Stream {
public:
    virtual ~Stream() = default;
    virtual bool Start() = 0;
    virtual void Stop() = 0; // no callback runs after it returns
};

class Output {
public:
    virtual ~Output() = default;
    virtual std::vector<Device> Devices() = 0;
    virtual uint32_t DefaultDevice() = 0; // 0: none
    virtual std::unique_ptr<Stream> Open(const Device& dev, uint32_t rate, uint32_t channels, RenderFn render, std::string* error) = 0;
    // `changed` runs on any host thread when the default output or the device list changes. Empty = remove.
    virtual void SetListener(std::function<void()> changed) = 0;
};

std::shared_ptr<Output> CreateCoreAudioOutput();

// Channels a stream has on `dev`: 8 (7.1), 6 (5.1), 1, or 2 for anything else. 6 and 8 in the order of the bed (spatial.hpp).
uint32_t StreamChannels(const Device& dev);
// Channels a game is offered: the device's, or 7.1 on a one- or two-channel device unless spatial audio is off.
uint32_t OfferedChannels(const Device& dev, SpatialMode mode);
// Device channel n plays stream channel map[n] (-1: silence), from the labels (AudioChannelLabel) of the device's speakers;
// without a place for each stream channel, one to one.
std::vector<int32_t> SpeakerMap(const std::vector<uint32_t>& device_labels, uint32_t device_channels, uint32_t stream_channels);

struct BedStats { std::atomic<uint64_t> spatial_frames{0}, max_us{0}; }; // of the conversion, on the device's thread

// Opens `dev` for a client that renders `channels` in the speakers of the Windows `mask` (0: the usual ones): straight to a
// device with those channels, through the bed otherwise (AUSpatialMixer on a stereo device while there is surround content;
// a stereo client keeps its samples). `heard` sees what the device gets, in StreamChannels(dev) channels; `stats` outlives it.
std::unique_ptr<Stream> OpenBed(Output& output, const Device& dev, uint32_t rate, uint32_t channels, uint32_t mask, SpatialMode mode,
                                RenderFn render, std::function<void(const float*, uint32_t)> heard, std::shared_ptr<BedStats> stats,
                                std::string* error);

} // namespace macky::host_audio
