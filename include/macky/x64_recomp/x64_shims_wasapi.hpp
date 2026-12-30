#pragma once

// WASAPI (shared-mode rendering) for PE32+ guests over the Mac's real CoreAudio output devices: the MMDevice API
// (MMDeviceEnumerator, IMMDeviceCollection, IMMDevice, IMMEndpoint, IPropertyStore, IMMNotificationClient) and the audio
// client family (IAudioClient, IAudioClient2, IAudioRenderClient, IAudioClock, ISimpleAudioVolume), as Microsoft documents them.
//
//  - Shared mode only: the format must match the mix format's rate (or carry AUTOCONVERTPCM); exclusive mode answers
//    AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED, what Windows answers when the user disables it for the device.
//  - The device's callback consumes the endpoint buffer and raises the client's event, so padding and pacing follow the real
//    device; with no data the device plays silence (counted as an underrun). The callback never touches guest memory or the
//    execution token: the event reaches the guest at the next wait check (X64AddWaitPoller, AddHostWakeSource).
//  - Layout: the endpoint's mix format is the device's 5.1 or 7.1, and 7.1 on a stereo device too, rendered by the shared
//    spatial stage (macky/audio/host_output.hpp, OpenBed), as Windows does with spatial sound for headphones. With
//    MACKY_AUDIO_ESPACIAL=0 a stereo device is offered as stereo. A stereo stream always keeps its samples.
//  - Documented deviation: no capture endpoint is ever reported (GetDefaultAudioEndpoint(eCapture) = E_NOTFOUND, as a PC with
//    no microphone), so nothing opens an input or asks for the microphone permission.
//  - An interface not listed above answers E_NOINTERFACE and is logged once.
//  - Privacy: endpoint ids are GUIDs salted per user (X64IdentitySalt); device names and UIDs are never logged.
//
// Diagnostics (off by default): MACKY_AUDIO_STATS=<seconds> prints mixer health every that many seconds;
// MACKY_AUDIO_WAV=<path> writes what the device received (float32 WAV, first stream) to <path>, and the guest's channels to
// <path>.bed.wav when they are more than two.

#include "macky/audio/host_output.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace macky {

namespace wasapi {

inline constexpr uint32_t kENoInterface = 0x80004002, kENotImpl = 0x80004001, kENotFound = 0x80070490, kEOutOfMemory = 0x8007000E;
inline constexpr uint32_t kNotInitialized = 0x88890001, kAlreadyInitialized = 0x88890002, kDeviceInvalidated = 0x88890004,
                          kNotStopped = 0x88890005, kBufferTooLarge = 0x88890006, kOutOfOrder = 0x88890007,
                          kUnsupportedFormat = 0x88890008, kInvalidSize = 0x88890009, kBufferOperationPending = 0x8889000B,
                          kExclusiveNotAllowed = 0x8889000E, kEndpointCreateFailed = 0x8889000F,
                          kEventHandleNotExpected = 0x88890011, kEventHandleNotSet = 0x88890014,
                          kInvalidStreamFlag = 0x88890021, kOffloadNotCapable = 0x88890022;
inline constexpr uint32_t kFlagLoopback = 0x00020000, kFlagEventCallback = 0x00040000, kFlagNoPersist = 0x00080000,
                          kFlagRateAdjust = 0x00100000, kFlagSrcDefaultQuality = 0x08000000, kFlagAutoConvert = 0x80000000;
inline constexpr uint32_t kBufferFlagSilent = 2;

// Mixer health since the module was registered (every stream added up).
struct Stats {
    uint64_t callbacks = 0;       // device callbacks served
    uint64_t frames_out = 0;      // frames the device asked for
    uint64_t frames_in = 0;       // frames the guest delivered
    uint64_t underruns = 0;       // callbacks that found less than they asked for, after the first data
    uint64_t missing_frames = 0;  // silence they played instead
    uint64_t blocks = 0;          // ReleaseBuffer calls with frames
    double peak = 0, rms = 0;     // of the samples the device callback received
    uint64_t spatial_frames = 0;  // frames rendered by AUSpatialMixer
    double convert_max_us = 0;    // worst conversion from the guest's channels to the device's, on the device's thread
    // Per block, in microseconds (median, 99th percentile, worst):
    struct Dist { double p50 = 0, p99 = 0, max = 0; };
    Dist wake;                    // device callback -> the guest's mixer looks at the padding
    Dist block;                   // start of the mix -> ReleaseBuffer (host time)
    Dist token;                   // part of `block` spent waiting for the execution token
    Dist run;                     // block - token
    Dist steps;                   // guest instructions per block
    double deadline_us = 0;       // duration of the last block
};

class Module {
public:
    virtual ~Module() = default;
    virtual Stats GetStats() const = 0;
    virtual void ResetStats() = 0;
};

} // namespace wasapi

struct X64WasapiOptions {
    std::shared_ptr<host_audio::Output> output;     // tests inject; otherwise CoreAudio, created on first use
    std::optional<std::array<uint8_t, 16>> salt;    // tests inject; otherwise X64IdentitySalt()
};

std::shared_ptr<wasapi::Module> RegisterX64WasapiShims(X64HybridExecutor& ex, com::Registry& registry, X64WasapiOptions options = {});

} // namespace macky
