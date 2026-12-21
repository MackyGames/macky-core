#pragma once

// Host audio output seen by the guest-facing audio APIs (WASAPI for x64 guests): the Mac's real output devices and one
// pull stream per client. Output only: nothing here opens an input or needs the microphone permission, and nothing changes
// the user's volume, default device or device settings. Tests inject their own Output.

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

} // namespace macky::host_audio
