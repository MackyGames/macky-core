#include "macky/dev_console.hpp"
#include "macky/dsound.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/winmm.hpp"

#include <algorithm>
#include <unistd.h>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

#define CHECK(expr)                                                     \
    do {                                                                \
        if (!(expr)) {                                                  \
            std::cerr << "CHECK failed: " #expr "\n";                   \
            std::abort();                                               \
        }                                                               \
    } while (0)

namespace {

void WriteU32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    std::memcpy(b.data() + off, &v, 4);
}

void WriteU16(std::vector<uint8_t>& b, size_t off, uint16_t v) {
    std::memcpy(b.data() + off, &v, 2);
}

void TestWinmmTimeAndWavMmio(const fs::path& game_root) {
    CHECK(macky::timeBeginPeriod(1) == macky::TIMERR_NOERROR);
    const macky::DWORD t0 = macky::timeGetTime();
    const macky::DWORD t1 = macky::timeGetTime();
    CHECK(t1 >= t0);
    CHECK(macky::timeEndPeriod(1) == macky::TIMERR_NOERROR);

    // Build a minimal 16-bit mono PCM WAV file
    std::vector<uint8_t> wav(44 + 8, 0);
    std::memcpy(wav.data() + 0, "RIFF", 4);
    WriteU32(wav, 4, 44);
    std::memcpy(wav.data() + 8, "WAVE", 4);
    std::memcpy(wav.data() + 12, "fmt ", 4);
    WriteU32(wav, 16, 16);
    WriteU16(wav, 20, 1);     // PCM
    WriteU16(wav, 22, 1);     // mono
    WriteU32(wav, 24, 44100); // sample rate
    WriteU32(wav, 28, 88200);
    WriteU16(wav, 32, 2);
    WriteU16(wav, 34, 16);
    std::memcpy(wav.data() + 36, "data", 4);
    WriteU32(wav, 40, 8);
    WriteU16(wav, 44, 1000);
    WriteU16(wav, 46, 2000);
    WriteU16(wav, 48, 3000);
    WriteU16(wav, 50, 4000);

    fs::create_directories(game_root / "Sound");
    {
        std::ofstream out(game_root / "Sound" / "Test.wav", std::ios::binary);
        out.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    }

    macky::HMMIO hm = macky::mmioOpenA("C:\\sound\\test.wav", nullptr, macky::MMIO_READ);
    CHECK(hm != nullptr);

    macky::MMCKINFO riff{};
    riff.fccType = macky::MakeFourCC('W', 'A', 'V', 'E');
    CHECK(macky::mmioDescend(hm, &riff, nullptr, macky::MMIO_FINDRIFF) == macky::MMSYSERR_NOERROR);

    macky::MMCKINFO fmt_ck{};
    fmt_ck.ckid = macky::MakeFourCC('f', 'm', 't', ' ');
    CHECK(macky::mmioDescend(hm, &fmt_ck, &riff, macky::MMIO_FINDCHUNK) == macky::MMSYSERR_NOERROR);
    macky::WAVEFORMATEX wfx{};
    CHECK(macky::mmioRead(hm, reinterpret_cast<char*>(&wfx), 16) == 16);
    CHECK(wfx.nSamplesPerSec == 44100);
    CHECK(macky::mmioAscend(hm, &fmt_ck, 0) == macky::MMSYSERR_NOERROR);

    macky::MMCKINFO data_ck{};
    data_ck.ckid = macky::MakeFourCC('d', 'a', 't', 'a');
    CHECK(macky::mmioDescend(hm, &data_ck, &riff, macky::MMIO_FINDCHUNK) == macky::MMSYSERR_NOERROR);
    CHECK(data_ck.cksize == 8);

    CHECK(macky::mmioClose(hm, 0) == macky::MMSYSERR_NOERROR);
}

void TestDirectSoundCoreAudio() {
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    CHECK(ds != nullptr);
    CHECK(ds->SetCooperativeLevel(nullptr, macky::DSSCL_PRIORITY) == macky::DS_OK);
    CHECK(ds->SetSpeakerConfig(macky::DSSPEAKER_7POINT1) == macky::DS_OK);
    macky::DWORD spk = 0;
    CHECK(ds->GetSpeakerConfig(&spk) == macky::DS_OK);
    CHECK(spk == macky::DSSPEAKER_7POINT1);

    // Primary buffer + 3D listener
    macky::DSBUFFERDESC prim_desc{};
    prim_desc.dwSize = sizeof(prim_desc);
    prim_desc.dwFlags = macky::DSBCAPS_PRIMARYBUFFER | macky::DSBCAPS_CTRL3D;
    macky::IDirectSoundBuffer* prim = nullptr;
    CHECK(ds->CreateSoundBuffer(&prim_desc, &prim, nullptr) == macky::DS_OK);
    auto* listener = prim->As3DListener();
    CHECK(listener->SetPosition(0.0f, 0.0f, 0.0f, macky::DS3D_IMMEDIATE) == macky::DS_OK);
    CHECK(listener->SetOrientation(0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, macky::DS3D_IMMEDIATE) == macky::DS_OK);

    macky::DSCAPS caps{};
    caps.dwSize = sizeof(caps);
    CHECK(ds->GetCaps(&caps) == macky::DS_OK);
    CHECK(caps.dwMaxSecondarySampleRate >= 44100);

    macky::WAVEFORMATEX wfx{};
    wfx.wFormatTag = 1;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = 44100;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 2;
    wfx.nAvgBytesPerSec = 88200;

    macky::DSBUFFERDESC desc{};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = macky::DSBCAPS_CTRLVOLUME | macky::DSBCAPS_CTRLPAN | macky::DSBCAPS_CTRL3D;
    desc.dwBufferBytes = 4096;
    desc.lpwfxFormat = &wfx;

    macky::IDirectSoundBuffer* buf = nullptr;
    CHECK(ds->CreateSoundBuffer(&desc, &buf, nullptr) == macky::DS_OK);
    CHECK(buf != nullptr);
    auto* src3d = buf->As3DBuffer();
    CHECK(src3d->SetPosition(2.0f, 0.0f, -1.0f, macky::DS3D_IMMEDIATE) == macky::DS_OK);
    CHECK(src3d->SetMinDistance(1.0f, macky::DS3D_IMMEDIATE) == macky::DS_OK);
    CHECK(src3d->SetMaxDistance(50.0f, macky::DS3D_IMMEDIATE) == macky::DS_OK);

    void* p1 = nullptr;
    macky::DWORD b1 = 0;
    CHECK(buf->Lock(0, 4096, &p1, &b1, nullptr, nullptr, 0) == macky::DS_OK);
    CHECK(p1 != nullptr && b1 == 4096);
    std::memset(p1, 0, b1); // silent buffer for automated test
    CHECK(buf->Unlock(p1, b1, nullptr, 0) == macky::DS_OK);

    CHECK(buf->SetVolume(-600) == macky::DS_OK);
    CHECK(buf->SetPan(0) == macky::DS_OK);
    CHECK(buf->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);

    macky::DWORD status = 0;
    CHECK(buf->GetStatus(&status) == macky::DS_OK);
    CHECK((status & (macky::DSBSTATUS_PLAYING | macky::DSBSTATUS_LOOPING)) == (macky::DSBSTATUS_PLAYING | macky::DSBSTATUS_LOOPING));

    CHECK(buf->Stop() == macky::DS_OK);
    buf->Release();
    prim->Release();
    ds->Release();
}

macky::WAVEFORMATEX Pcm(uint16_t channels, uint32_t rate, uint16_t bits) {
    macky::WAVEFORMATEX wfx{};
    wfx.wFormatTag = 1;
    wfx.nChannels = channels;
    wfx.nSamplesPerSec = rate;
    wfx.wBitsPerSample = bits;
    wfx.nBlockAlign = static_cast<uint16_t>(channels * bits / 8);
    wfx.nAvgBytesPerSec = rate * wfx.nBlockAlign;
    return wfx;
}

macky::IDirectSoundBuffer* MakeBuffer(macky::IDirectSound* ds, macky::WAVEFORMATEX& wfx, macky::DWORD bytes) {
    macky::DSBUFFERDESC desc{};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = macky::DSBCAPS_CTRLVOLUME | macky::DSBCAPS_CTRLPAN | macky::DSBCAPS_CTRLFREQUENCY;
    desc.dwBufferBytes = bytes;
    desc.lpwfxFormat = &wfx;
    macky::IDirectSoundBuffer* buf = nullptr;
    CHECK(ds->CreateSoundBuffer(&desc, &buf, nullptr) == macky::DS_OK && buf);
    return buf;
}

// Fills the whole buffer with one 16-bit value per sample (any channel count).
void FillConstant16(macky::IDirectSoundBuffer* buf, int16_t value) {
    void* p1 = nullptr;
    void* p2 = nullptr;
    macky::DWORD b1 = 0, b2 = 0;
    CHECK(buf->Lock(0, 0, &p1, &b1, &p2, &b2, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
    for (macky::DWORD i = 0; i < b1 / 2; ++i) std::memcpy(static_cast<uint8_t*>(p1) + i * 2, &value, 2);
    CHECK(buf->Unlock(p1, b1, p2, b2) == macky::DS_OK);
}

bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

// Mixes `frames` on the external clock and returns the last stereo frame of the headless FIFO.
void RenderLast(macky::IDirectSound* ds, uint32_t frames, float& l, float& r) {
    ds->AdvanceClock(frames);
    std::vector<float> out(frames * 2, 0.0f);
    CHECK(ds->OutputChannels() == 2);
    CHECK(ds->ReadMixedOutput(out.data(), frames) == frames);
    l = out[(frames - 1) * 2 + 0];
    r = out[(frames - 1) * 2 + 1];
}

// The guest bridge path: external (virtual) clock, ring-buffer streaming like the Sims 2 SND
// mixer thread (0x10a8831, 10 ms ticks): Lock at the write cursor, wrap, Play(LOOPING).
void TestDirectSoundStreamingRing() {
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    ds->UseExternalClock();
    CHECK(ds->OutputSampleRate() == 44100);

    // 16-bit mono 44.1 kHz ring of 8192 bytes (4096 frames).
    macky::WAVEFORMATEX mono = Pcm(1, 44100, 16);
    macky::IDirectSoundBuffer* ring = MakeBuffer(ds, mono, 8192);

    // Wrap-around Lock: 2000 bytes from 7000 -> 1192 at the end + 808 at the start.
    void* p1 = nullptr;
    void* p2 = nullptr;
    macky::DWORD b1 = 0, b2 = 0;
    CHECK(ring->Lock(7000, 2000, &p1, &b1, &p2, &b2, 0) == macky::DS_OK);
    CHECK(b1 == 1192 && b2 == 808 && p1 && p2);
    CHECK(static_cast<uint8_t*>(p1) - static_cast<uint8_t*>(p2) == 7000);
    CHECK(ring->Unlock(p1, b1, p2, b2) == macky::DS_OK);

    FillConstant16(ring, 16384); // 0.5 full scale
    macky::DWORD play = 1, write = 0;
    CHECK(ring->GetCurrentPosition(&play, &write) == macky::DS_OK);
    CHECK(play == 0);
    CHECK(write == 1322); // 15 ms lead: 661 frames * 2 bytes

    // Stopped buffers do not move.
    ds->AdvanceClock(441);
    CHECK(ring->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 0);
    std::vector<float> drain(441 * 2);
    CHECK(ds->ReadMixedOutput(drain.data(), 441) == 441);

    CHECK(ring->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    float l = 0.0f, r = 0.0f;
    RenderLast(ds, 441, l, r); // one 10 ms tick
    CHECK(ring->GetCurrentPosition(&play, &write) == macky::DS_OK);
    CHECK(play == 882);
    CHECK(Near(l, 0.5f) && Near(r, 0.5f));

    // Lock from the write cursor lands exactly on it.
    CHECK(ring->Lock(0, 64, &p1, &b1, nullptr, nullptr, macky::DSBLOCK_FROMWRITECURSOR) == macky::DS_OK);
    void* base = nullptr;
    macky::DWORD whole = 0;
    CHECK(ring->Unlock(p1, b1, nullptr, 0) == macky::DS_OK);
    CHECK(ring->Lock(0, 0, &base, &whole, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
    CHECK(whole == 8192);
    CHECK(static_cast<uint8_t*>(p1) - static_cast<uint8_t*>(base) == static_cast<long>(write));
    CHECK(ring->Unlock(base, whole, nullptr, 0) == macky::DS_OK);

    // Looping wrap: 4096 more frames (two ticks under the 50 ms step cap) bring the cursor back to 882.
    RenderLast(ds, 2048, l, r);
    RenderLast(ds, 2048, l, r);
    CHECK(ring->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 882);
    macky::DWORD status = 0;
    CHECK(ring->GetStatus(&status) == macky::DS_OK);
    CHECK(status == (macky::DSBSTATUS_PLAYING | macky::DSBSTATUS_LOOPING));

    // Volume: -600 hundredths of dB = 10^(-0.3) linear.
    const float g6 = std::pow(10.0f, -0.3f);
    CHECK(ring->SetVolume(-600) == macky::DS_OK);
    macky::LONG vol = 0;
    CHECK(ring->GetVolume(&vol) == macky::DS_OK && vol == -600);
    RenderLast(ds, 64, l, r);
    CHECK(Near(l, 0.5f * g6) && Near(r, 0.5f * g6));
    CHECK(ring->SetVolume(macky::DSBVOLUME_MIN) == macky::DS_OK);
    RenderLast(ds, 64, l, r);
    CHECK(l == 0.0f && r == 0.0f);
    CHECK(ring->SetVolume(1) == macky::DSERR_INVALIDPARAM);
    CHECK(ring->SetVolume(0) == macky::DS_OK);

    // Pan attenuates only the opposite side.
    CHECK(ring->SetPan(600) == macky::DS_OK);
    RenderLast(ds, 64, l, r);
    CHECK(Near(l, 0.5f * g6) && Near(r, 0.5f));
    CHECK(ring->SetPan(macky::DSBPAN_LEFT) == macky::DS_OK);
    RenderLast(ds, 64, l, r);
    CHECK(Near(l, 0.5f) && r == 0.0f);
    macky::LONG pan = 0;
    CHECK(ring->GetPan(&pan) == macky::DS_OK && pan == macky::DSBPAN_LEFT);
    CHECK(ring->SetPan(0) == macky::DS_OK);

    // Two active buffers sum (0.5 + 0.25 = 0.75, no clipping); over full scale clamps to 1.
    macky::WAVEFORMATEX stereo = Pcm(2, 44100, 16);
    macky::IDirectSoundBuffer* second = MakeBuffer(ds, stereo, 8192);
    FillConstant16(second, 8192); // 0.25
    CHECK(second->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    RenderLast(ds, 128, l, r);
    CHECK(Near(l, 0.75f) && Near(r, 0.75f));
    FillConstant16(second, 32767);
    RenderLast(ds, 128, l, r);
    CHECK(l == 1.0f && r == 1.0f);
    CHECK(second->Stop() == macky::DS_OK);
    CHECK(second->GetStatus(&status) == macky::DS_OK && status == 0);
    second->Release();

    // Resampling: 22.05 kHz 8-bit mono advances half a source frame per output frame.
    macky::WAVEFORMATEX low = Pcm(1, 22050, 8);
    macky::IDirectSoundBuffer* slow = MakeBuffer(ds, low, 22050);
    {
        void* q = nullptr;
        macky::DWORD qb = 0;
        CHECK(slow->Lock(0, 0, &q, &qb, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
        std::memset(q, 192, qb); // (192-128)/128 = 0.5
        CHECK(slow->Unlock(q, qb, nullptr, 0) == macky::DS_OK);
    }
    CHECK(ring->Stop() == macky::DS_OK);
    CHECK(slow->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    RenderLast(ds, 882, l, r);
    CHECK(slow->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 441);
    CHECK(Near(l, 0.5f) && Near(r, 0.5f));
    macky::DWORD freq = 0;
    CHECK(slow->SetFrequency(44100) == macky::DS_OK);
    CHECK(slow->GetFrequency(&freq) == macky::DS_OK && freq == 44100);
    CHECK(slow->SetFrequency(macky::DSBFREQUENCY_ORIGINAL) == macky::DS_OK);
    CHECK(slow->GetFrequency(&freq) == macky::DS_OK && freq == 22050);
    slow->Release();

    // One-shot: stops after the last sample and rewinds to 0.
    macky::IDirectSoundBuffer* shot = MakeBuffer(ds, mono, 1000); // 500 frames
    FillConstant16(shot, 16384);
    CHECK(shot->Play(0, 0, 0) == macky::DS_OK);
    CHECK(shot->GetStatus(&status) == macky::DS_OK && status == macky::DSBSTATUS_PLAYING);
    RenderLast(ds, 400, l, r);
    CHECK(shot->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 800);
    RenderLast(ds, 200, l, r);
    CHECK(shot->GetStatus(&status) == macky::DS_OK && status == 0);
    CHECK(shot->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 0);
    CHECK(l == 0.0f && r == 0.0f);
    shot->Release();

    // A full FIFO with nobody draining still advances cursors (they never stall the guest).
    CHECK(ring->SetCurrentPosition(0) == macky::DS_OK);
    CHECK(ring->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    ds->AdvanceClock(44100 + 100);
    CHECK(ring->GetCurrentPosition(&play, nullptr) == macky::DS_OK);
    CHECK(play == ((44100 + 100) % 4096) * 2);

    // IDirectSound released before its buffer: the buffer keeps the mixer alive.
    CHECK(ring->Stop() == macky::DS_OK);
    ds->Release();
    CHECK(ring->GetStatus(&status) == macky::DS_OK && status == 0);
    ring->Release();
}

float MaxStep(const std::vector<float>& stereo, float prev_l, float prev_r) {
    float worst = 0.0f;
    for (size_t i = 0; i + 1 < stereo.size(); i += 2) {
        worst = std::max(worst, std::max(std::fabs(stereo[i] - prev_l), std::fabs(stereo[i + 1] - prev_r)));
        prev_l = stereo[i];
        prev_r = stereo[i + 1];
    }
    return worst;
}

// Device path with a guest clock slower than real time (0.5x): the jitter buffer must start
// after 50 ms, fade in, and on starvation fade out to silence. A DC level at 0.5 makes any
// hard cut show up as a 0.5 step; the 10 ms ramps allow at most 0.5/441 per frame.
void TestDeviceUnderrunFades() {
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    ds->UseExternalClock();
    macky::WAVEFORMATEX mono = Pcm(1, 44100, 16);
    macky::IDirectSoundBuffer* ring = MakeBuffer(ds, mono, 8192);
    FillConstant16(ring, 16384);
    CHECK(ring->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);

    constexpr uint32_t kDev = 512; // the AudioQueue buffer size
    constexpr int kCallbacks = 1034; // 12 s of device time
    constexpr float kMaxStep = 0.5f / 441.0f + 1e-4f;
    std::vector<float> out(kDev * 2);
    float prev_l = 0.0f, prev_r = 0.0f, worst = 0.0f;
    uint32_t starts = 0, stops = 0;
    bool sounding = false;
    // The guest produces 256 frames per 512 the device plays.
    for (int cb = 0; cb < kCallbacks; ++cb) {
        ds->AdvanceClock(kDev / 2);
        ds->RenderDeviceOutput(out.data(), kDev);
        worst = std::max(worst, MaxStep(out, prev_l, prev_r));
        for (uint32_t i = 0; i < kDev; ++i) {
            const bool now = out[i * 2] != 0.0f;
            if (now && !sounding) ++starts;
            if (!now && sounding) ++stops;
            sounding = now;
        }
        prev_l = out[(kDev - 1) * 2];
        prev_r = out[(kDev - 1) * 2 + 1];
    }
    CHECK(worst <= kMaxStep);
    // At 0.5x a 50 ms prebuffer plays ~80 ms and refills ~90 ms (one cycle per ~15 callbacks):
    // clean gaps at ~6 Hz, never a start/stop on every callback.
    CHECK(starts >= kCallbacks / 20 && starts <= kCallbacks / 10);
    CHECK(stops + 1 >= starts);

    // Producer stops entirely: the device fades out and stays silent (no garbage, no repeat).
    for (int cb = 0; cb < 30; ++cb) {
        ds->RenderDeviceOutput(out.data(), kDev);
        worst = std::max(worst, MaxStep(out, prev_l, prev_r));
        prev_l = out[(kDev - 1) * 2];
        prev_r = out[(kDev - 1) * 2 + 1];
    }
    CHECK(worst <= kMaxStep);
    CHECK(prev_l == 0.0f && prev_r == 0.0f);

    ring->Release();
    ds->Release();
}

// A 250 ms virtual-clock jump must not loop the guest ring (4096 frames = 93 ms) as a buzz:
// only the first 50 ms is mixed, it fades out, the cursor still lands on virtual time, and
// the next tick fades back in.
void TestLargeClockJump() {
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    ds->UseExternalClock();
    macky::WAVEFORMATEX mono = Pcm(1, 44100, 16);
    macky::IDirectSoundBuffer* ring = MakeBuffer(ds, mono, 8192);
    // Frames [0, 2205) are fresh (+0.5); the rest of the ring is stale data (-0.5).
    {
        void* p = nullptr;
        macky::DWORD n = 0;
        CHECK(ring->Lock(0, 0, &p, &n, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
        auto* s = static_cast<int16_t*>(p);
        for (macky::DWORD i = 0; i < n / 2; ++i) s[i] = i < 2205 ? 16384 : -16384;
        CHECK(ring->Unlock(p, n, nullptr, 0) == macky::DS_OK);
    }
    CHECK(ring->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);

    constexpr uint32_t kJump = 11025; // 250 ms
    ds->AdvanceClock(kJump);
    macky::DWORD play = 0;
    CHECK(ring->GetCurrentPosition(&play, nullptr) == macky::DS_OK);
    CHECK(play == (kJump % 4096) * 2);

    std::vector<float> out(kJump * 2, 0.0f);
    const uint32_t got = ds->ReadMixedOutput(out.data(), kJump);
    CHECK(got == 2205);
    for (uint32_t i = 0; i < got; ++i) CHECK(out[i * 2] >= 0.0f); // never a stale (-0.5) frame
    CHECK(Near(out[0], 0.5f));
    CHECK(out[(got - 1) * 2] == 0.0f);                              // faded out
    CHECK(MaxStep(out, 0.5f, 0.5f) <= 0.5f / 441.0f + 1e-4f);

    // Next tick resumes with a fade-in, not a step.
    ds->AdvanceClock(441);
    std::vector<float> tick(441 * 2, 0.0f);
    CHECK(ds->ReadMixedOutput(tick.data(), 441) == 441);
    CHECK(std::fabs(tick[0]) <= 0.5f / 441.0f + 1e-4f);
    CHECK(MaxStep(tick, 0.0f, 0.0f) <= 0.5f / 441.0f + 1e-4f);

    ring->Release();
    ds->Release();
}

// The Sims 2 calls DirectSoundCreate twice. Each instance has its own mixer, FIFO and
// cursors; neither moves or mixes the other's buffers, and releasing one leaves the other intact.
void TestTwoDirectSoundInstances() {
    macky::IDirectSound* a = nullptr;
    macky::IDirectSound* b = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &a, nullptr) == macky::DS_OK);
    CHECK(macky::DirectSoundCreate(nullptr, &b, nullptr) == macky::DS_OK);
    CHECK(a != b);
    a->UseExternalClock();
    b->UseExternalClock();
    macky::WAVEFORMATEX mono = Pcm(1, 44100, 16);
    macky::IDirectSoundBuffer* ba = MakeBuffer(a, mono, 8192);
    macky::IDirectSoundBuffer* bb = MakeBuffer(b, mono, 8192);
    FillConstant16(ba, 16384); // 0.5
    FillConstant16(bb, 8192);  // 0.25
    CHECK(ba->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    CHECK(bb->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);

    float l = 0.0f, r = 0.0f;
    RenderLast(a, 441, l, r);
    CHECK(Near(l, 0.5f) && Near(r, 0.5f));
    RenderLast(b, 882, l, r);
    CHECK(Near(l, 0.25f) && Near(r, 0.25f));
    macky::DWORD pa = 0, pb = 0;
    CHECK(ba->GetCurrentPosition(&pa, nullptr) == macky::DS_OK && pa == 882);
    CHECK(bb->GetCurrentPosition(&pb, nullptr) == macky::DS_OK && pb == 1764);

    ba->Release();
    a->Release();
    RenderLast(b, 441, l, r);
    CHECK(Near(l, 0.25f) && Near(r, 0.25f));
    CHECK(bb->GetCurrentPosition(&pb, nullptr) == macky::DS_OK && pb == 2646);
    bb->Release();
    b->Release();
}

// MACKY_DUMP_AUDIO gives the headless mixer a fake device that drains on the wall clock and
// records what it plays. The ring is a mono sawtooth (period 4096 frames, +16 per frame), so any
// skipped or repeated frame is a broken step in what the device played.
struct SawtoothRig {
    macky::IDirectSound* ds = nullptr;
    macky::IDirectSoundBuffer* ring = nullptr;
    fs::path wav; // MACKY_DUMP_AUDIO base: the mixer names later instances "<base>.<n>.wav"
    uint64_t dropped0 = 0;  // macky::DirectSoundDroppedFrames() when the rig started
    uint64_t dropped = 0;   // frames the mixer skipped during this rig (set by StopSawtooth)
};

SawtoothRig StartSawtooth(const fs::path& wav) {
    SawtoothRig rig;
    rig.wav = wav;
    rig.dropped0 = macky::DirectSoundDroppedFrames();
    setenv("MACKY_DUMP_AUDIO", wav.c_str(), 1);
    CHECK(macky::DirectSoundCreate(nullptr, &rig.ds, nullptr) == macky::DS_OK);
    unsetenv("MACKY_DUMP_AUDIO");
    rig.ds->UseExternalClock();
    macky::WAVEFORMATEX mono = Pcm(1, 44100, 16);
    rig.ring = MakeBuffer(rig.ds, mono, 8192);
    void* p = nullptr;
    macky::DWORD n = 0;
    CHECK(rig.ring->Lock(0, 0, &p, &n, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
    auto* s = static_cast<int16_t*>(p);
    for (macky::DWORD i = 0; i < n / 2; ++i) s[i] = static_cast<int16_t>((static_cast<int>(i) - 2048) * 16);
    CHECK(rig.ring->Unlock(p, n, nullptr, 0) == macky::DS_OK);
    CHECK(rig.ring->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    return rig;
}

// Lets the device drain the rest, closes the WAV and returns its left channel.
std::vector<int16_t> StopSawtooth(SawtoothRig& rig) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    rig.ring->Release();
    rig.ds->Release(); // joins the fake device and closes the WAV
    rig.dropped = macky::DirectSoundDroppedFrames() - rig.dropped0;
    fs::path path = rig.wav;
    for (int n = 1; !fs::exists(path) && n < 64; ++n) path = rig.wav.string() + "." + std::to_string(n) + ".wav";
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(bytes.size() > 44);
    std::vector<int16_t> left;
    for (size_t off = 44; off + 4 <= bytes.size(); off += 4) {
        int16_t l = 0;
        std::memcpy(&l, bytes.data() + off, 2);
        left.push_back(l);
    }
    return left;
}

// Accounting for the sawtooth the fake device played, exact where timing cannot matter:
//  * `produced` frames were offered; the mixer reports `dropped` of them as skipped (the cumulative
//    DirectSoundDroppedFrames(), not the resettable [audio-dump] figure). The device must have
//    played produced - dropped frames in order: any frame lost without being counted as dropped,
//    repeated, or reordered fails. With dropped == 0 that means no gap at all.
//  * Silence the device inserts on its own (an underrun when the machine is loaded) is not audio
//    from the mixer: runs of >= 3 zero frames inside the span are excluded from the count. The
//    sawtooth has a single zero per 4096-frame period, so it never forms such a run.
//  * Fades: a skip fades the audio written before it out and the next segment in (10 ms), and an
//    underrun does the same around its silence. Faded frames still sound and still count; only the
//    zero-valued frames at the ends of a fade can be mistaken for silence, so the length may be off
//    by 2 at the ends and by 4 per silence run.
//  * Away from fades (steps of 16 +-2, three in a row on both sides) the sawtooth must climb one
//    step per frame: a repeat (step ~0) or a backward step fails, and the frames a larger step
//    skips (step ~16k) are added up and must not exceed `dropped`.
void CheckSawtoothIntact(const std::vector<int16_t>& left, size_t produced, uint64_t dropped) {
    size_t first = 0, last = left.size();
    while (first < last && left[first] == 0) ++first;
    while (last > first && left[last - 1] == 0) --last;
    size_t silent = 0, runs = 0;
    for (size_t i = first; i < last;) {
        if (left[i] != 0) { ++i; continue; }
        size_t j = i;
        while (j < last && left[j] == 0) ++j;
        if (j - i >= 3) { silent += j - i; ++runs; }
        i = j;
    }
    const int64_t heard = static_cast<int64_t>(last - first) - static_cast<int64_t>(silent);
    const int64_t expected = static_cast<int64_t>(produced) - static_cast<int64_t>(dropped);
    const int64_t tol = 2 + 4 * static_cast<int64_t>(runs);
    if (heard < expected - tol || heard > expected + tol) {
        std::cerr << "sawtooth: heard=" << heard << " produced=" << produced << " dropped=" << dropped
                  << " silence_runs=" << runs << "\n";
    }
    CHECK(heard >= expected - tol && heard <= expected + tol);

    auto step = [&](size_t i) { return static_cast<int>(static_cast<uint16_t>(left[i] - left[i - 1])); };
    auto clean = [&](size_t i) { return left[i] != 0 && left[i - 1] != 0 && std::abs(step(i) - 16) <= 2; };
    uint64_t skipped_in_steps = 0;
    for (size_t i = first + 4; i + 4 < last; ++i) {
        if (!(clean(i - 3) && clean(i - 2) && clean(i - 1) && clean(i + 1) && clean(i + 2) && clean(i + 3))) continue;
        const int d = step(i);
        if (std::abs(d - 16) <= 2) continue;
        const int k = (d + 8) / 16;                 // frames advanced by this step
        if (d >= 32768 || k < 1) {                  // repeat or backward
            std::cerr << "sawtooth: step " << d << " at frame " << i << "\n";
            CHECK(false);
        }
        skipped_in_steps += static_cast<uint64_t>(k - 1);
    }
    CHECK(skipped_in_steps <= dropped);
}

// Guest clock faster than real time (the Sims 2 main menu ran its deterministic virtual clock at
// ~1.6x): with a live device AdvanceClock waits for it, never drops. Before the fix the FIFO filled
// in 400 ms and ~40% of the music was skipped in spliced chunks.
void TestFastGuestClockBackpressure(const fs::path& tmp) {
    SawtoothRig rig = StartSawtooth(tmp / "heard.wav");
    constexpr uint32_t kTick = 441;
    constexpr uint32_t kTicks = 150; // 1.5 s of guest audio, produced as fast as the CPU allows
    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kTicks; ++i) rig.ds->AdvanceClock(kTick);
    const double produce_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // Without backpressure this loop takes microseconds. With it, the producer can only get
    // 80 ms (high-water mark) ahead of a device that starts after the 50 ms prebuffer: that lead
    // is the latency a click hears on top of the AudioQueue, so it is checked tightly.
    CHECK(produce_s >= 1.5 - 0.08 - 0.06);
    // ...and it never stalls on a timeout (each one is 250 ms of frozen guest). Wall time under a
    // loaded machine is noisy, so this is only a loose backstop.
    if (produce_s > 1.5 + 3.0) std::cerr << "produce_s=" << produce_s << "\n";
    CHECK(produce_s <= 1.5 + 3.0);
    {
        const auto heard = StopSawtooth(rig);
        CheckSawtoothIntact(heard, kTicks * kTick, rig.dropped);
    }
}

// Wall-synced guest clock (the x86 bridge under ClockPolicy::kWallSync): AdvanceClockNoWait never
// sleeps, even with the FIFO at the high-water mark for the whole run, and still nothing is
// skipped. Here the guest is 100 ms ahead of the device: 80 ms fit under the mark, the other 20 ms
// stay pending in the caller and go in as the device drains. With AdvanceClock's wait this is
// where every guest fiber froze (Sims 2 opening the family panel, 2026-12-06).
void TestWallClockNoWaitKeepsCadence(const fs::path& tmp) {
    SawtoothRig rig = StartSawtooth(tmp / "nowait.wav");
    const uint64_t wait_us0 = macky::DirectSoundHostWaitMicros();
    constexpr uint32_t kMaxPending = 2205;          // what the x86 bridge passes: 50 ms
    constexpr uint64_t kLead = 4410;                // guest 100 ms ahead of the device
    constexpr uint64_t kRun = 44100 + 22050;        // 1.5 s of guest audio
    const auto t0 = std::chrono::steady_clock::now();
    auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    uint64_t consumed = 0, max_pending_seen = 0;
    size_t full_calls = 0;
    double worst_call_ms = 0.0;
    for (;;) {
        const uint64_t target = std::min<uint64_t>(static_cast<uint64_t>(since() * 44100.0) + kLead, kRun);
        while (consumed < target) {
            const auto c0 = std::chrono::steady_clock::now();
            const uint32_t done = rig.ds->AdvanceClockNoWait(static_cast<uint32_t>(target - consumed), kMaxPending);
            worst_call_ms = std::max(worst_call_ms, std::chrono::duration<double, std::milli>(
                                                        std::chrono::steady_clock::now() - c0).count());
            if (done == 0) { ++full_calls; break; } // FIFO at the mark: the rest stays pending
            consumed += done;
        }
        max_pending_seen = std::max(max_pending_seen, target - consumed);
        if (consumed == kRun) break;
        CHECK(since() < 60.0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2)); // the guest's other work between calls
    }
    // The real property: the import never waits. The mixer's own wait counter (what [audio-dump]
    // prints as backpressure=) stays put for the whole run, however loaded the machine is.
    CHECK(macky::DirectSoundHostWaitMicros() == wait_us0);
    // Loose backstop only (wall time depends on the scheduler): below the 250 ms of the old wait.
    if (worst_call_ms >= 250.0) std::cerr << "worst_call_ms=" << worst_call_ms << "\n";
    CHECK(worst_call_ms < 250.0);
    CHECK(full_calls > 10);                  // the FIFO really was full (AdvanceClock would have slept)
    CHECK(max_pending_seen <= kMaxPending);  // so nothing was skipped...
    {   // ...and the device heard every frame, in order, but those the mixer reports as dropped
        const auto heard = StopSawtooth(rig);
        CheckSawtoothIntact(heard, kRun, rig.dropped);
    }
}

// Only the excess over max_pending is skipped, at once: a 1 s jump with a full FIFO (a host hitch
// the executor's catch-up hands over in one piece) leaves exactly 50 ms pending, so the extra
// latency it adds is bounded, and the call still returns without waiting.
void TestNoWaitSkipsOnlyBeyondPending(const fs::path& tmp) {
    SawtoothRig rig = StartSawtooth(tmp / "skip.wav");
    const uint64_t wait_us0 = macky::DirectSoundHostWaitMicros();
    constexpr uint32_t kMaxPending = 2205;
    uint32_t filled = 0;
    for (uint32_t d = 0; (d = rig.ds->AdvanceClockNoWait(4410 - filled, kMaxPending)) > 0;) filled += d;
    CHECK(filled >= 3528 - 512 && filled <= 4410); // up to the 80 ms mark (the device may have drained a bit)
    const uint32_t offered = (4410 - filled) + 44100;
    const auto c0 = std::chrono::steady_clock::now();
    const uint32_t done = rig.ds->AdvanceClockNoWait(offered, kMaxPending);
    const double call_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
    CHECK(macky::DirectSoundHostWaitMicros() == wait_us0); // never waited, whatever the scheduler did
    if (call_ms >= 250.0) std::cerr << "call_ms=" << call_ms << "\n";
    CHECK(call_ms < 250.0); // loose backstop: below the old wait
    CHECK(done == offered - kMaxPending);
    macky::DWORD play = 0;
    CHECK(rig.ring->GetCurrentPosition(&play, nullptr) == macky::DS_OK);
    CHECK(play == ((filled + done) * 2u) % 8192u); // the cursor moved past the skipped frames
    StopSawtooth(rig);
}

// audio.dropped.ms / audio.dropped.count: cumulative, published only with the console counters on.
void TestDroppedCounters(const fs::path& tmp) {
    auto find = [](macky::devconsole::detail::CounterTable& t, const char* n, double& v) {
        for (const auto& c : t.Snapshot()) if (c.name == n) { v = c.value; return true; }
        return false;
    };
    macky::devconsole::detail::CounterTable table;
    macky::devconsole::detail::g_counters.store(&table, std::memory_order_release);
    double ms = -1, count = -1;
    {   // No drops: the first mix publishes both at 0.
        SawtoothRig rig = StartSawtooth(tmp / "drop0.wav");
        CHECK(rig.ds->AdvanceClockNoWait(441, 2205) == 441);
        CHECK(find(table, "audio.dropped.ms", ms) && find(table, "audio.dropped.count", count));
        CHECK(ms == 0.0 && count == 0.0);
        StopSawtooth(rig);
    }
    {   // A 1 s jump over a full FIFO drops everything beyond max_pending.
        SawtoothRig rig = StartSawtooth(tmp / "drop1.wav");
        constexpr uint32_t kMaxPending = 2205;
        uint32_t filled = 0;
        for (uint32_t d = 0; (d = rig.ds->AdvanceClockNoWait(4410 - filled, kMaxPending)) > 0;) filled += d;
        const uint32_t offered = (4410 - filled) + 44100;
        const uint32_t done = rig.ds->AdvanceClockNoWait(offered, kMaxPending);
        // done includes the skipped frames; max_pending (50 ms) stays pending, the rest of the 1 s jump
        // is dropped except what still fits under the high-water mark (<= ~80 ms).
        CHECK(done == offered - kMaxPending);
        CHECK(find(table, "audio.dropped.ms", ms) && find(table, "audio.dropped.count", count));
        CHECK(ms > 850.0 && ms <= 1000.0 * (offered - kMaxPending) / 44100.0 && count >= 1.0);
        StopSawtooth(rig);
    }
    macky::devconsole::detail::g_counters.store(nullptr, std::memory_order_release);
}

// Fills every frame of a 16-bit `channels` buffer: `value` on channel `ch`, 0 on the others.
void FillOneChannel16(macky::IDirectSoundBuffer* buf, uint16_t channels, uint16_t ch, int16_t value) {
    void* p = nullptr;
    macky::DWORD n = 0;
    CHECK(buf->Lock(0, 0, &p, &n, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
    auto* s = static_cast<int16_t*>(p);
    for (macky::DWORD i = 0; i < n / 2; ++i) s[i] = (i % channels) == ch ? value : int16_t{0};
    CHECK(buf->Unlock(p, n, nullptr, 0) == macky::DS_OK);
}

macky::WAVEFORMATEXTENSIBLE Extensible(uint16_t channels, uint32_t mask) {
    macky::WAVEFORMATEXTENSIBLE x{};
    x.Format = Pcm(channels, 44100, 16);
    x.Format.wFormatTag = macky::WAVE_FORMAT_EXTENSIBLE;
    x.Format.cbSize = 22;
    x.wValidBitsPerSample = 16;
    x.dwChannelMask = mask;
    return x;
}

// Sims 2 with "SoundOutputMode 5.1" in userProps.xml (Options > Sound, button 0xa04 at 0x525986):
// EA's SND mixer probes 1/2/4/6-channel streams (0x10a821f -> 0x10a7eef), the shim accepts all, so
// it streams a 6-channel WAVEFORMATEXTENSIBLE (mask 0x3F, 12-byte frames) and pans every
// non-positional sound to its 0-degree speaker (0x10a7da2, pan tables at 0x10a79e2): the front
// centre. The mixer decoded only the first two samples of each frame, so UI clicks (centred) were
// silent while the stereo music (front left/right) played. Every channel must reach the device:
// on a stereo device the centre goes to both sides at -3 dB, the backs to their side, the LFE is
// dropped (ITU downmix).
void TestMultichannelBufferKeepsEveryChannel() {
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    ds->UseExternalClock();
    constexpr float kHalf = 0.5f;
    constexpr float kMinus3dB = 0.707f;
    float l = 0.0f, r = 0.0f;

    // 5.1 extensible, as SND creates it: FL FR FC LFE BL BR.
    macky::WAVEFORMATEXTENSIBLE x51 = Extensible(6, 0x3F);
    macky::IDirectSoundBuffer* s51 = MakeBuffer(ds, x51.Format, 4096 * 12);
    CHECK(s51->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    FillOneChannel16(s51, 6, 2, 16384); // a centred UI click
    RenderLast(ds, 441, l, r);
    CHECK(Near(l, kHalf * kMinus3dB) && Near(r, kHalf * kMinus3dB));
    FillOneChannel16(s51, 6, 0, 16384); // front left (the music)
    RenderLast(ds, 441, l, r);
    CHECK(Near(l, kHalf) && r == 0.0f);
    FillOneChannel16(s51, 6, 1, 16384); // front right
    RenderLast(ds, 441, l, r);
    CHECK(l == 0.0f && Near(r, kHalf));
    FillOneChannel16(s51, 6, 5, 16384); // back right
    RenderLast(ds, 441, l, r);
    CHECK(l == 0.0f && Near(r, kHalf * kMinus3dB));
    FillOneChannel16(s51, 6, 3, 16384); // LFE: not in a stereo downmix
    RenderLast(ds, 441, l, r);
    CHECK(l == 0.0f && r == 0.0f);
    // Buffer volume applies to every channel; the cursor counts 12-byte frames.
    FillOneChannel16(s51, 6, 2, 16384);
    CHECK(s51->SetVolume(-600) == macky::DS_OK);
    RenderLast(ds, 441, l, r);
    CHECK(Near(l, kHalf * kMinus3dB * std::pow(10.0f, -0.3f)) && Near(r, l));
    CHECK(s51->SetCurrentPosition(0) == macky::DS_OK);
    ds->AdvanceClock(441);
    std::vector<float> drain(441 * 2);
    CHECK(ds->ReadMixedOutput(drain.data(), 441) == 441);
    macky::DWORD play = 0;
    CHECK(s51->GetCurrentPosition(&play, nullptr) == macky::DS_OK && play == 441u * 12u);
    s51->Release();

    // The mask decides, not the channel count: 4 channels FL FR FC LFE (the default for 4 would
    // put channel 2 at the back left).
    macky::WAVEFORMATEXTENSIBLE x4 = Extensible(4, 0x0F);
    macky::IDirectSoundBuffer* s4 = MakeBuffer(ds, x4.Format, 4096 * 8);
    FillOneChannel16(s4, 4, 2, 16384);
    CHECK(s4->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    RenderLast(ds, 441, l, r);
    CHECK(Near(l, kHalf * kMinus3dB) && Near(r, kHalf * kMinus3dB));
    s4->Release();

    // Plain PCM with 6 channels takes the Windows default (5.1: FL FR FC LFE BL BR).
    macky::WAVEFORMATEX pcm6 = Pcm(6, 44100, 16);
    macky::IDirectSoundBuffer* p6 = MakeBuffer(ds, pcm6, 4096 * 12);
    FillOneChannel16(p6, 6, 2, 16384);
    CHECK(p6->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    RenderLast(ds, 441, l, r);
    CHECK(Near(l, kHalf * kMinus3dB) && Near(r, kHalf * kMinus3dB));
    p6->Release();

    ds->Release();
}

// ---- Spatial output (AUSpatialMixer) ----

// Fills every frame of a 16-bit `channels` buffer with a 441 Hz sine (a whole number of cycles in
// 4400 frames, so the loop is seamless) on channel `ch`, 0 on the others.
void FillSineOneChannel16(macky::IDirectSoundBuffer* buf, uint16_t channels, uint16_t ch) {
    void* p = nullptr;
    macky::DWORD n = 0;
    CHECK(buf->Lock(0, 0, &p, &n, nullptr, nullptr, macky::DSBLOCK_ENTIREBUFFER) == macky::DS_OK);
    auto* s = static_cast<int16_t*>(p);
    for (macky::DWORD i = 0; i < n / 2; ++i) {
        const macky::DWORD frame = i / channels;
        s[i] = (i % channels) == ch
                   ? static_cast<int16_t>(std::lrint(16384.0 * std::sin(2.0 * M_PI * 441.0 * frame / 44100.0)))
                   : int16_t{0};
    }
    CHECK(buf->Unlock(p, n, nullptr, 0) == macky::DS_OK);
}

struct DeviceRun {
    std::vector<float> out;     // stereo, what the device plays
    uint64_t spatial_frames = 0; // frames that went through AUSpatialMixer
};

// One DirectSound with MACKY_AUDIO_ESPACIAL=`mode` (nullptr = unset, auto) and the output type
// forced to `output`, one looping buffer of `channels` 16-bit channels (`mask`, 0 = plain PCM)
// with a sine on `lit`, then `callbacks` device buffers of 512 frames at a 1.0x guest clock.
DeviceRun RunDevice(const char* mode, const char* output, uint16_t channels, uint32_t mask, uint16_t lit, int callbacks) {
    if (mode) setenv("MACKY_AUDIO_ESPACIAL", mode, 1);
    else unsetenv("MACKY_AUDIO_ESPACIAL");
    setenv("MACKY_AUDIO_ESPACIAL_SALIDA", output, 1);
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    unsetenv("MACKY_AUDIO_ESPACIAL");
    unsetenv("MACKY_AUDIO_ESPACIAL_SALIDA");
    ds->UseExternalClock();
    CHECK(ds->OutputChannels() == 2);
    macky::WAVEFORMATEXTENSIBLE x = Extensible(channels, mask);
    if (mask == 0) x.Format = Pcm(channels, 44100, 16);
    macky::IDirectSoundBuffer* buf = MakeBuffer(ds, x.Format, 4400u * x.Format.nBlockAlign);
    FillSineOneChannel16(buf, channels, lit);
    CHECK(buf->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    constexpr uint32_t kDev = 512;
    DeviceRun run;
    run.out.assign(static_cast<size_t>(callbacks) * kDev * 2u, 0.0f);
    const uint64_t before = macky::DirectSoundSpatialFrames();
    for (int cb = 0; cb < callbacks; ++cb) {
        ds->AdvanceClock(kDev);
        ds->RenderDeviceOutput(&run.out[static_cast<size_t>(cb) * kDev * 2u], kDev);
    }
    run.spatial_frames = macky::DirectSoundSpatialFrames() - before;
    buf->Release();
    ds->Release();
    return run;
}

double Energy(const std::vector<float>& stereo, int side) {
    double e = 0.0;
    for (size_t i = side; i < stereo.size(); i += 2) e += static_cast<double>(stereo[i]) * stereo[i];
    return e;
}

bool SameBits(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

// A 5.1 buffer on a stereo device goes through AUSpatialMixer: a back-left sound reaches both
// ears (the flat fold puts it only on the left), and the flat path is untouched with =0.
void TestSurroundGoesThroughSpatialMixer() {
    constexpr int kCallbacks = 60; // ~0.7 s
    const DeviceRun flat = RunDevice("0", "headphones", 6, 0x3F, 4, kCallbacks);
    CHECK(flat.spatial_frames == 0);
    CHECK(Energy(flat.out, 0) > 1.0 && Energy(flat.out, 1) == 0.0);

    const DeviceRun spatial = RunDevice(nullptr, "headphones", 6, 0x3F, 4, kCallbacks); // auto
    CHECK(spatial.spatial_frames > 0);
    CHECK(!SameBits(spatial.out, flat.out));
    CHECK(Energy(spatial.out, 1) > 0.01 * Energy(spatial.out, 0)); // the far ear hears it too
    CHECK(Energy(spatial.out, 0) > Energy(spatial.out, 1));       // ... less than the near one
    std::cout << "[test_audio_winmm] espacial (audífonos, trasero izquierdo): energía L/R "
              << Energy(spatial.out, 0) << " / " << Energy(spatial.out, 1) << ", plana L " << Energy(flat.out, 0) << "\n";

    // On the Mac's own speakers the LFE goes to the fronts (the flat fold drops it).
    const DeviceRun lfe_flat = RunDevice("0", "speakers", 6, 0x3F, 3, kCallbacks);
    CHECK(Energy(lfe_flat.out, 0) == 0.0 && Energy(lfe_flat.out, 1) == 0.0);
    const DeviceRun lfe = RunDevice(nullptr, "speakers", 6, 0x3F, 3, kCallbacks);
    CHECK(lfe.spatial_frames > 0);
    CHECK(Energy(lfe.out, 0) > 1.0 && Energy(lfe.out, 1) > 1.0);

    // External speakers and a 7.1 buffer take the same path.
    const DeviceRun ext = RunDevice(nullptr, "external", 8, 0x63F, 7, kCallbacks);
    CHECK(ext.spatial_frames > 0 && Energy(ext.out, 1) > 1.0);
}

// A stereo game never turns the spatial mixer on in auto: the device gets exactly the flat fold.
// MACKY_AUDIO_ESPACIAL=1 sends stereo through the mixer too.
void TestStereoStaysFlat() {
    constexpr int kCallbacks = 60;
    const DeviceRun flat = RunDevice("0", "headphones", 2, 0, 0, kCallbacks);
    const DeviceRun autom = RunDevice("auto", "headphones", 2, 0, 0, kCallbacks);
    CHECK(autom.spatial_frames == 0);
    CHECK(SameBits(autom.out, flat.out));
    CHECK(Energy(flat.out, 0) > 1.0 && Energy(flat.out, 1) == 0.0);
    const DeviceRun always = RunDevice("1", "headphones", 2, 0, 0, kCallbacks);
    CHECK(always.spatial_frames > 0 && !SameBits(always.out, flat.out));
}

// If AUSpatialMixer cannot be made, or stops rendering, the device gets the flat fold, without
// a gap: same samples as with MACKY_AUDIO_ESPACIAL=0.
void TestSpatialFailureFallsBackToFlat() {
    constexpr int kCallbacks = 60;
    const DeviceRun flat = RunDevice("0", "headphones", 6, 0x3F, 2, kCallbacks);
    CHECK(Energy(flat.out, 0) > 1.0);
    macky::DirectSoundFailSpatialForTests(1); // creation fails
    const DeviceRun no_unit = RunDevice(nullptr, "headphones", 6, 0x3F, 2, kCallbacks);
    macky::DirectSoundFailSpatialForTests(2); // render fails
    const DeviceRun bad_render = RunDevice(nullptr, "headphones", 6, 0x3F, 2, kCallbacks);
    macky::DirectSoundFailSpatialForTests(0);
    CHECK(no_unit.spatial_frames == 0 && SameBits(no_unit.out, flat.out));
    CHECK(bad_render.spatial_frames == 0 && SameBits(bad_render.out, flat.out));
}

// After the last surround frame the mixer stays on 10 s, then crossfades back to the flat fold:
// a centred click then FL-only music ends up bit for bit on the flat path again.
void TestSpatialTurnsOffAfterHold() {
    setenv("MACKY_AUDIO_ESPACIAL_SALIDA", "headphones", 1);
    macky::IDirectSound* ds = nullptr;
    CHECK(macky::DirectSoundCreate(nullptr, &ds, nullptr) == macky::DS_OK);
    unsetenv("MACKY_AUDIO_ESPACIAL_SALIDA");
    ds->UseExternalClock();
    macky::WAVEFORMATEXTENSIBLE x51 = Extensible(6, 0x3F);
    macky::IDirectSoundBuffer* s51 = MakeBuffer(ds, x51.Format, 4096 * 12);
    FillOneChannel16(s51, 6, 2, 16384); // centre
    CHECK(s51->Play(0, 0, macky::DSBPLAY_LOOPING) == macky::DS_OK);
    constexpr uint32_t kDev = 512;
    std::vector<float> out(kDev * 2);
    auto run = [&](int callbacks) {
        const uint64_t before = macky::DirectSoundSpatialFrames();
        for (int cb = 0; cb < callbacks; ++cb) {
            ds->AdvanceClock(kDev);
            ds->RenderDeviceOutput(out.data(), kDev);
        }
        return macky::DirectSoundSpatialFrames() - before;
    };
    CHECK(run(20) > 0);
    FillOneChannel16(s51, 6, 0, 16384); // front left only from now on
    CHECK(run(20) > 0);                 // still within the hold
    run(900);                           // > 10 s of device time
    CHECK(run(20) == 0);
    for (uint32_t i = 0; i < kDev; ++i) CHECK(out[i * 2] == 0.5f && out[i * 2 + 1] == 0.0f);
    s51->Release();
    ds->Release();
}

} // namespace

int main() {
    // Never play through the speakers from a test, and keep the FIFO readable headless.
    setenv("MACKY_NO_AUDIO", "1", 1);

    const fs::path tmp = fs::temp_directory_path() / ("macky_audio_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    macky::Win32Vfs::Instance().SetGameRoot(tmp.string());

    TestWinmmTimeAndWavMmio(tmp);
    TestDirectSoundCoreAudio();
    TestDirectSoundStreamingRing();
    TestDeviceUnderrunFades();
    TestLargeClockJump();
    TestTwoDirectSoundInstances();
    TestFastGuestClockBackpressure(tmp);
    TestWallClockNoWaitKeepsCadence(tmp);
    TestNoWaitSkipsOnlyBeyondPending(tmp);
    TestDroppedCounters(tmp);
    TestMultichannelBufferKeepsEveryChannel();
    TestSurroundGoesThroughSpatialMixer();
    TestStereoStaysFlat();
    TestSpatialFailureFallsBackToFlat();
    TestSpatialTurnsOffAfterHold();

    fs::remove_all(tmp);
    std::cout << "[test_audio_winmm] DirectSound (CoreAudio, ring streaming) + WinMM mmio/time passed.\n";
    return 0;
}
