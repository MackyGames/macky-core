#pragma once

#include "macky/win32_types.hpp"

#include <cstdint>

namespace macky {

using HRESULT = int32_t;
inline constexpr HRESULT DS_OK = 0;
inline constexpr HRESULT DSERR_GENERIC = static_cast<HRESULT>(0x80004005u);
inline constexpr HRESULT DSERR_INVALIDPARAM = static_cast<HRESULT>(0x80070057u);

// Cooperative levels
inline constexpr DWORD DSSCL_NORMAL = 1;
inline constexpr DWORD DSSCL_PRIORITY = 2;
inline constexpr DWORD DSSCL_EXCLUSIVE = 3;
inline constexpr DWORD DSSCL_WRITEPRIMARY = 4;

// Buffer caps
inline constexpr DWORD DSBCAPS_PRIMARYBUFFER = 0x00000001u;
inline constexpr DWORD DSBCAPS_CTRL3D = 0x00000010u;
inline constexpr DWORD DSBCAPS_CTRLFREQUENCY = 0x00000020u;
inline constexpr DWORD DSBCAPS_CTRLPAN = 0x00000040u;
inline constexpr DWORD DSBCAPS_CTRLVOLUME = 0x00000080u;
inline constexpr DWORD DSBCAPS_GLOBALFOCUS = 0x00008000u;

// Speaker configs
inline constexpr DWORD DSSPEAKER_HEADPHONE = 0x00000001u;
inline constexpr DWORD DSSPEAKER_MONO = 0x00000002u;
inline constexpr DWORD DSSPEAKER_QUAD = 0x00000003u;
inline constexpr DWORD DSSPEAKER_STEREO = 0x00000004u;
inline constexpr DWORD DSSPEAKER_SURROUND = 0x00000005u;
inline constexpr DWORD DSSPEAKER_5POINT1 = 0x00000006u;
inline constexpr DWORD DSSPEAKER_7POINT1 = 0x00000007u;

// 3D modes
inline constexpr DWORD DS3DMODE_NORMAL = 0x00000000u;
inline constexpr DWORD DS3DMODE_HEADRELATIVE = 0x00000001u;
inline constexpr DWORD DS3DMODE_DISABLE = 0x00000002u;
inline constexpr DWORD DS3D_IMMEDIATE = 0x00000000u;
inline constexpr DWORD DS3D_DEFERRED = 0x00000001u;

// Play / Status flags
inline constexpr DWORD DSBPLAY_LOOPING = 0x00000001u;
inline constexpr DWORD DSBSTATUS_PLAYING = 0x00000001u;
inline constexpr DWORD DSBSTATUS_LOOPING = 0x00000004u;

// Lock flags
inline constexpr DWORD DSBLOCK_FROMWRITECURSOR = 0x00000001u;
inline constexpr DWORD DSBLOCK_ENTIREBUFFER = 0x00000002u;

// Volume / pan (hundredths of a decibel) and frequency limits
inline constexpr LONG DSBVOLUME_MIN = -10000;
inline constexpr LONG DSBVOLUME_MAX = 0;
inline constexpr LONG DSBPAN_LEFT = -10000;
inline constexpr LONG DSBPAN_RIGHT = 10000;
inline constexpr DWORD DSBFREQUENCY_ORIGINAL = 0;
inline constexpr DWORD DSBFREQUENCY_MIN = 100;
inline constexpr DWORD DSBFREQUENCY_MAX = 200000;

struct WAVEFORMATEX {
    uint16_t wFormatTag;      // 1 = PCM
    uint16_t nChannels;
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;
    uint16_t cbSize;
};

// Multichannel formats. A buffer with more than two channels is mixed channel by channel by its
// speaker position (WAVEFORMATEXTENSIBLE::dwChannelMask, or the Windows default for the channel
// count), then downmixed to the device: never only the first two samples of each frame.
inline constexpr uint16_t WAVE_FORMAT_PCM = 0x0001u;
inline constexpr uint16_t WAVE_FORMAT_EXTENSIBLE = 0xFFFEu;
inline constexpr DWORD SPEAKER_FRONT_LEFT = 0x1u;
inline constexpr DWORD SPEAKER_FRONT_RIGHT = 0x2u;
inline constexpr DWORD SPEAKER_FRONT_CENTER = 0x4u;
inline constexpr DWORD SPEAKER_LOW_FREQUENCY = 0x8u;
inline constexpr DWORD SPEAKER_BACK_LEFT = 0x10u;
inline constexpr DWORD SPEAKER_BACK_RIGHT = 0x20u;
inline constexpr DWORD SPEAKER_FRONT_LEFT_OF_CENTER = 0x40u;
inline constexpr DWORD SPEAKER_FRONT_RIGHT_OF_CENTER = 0x80u;
inline constexpr DWORD SPEAKER_BACK_CENTER = 0x100u;
inline constexpr DWORD SPEAKER_SIDE_LEFT = 0x200u;
inline constexpr DWORD SPEAKER_SIDE_RIGHT = 0x400u;

// Host layout (Format is 20 bytes here, 18 in a guest's packed struct: a bridge copies the fields).
// DSBUFFERDESC::lpwfxFormat may point at the Format of one of these when wFormatTag is
// WAVE_FORMAT_EXTENSIBLE and cbSize >= 22, as on Windows.
struct WAVEFORMATEXTENSIBLE {
    WAVEFORMATEX Format;
    uint16_t wValidBitsPerSample;
    uint32_t dwChannelMask;
    uint8_t SubFormat[16];
};

struct DSBUFFERDESC {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwBufferBytes;
    DWORD dwReserved;
    WAVEFORMATEX* lpwfxFormat;
};

struct DSCAPS {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwMinSecondarySampleRate;
    DWORD dwMaxSecondarySampleRate;
    DWORD dwPrimaryBuffers;
    DWORD dwMaxHwMixingAllBuffers;
    DWORD dwFreeHwMixingAllBuffers;
};

struct D3DVECTOR {
    float x;
    float y;
    float z;
};

class IDirectSound3DListener {
public:
    virtual ~IDirectSound3DListener() = default;

    virtual HRESULT SetPosition(float x, float y, float z, DWORD apply) = 0;
    virtual HRESULT SetVelocity(float x, float y, float z, DWORD apply) = 0;
    virtual HRESULT SetOrientation(float x_front, float y_front, float z_front, float x_top, float y_top, float z_top, DWORD apply) = 0;
    virtual HRESULT SetDistanceFactor(float distance_factor, DWORD apply) = 0;
    virtual HRESULT SetRolloffFactor(float rolloff_factor, DWORD apply) = 0;
    virtual HRESULT CommitDeferredSettings() = 0;
    virtual void Release() = 0;
};

class IDirectSound3DBuffer {
public:
    virtual ~IDirectSound3DBuffer() = default;

    virtual HRESULT SetPosition(float x, float y, float z, DWORD apply) = 0;
    virtual HRESULT SetVelocity(float x, float y, float z, DWORD apply) = 0;
    virtual HRESULT SetMinDistance(float min_distance, DWORD apply) = 0;
    virtual HRESULT SetMaxDistance(float max_distance, DWORD apply) = 0;
    virtual HRESULT SetMode(DWORD mode, DWORD apply) = 0;
    virtual void Release() = 0;
};

class IDirectSoundBuffer {
public:
    virtual ~IDirectSoundBuffer() = default;

    virtual HRESULT Lock(DWORD offset, DWORD bytes, void** audio_ptr1, DWORD* audio_bytes1, void** audio_ptr2, DWORD* audio_bytes2, DWORD flags) = 0;
    virtual HRESULT Unlock(void* audio_ptr1, DWORD audio_bytes1, void* audio_ptr2, DWORD audio_bytes2) = 0;
    virtual HRESULT Play(DWORD reserved1, DWORD priority, DWORD flags) = 0;
    virtual HRESULT Stop() = 0;
    virtual HRESULT SetVolume(LONG volume_hundredths_db) = 0;
    virtual HRESULT SetPan(LONG pan_hundredths_db) = 0;
    virtual HRESULT SetFrequency(DWORD frequency) = 0;
    virtual HRESULT GetVolume(LONG* volume_hundredths_db) = 0;
    virtual HRESULT GetPan(LONG* pan_hundredths_db) = 0;
    virtual HRESULT GetFrequency(DWORD* frequency) = 0;
    virtual HRESULT SetCurrentPosition(DWORD new_position) = 0;
    virtual HRESULT GetCurrentPosition(DWORD* current_play_cursor, DWORD* current_write_cursor) = 0;
    virtual HRESULT GetStatus(DWORD* status) = 0;
    virtual IDirectSound3DBuffer* As3DBuffer() = 0;
    virtual IDirectSound3DListener* As3DListener() = 0;
    virtual void Release() = 0;
};

class IDirectSound {
public:
    virtual ~IDirectSound() = default;

    virtual HRESULT SetCooperativeLevel(void* hwnd, DWORD level) = 0;
    virtual HRESULT CreateSoundBuffer(const DSBUFFERDESC* desc, IDirectSoundBuffer** pp_dsb, void* unk_outer) = 0;
    virtual HRESULT SetSpeakerConfig(DWORD speaker_config) = 0;
    virtual HRESULT GetSpeakerConfig(DWORD* speaker_config) = 0;
    virtual HRESULT GetCaps(DSCAPS* caps) = 0;
    virtual void Release() = 0;

    // Guest-clocked output (x86 bridge). After UseExternalClock() the CoreAudio callback no
    // longer reads the buffers on its own: cursors only move through AdvanceClock(), which
    // mixes that many output frames into a lock-free FIFO the device drains. The caller's
    // clock (the executor's virtual clock) stays the only time source and never takes a lock
    // the audio thread holds. While a device drains the FIFO, AdvanceClock() sleeps (wall
    // clock, at most 250 ms) until it is under the high-water mark (80 ms): a guest clock running
    // ahead of real time (ClockPolicy::kDeterministic) is paced by the device instead of skipping
    // audio.
    virtual void UseExternalClock() = 0;
    virtual void AdvanceClock(uint32_t output_frames) = 0;
    // Same, for a caller whose clock already follows real time (x86 bridge under
    // ClockPolicy::kWallSync, where the executor paces the guest): it never waits. It mixes what
    // fits under the high-water mark and returns how many of `output_frames` it consumed; the
    // caller keeps the rest pending and offers it again on its next call (the cursors follow the
    // device, as a real sound card's do). Only what would leave more than `max_pending` frames
    // pending is skipped (a host hitch, a stalled device), with the same fades as AdvanceClock.
    // With no live consumer (headless) it consumes everything, as AdvanceClock does.
    // Guest threads are fibers on one host thread: a host sleep inside an import stops every
    // guest thread, not only the one producing audio (docs/sintomas.md).
    virtual uint32_t AdvanceClockNoWait(uint32_t output_frames, uint32_t max_pending) = 0;
    virtual uint32_t OutputSampleRate() const = 0;
    virtual uint32_t OutputChannels() const = 0;
    // Headless only (MACKY_NO_AUDIO=1 or no device): pops mixed interleaved float frames
    // (OutputChannels() per frame) from the FIFO. Returns 0 while a live device consumes it.
    virtual uint32_t ReadMixedOutput(float* out, uint32_t frames) = 0;
    // Headless only: runs exactly what the device callback does with the FIFO (250 ms jitter
    // buffer, 10 ms fade-in/fade-out at every underrun) and always fills `frames`, padding with
    // silence. Returns how many FIFO frames it consumed.
    virtual uint32_t RenderDeviceOutput(float* out, uint32_t frames) = 0;
};

HRESULT DirectSoundCreate(const void* guid_device, IDirectSound** pp_ds, void* unk_outer);

// Microseconds producers have spent waiting for FIFO room (AdvanceClock's backpressure sleep),
// summed over every DirectSound instance since the process started. Monotonic and non-destructive
// (the [audio-dump] "backpressure=" figure resets itself): AdvanceClockNoWait must never add to it.
uint64_t DirectSoundHostWaitMicros();

// Output frames the mixer has skipped instead of mixing (FIFO full or a jump past the step cap),
// summed over every DirectSound instance since the process started. Monotonic and non-destructive
// (the [audio-dump] dropped_* figures reset themselves). The same quantity audio.dropped.ms shows.
uint64_t DirectSoundDroppedFrames();

// Times a live device (or the MACKY_DUMP_AUDIO fake one) ran out of FIFO and faded to silence,
// summed over every DirectSound instance since the process started. Each one is an audible cut:
// the producer (the guest's mixer thread) did not pump for longer than the FIFO holds (~50-80 ms).
uint64_t DirectSoundUnderruns();

// Longest real-time gap between two producer calls (AdvanceClock / AdvanceClockNoWait: a guest
// thread's DirectSound call pumped the clock into the FIFO) since the previous call, which resets it.
// Over the FIFO's ~80 ms the device underruns; [perf] prints it as pump_gap_max.
uint64_t DirectSoundTakeMaxPumpGapMicros();

// Tests only: stops (true) or resumes the MACKY_DUMP_AUDIO fake device, a device that stops
// draining (output paused, device lost). Never touches a real AudioQueue.
void DirectSoundPauseDumpDevice(bool paused);

// Spatial output (MACKY_AUDIO_ESPACIAL=0|1|auto, default auto). When the device has one or two
// channels and the mix carries anything beyond FL/FR (centre, LFE, surrounds, 3D sources), the
// 8-channel mix goes through Apple's AUSpatialMixer as an ambience bed instead of the flat
// stereo fold; it stays on 10 s after the last surround frame and crossfades in and out. With
// only FL/FR content the output is bit for bit the flat fold. `1` sends everything through the
// mixer on a stereo device, `0` never. MACKY_AUDIO_ESPACIAL_SALIDA=speakers|headphones|external
// forces the mixer's output type (otherwise it follows the default device: built-in speakers,
// headphones on the jack, Bluetooth or USB, anything else external).
// Output frames rendered through AUSpatialMixer, summed over every DirectSound instance since the
// process started. Monotonic.
uint64_t DirectSoundSpatialFrames();

// Tests only: makes the spatial mixer fail. 0 = normal, 1 = creating it fails (new DirectSound
// instances), 2 = its next render fails (live ones). Either way the output is the flat fold.
void DirectSoundFailSpatialForTests(int mode);

} // namespace macky
