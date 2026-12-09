// macky_sonda_audio: plays a beep on each channel of a 5.1 DirectSound buffer, one after the
// other (FL, FR, C, LFE, Ls, Rs), through macky-core's own DirectSound on the Mac's default
// output, the same path a game takes (external clock, FIFO, device callback). To hear the
// spatial output (AUSpatialMixer) against the flat stereo fold:
//
//   build/macky_sonda_audio                              # auto: spatial on a stereo device
//   MACKY_AUDIO_ESPACIAL=0 build/macky_sonda_audio       # flat fold, as before
//   MACKY_AUDIO_ESPACIAL_SALIDA=headphones build/macky_sonda_audio
//
// Arguments: [seconds per channel, default 2] [channel names to play, default all: FL FR C LFE Ls Rs].
// The [audio] espacial line on stderr says whether the mixer is on, for which output and device.

#include "macky/dsound.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Channel {
    const char* name;
    const char* label;
    double hz;
};

// Channel order of a WAVEFORMATEXTENSIBLE with mask 0x3F (KSAUDIO_SPEAKER_5POINT1).
constexpr Channel kChannels[6] = {
    {"FL", "frontal izquierdo", 440.0}, {"FR", "frontal derecho", 440.0},
    {"C", "centro", 440.0},             {"LFE", "subwoofer (LFE)", 55.0},
    {"Ls", "surround izquierdo", 440.0}, {"Rs", "surround derecho", 440.0},
};

constexpr uint32_t kRate = 44100;
constexpr uint32_t kLoopFrames = kRate; // 1 s: 0.6 s beep, 0.4 s silence

// One second of a 0.6 s beep (20 ms ramps) on channel `ch` of a 6-channel 16-bit buffer.
void FillBeep(macky::IDirectSoundBuffer* buf, uint32_t ch, double hz) {
    void* p = nullptr;
    macky::DWORD n = 0;
    if (buf->Lock(0, 0, &p, &n, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) != macky::DS_OK) return;
    auto* s = static_cast<int16_t*>(p);
    const uint32_t beep = kRate * 6 / 10, ramp = kRate / 50;
    for (uint32_t f = 0; f < n / 12u; ++f) {
        double v = 0.0;
        if (f < beep) {
            const double env = std::min({1.0, static_cast<double>(f) / ramp, static_cast<double>(beep - f) / ramp});
            v = 0.35 * env * std::sin(2.0 * M_PI * hz * f / kRate);
        }
        for (uint32_t c = 0; c < 6; ++c) s[f * 6 + c] = c == ch ? static_cast<int16_t>(std::lrint(v * 32767.0)) : int16_t{0};
    }
    buf->Unlock(p, n, nullptr, 0);
}

} // namespace

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 2.0;
    if (seconds <= 0.0) {
        std::fprintf(stderr, "uso: macky_sonda_audio [segundos por canal] [FL FR C LFE Ls Rs]\n");
        return 2;
    }
    std::vector<int> order;
    for (int a = 2; a < argc; ++a) {
        for (int c = 0; c < 6; ++c) {
            if (std::strcmp(argv[a], kChannels[c].name) == 0) order.push_back(c);
        }
    }
    if (order.empty()) order = {0, 1, 2, 3, 4, 5};

    macky::IDirectSound* ds = nullptr;
    if (macky::DirectSoundCreate(nullptr, &ds, nullptr) != macky::DS_OK || !ds) {
        std::fprintf(stderr, "DirectSoundCreate falló\n");
        return 1;
    }
    ds->UseExternalClock();
    std::printf("Dispositivo con %u canales. MACKY_AUDIO_ESPACIAL=%s\n", ds->OutputChannels(),
                std::getenv("MACKY_AUDIO_ESPACIAL") ? std::getenv("MACKY_AUDIO_ESPACIAL") : "auto");

    macky::WAVEFORMATEXTENSIBLE x{};
    x.Format.wFormatTag = macky::WAVE_FORMAT_EXTENSIBLE;
    x.Format.nChannels = 6;
    x.Format.nSamplesPerSec = kRate;
    x.Format.wBitsPerSample = 16;
    x.Format.nBlockAlign = 12;
    x.Format.nAvgBytesPerSec = kRate * 12;
    x.Format.cbSize = 22;
    x.wValidBitsPerSample = 16;
    x.dwChannelMask = 0x3F; // FL FR FC LFE BL BR
    macky::DSBUFFERDESC desc{};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = macky::DSBCAPS_CTRLVOLUME;
    desc.dwBufferBytes = kLoopFrames * 12u;
    desc.lpwfxFormat = &x.Format;
    macky::IDirectSoundBuffer* buf = nullptr;
    if (ds->CreateSoundBuffer(&desc, &buf, nullptr) != macky::DS_OK || !buf) {
        std::fprintf(stderr, "CreateSoundBuffer falló\n");
        ds->Release();
        return 1;
    }

    // The guest clock: 10 ms per tick on the wall clock, like a game's mixer thread.
    constexpr uint32_t kTick = kRate / 100;
    for (int c : order) {
        std::printf("> %-3s %s (%.0f Hz)\n", kChannels[c].name, kChannels[c].label, kChannels[c].hz);
        std::fflush(stdout);
        buf->Stop();
        FillBeep(buf, static_cast<uint32_t>(c), kChannels[c].hz);
        buf->SetCurrentPosition(0);
        buf->Play(0, 0, macky::DSBPLAY_LOOPING);
        auto next = std::chrono::steady_clock::now();
        const int ticks = static_cast<int>(seconds * 100.0);
        for (int t = 0; t < ticks; ++t) {
            ds->AdvanceClock(kTick);
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
        }
    }
    buf->Stop();
    // Let the FIFO and the device play out.
    for (int t = 0; t < 30; ++t) {
        ds->AdvanceClock(kTick);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("Cuadros por AUSpatialMixer: %llu\n", static_cast<unsigned long long>(macky::DirectSoundSpatialFrames()));
    buf->Release();
    ds->Release();
    return 0;
}
