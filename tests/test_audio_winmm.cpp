#include "macky/dsound.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/winmm.hpp"

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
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

} // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "macky_audio_test";
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    macky::Win32Vfs::Instance().SetGameRoot(tmp.string());

    TestWinmmTimeAndWavMmio(tmp);
    TestDirectSoundCoreAudio();

    fs::remove_all(tmp);
    std::cout << "[test_audio_winmm] DirectSound (CoreAudio) + WinMM mmio/time passed.\n";
    return 0;
}
