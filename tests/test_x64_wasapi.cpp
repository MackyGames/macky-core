// x64 shims: MMDevice API and WASAPI shared-mode rendering over an injected output (no sound is played).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_wasapi.hpp"

#include <unistd.h>

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace ws = macky::wasapi;
namespace ha = macky::host_audio;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kOut = kData + 0x100, kIid = kData + 0x200, kFmt = kData + 0x300, kSink = kData + 0x400,
                   kVt = kData + 0x500;

struct FakeOutput final : ha::Output {
    struct S final : ha::Stream {
        FakeOutput* o;
        ha::RenderFn fn;
        bool running = false;
        ~S() override { if (o->live == this) o->live = nullptr; }
        bool Start() override { running = true; return true; }
        void Stop() override { running = false; }
    };
    std::vector<ha::Device> devs;
    uint32_t def = 0;
    std::function<void()> changed;
    S* live = nullptr;
    uint32_t rate = 0, channels = 0;
    std::vector<ha::Device> Devices() override { return devs; }
    uint32_t DefaultDevice() override { return def; }
    std::unique_ptr<ha::Stream> Open(const ha::Device&, uint32_t r, uint32_t c, ha::RenderFn fn, std::string*) override {
        auto s = std::make_unique<S>();
        s->o = this;
        s->fn = std::move(fn);
        live = s.get();
        rate = r;
        channels = c;
        return s;
    }
    void SetListener(std::function<void()> c) override { changed = std::move(c); }
    std::vector<float> Pump(uint32_t frames) { // one device callback
        assert(live && live->running);
        std::vector<float> v(size_t{frames} * channels, 99.0f);
        live->fn(v.data(), frames);
        return v;
    }
};

ha::Device Dev(uint32_t id, const char* uid, const char* name, uint32_t rate, uint32_t ch) {
    ha::Device d;
    d.id = id; d.uid = uid; d.name = name; d.rate = rate; d.channels = ch; d.io_frames = 512;
    return d;
}

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<FakeOutput> out = std::make_shared<FakeOutput>();
    std::shared_ptr<ws::Module> mod;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        out->devs = {Dev(7, "uid-speakers", "Altavoces \xC3\xB1", 48000, 2), Dev(9, "uid-hdmi", "TV", 44100, 6)};
        out->def = 7;
        auto reg = macky::RegisterX64ComShims(ex);
        macky::X64WasapiOptions o;
        o.output = out;
        o.salt = std::array<uint8_t, 16>{1, 2, 3};
        mod = macky::RegisterX64WasapiShims(ex, *reg, o);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        assert(Call("ole32.dll", "CoInitializeEx", {0, 0}) == 0);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t M(uint64_t obj, uint32_t slot, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t f = 0, uint64_t h = 0) {
        uint64_t vt = 0, fn = 0;
        assert(ex.ReadU64(obj, vt) && ex.ReadU64(vt + 8 * slot, fn));
        const uint32_t r = static_cast<uint32_t>(ex.CallGuest(fn, {obj, a, b, c, d, f, h}));
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; }
    uint64_t Guid(const char16_t* s) {
        macky::com::Guid g;
        assert(macky::com::ParseGuid(s, g));
        ex.WriteMem(kIid, g.data(), 16);
        return kIid;
    }
    std::u16string W(uint64_t p) { std::u16string s; for (uint16_t c = 1; p && ex.ReadMem(p, &c, 2) && c; p += 2) s.push_back(c); return s; }
    uint64_t Enumerator() {
        macky::com::Guid c, i;
        macky::com::ParseGuid(u"{BCDE0395-E52F-467C-8E3D-C4579291692E}", c);
        macky::com::ParseGuid(u"{A95664D2-9614-4F35-A746-DE8DB63617E6}", i);
        ex.WriteMem(kIid, c.data(), 16);
        ex.WriteMem(kIid + 16, i.data(), 16);
        assert(static_cast<uint32_t>(Call("ole32.dll", "CoCreateInstance", {kIid, 0, 0x17, kIid + 16, kOut})) == 0);
        return R64(kOut);
    }
    uint64_t DefaultClient(uint64_t en) {
        assert(M(en, 4, 0, 0, kOut) == 0);
        const uint64_t dev = R64(kOut);
        assert(M(dev, 3, Guid(u"{1CB9AD4C-DBFA-4C32-B178-C2F568A703B2}"), 0x17, 0, kOut) == 0);
        const uint64_t cl = R64(kOut);
        assert(M(dev, 2) == 0);
        return cl;
    }
    uint64_t Format(uint16_t tag, uint16_t ch, uint32_t rate, uint16_t bits) { // WAVEFORMATEX
        uint8_t b[18] = {};
        const uint16_t align = static_cast<uint16_t>(ch * bits / 8);
        const uint32_t bps = rate * align;
        std::memcpy(b, &tag, 2); std::memcpy(b + 2, &ch, 2); std::memcpy(b + 4, &rate, 4); std::memcpy(b + 8, &bps, 4);
        std::memcpy(b + 12, &align, 2); std::memcpy(b + 14, &bits, 2);
        ex.WriteMem(kFmt, b, 18);
        return kFmt;
    }
    // Runs import `fn`(a, b) as the guest program (guest threads are scheduled only inside Run).
    macky::X64RunResult RunImport(const char* fn, uint64_t a, uint64_t b) {
        const uint64_t t = ex.AddImportTrampoline("kernel32.dll", fn);
        std::vector<uint8_t> c = {0x48, 0x83, 0xEC, 0x28, 0x48, 0xB9};
        auto imm = [&](uint64_t v) { for (int i = 0; i < 8; ++i) c.push_back(static_cast<uint8_t>(v >> (8 * i))); };
        imm(a); c.insert(c.end(), {0x48, 0xBA}); imm(b); c.insert(c.end(), {0x48, 0xB8}); imm(t);
        c.insert(c.end(), {0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3});
        ex.WriteMem(kCode, c.data(), c.size());
        return ex.Run(kCode, 0);
    }
};

void TestDevices() {
    Guest g;
    const uint64_t en = g.Enumerator();
    // Render endpoints: both devices; a bad flow or state mask is refused; no capture endpoint, ever.
    assert(g.M(en, 3, 3, 1, kOut) == macky::com::kEInvalidArg && g.M(en, 3, 0, 0, kOut) == macky::com::kEInvalidArg);
    assert(g.M(en, 3, 0, 1, 0) == macky::com::kEPointer);
    assert(g.M(en, 3, 1, 0xF, kOut) == 0);
    const uint64_t cap = g.R64(kOut);
    assert(g.M(cap, 3, kOut) == 0 && g.R32(kOut) == 0 && g.M(cap, 2) == 0);
    assert(g.M(en, 4, 1, 0, kOut) == ws::kENotFound && g.R64(kOut) == 0);
    assert(g.M(en, 3, 0, 1, kOut) == 0);
    const uint64_t col = g.R64(kOut);
    assert(g.M(col, 3, kOut) == 0 && g.R32(kOut) == 2);
    assert(g.M(col, 4, 2, kOut) == macky::com::kEInvalidArg);
    assert(g.M(col, 4, 1, kOut) == 0);
    const uint64_t tv = g.R64(kOut);
    assert(g.M(tv, 5, kOut) == 0);
    const uint64_t id = g.R64(kOut);
    const auto ids = g.W(id);
    assert(ids.size() == 55 && ids.substr(0, 17) == u"{0.0.0.00000000}." && ids.find(u"uid") == std::u16string::npos);
    // The id finds the same device again; an unknown one does not exist.
    assert(g.M(en, 5, id, kOut) == 0);
    const uint64_t again = g.R64(kOut);
    assert(g.M(again, 6, kOut) == 0 && g.R32(kOut) == 1);
    assert(g.M(en, 5, kData + 0x900, kOut) == ws::kENotFound);
    // IMMEndpoint is the same object: render.
    assert(g.M(tv, 0, g.Guid(u"{1BE09788-6894-4089-8586-9A2A6C265AC5}"), kOut) == 0);
    const uint64_t ep = g.R64(kOut);
    assert(g.M(ep, 3, kOut) == 0 && g.R32(kOut) == 0 && g.M(ep, 2) == 1);
    // Properties: name, GUID (the tail of the id), form factor, and VT_EMPTY for an unknown key.
    assert(g.M(en, 4, 0, 0, kOut) == 0);
    const uint64_t dev = g.R64(kOut);
    assert(g.M(dev, 4, 1, kOut) == 0x80070005);
    assert(g.M(dev, 4, 0, kOut) == 0);
    const uint64_t st = g.R64(kOut);
    g.Guid(u"{A45C254E-DF1C-4EFD-8020-67D146A850E0}");
    g.ex.WriteU32(kIid + 16, 14);
    assert(g.M(st, 5, kIid, kOut) == 0 && (g.R32(kOut) & 0xFFFF) == 31 && g.W(g.R64(kOut + 8)) == u"Altavoces \u00F1");
    g.ex.WriteU32(kIid + 16, 99);
    assert(g.M(st, 5, kIid, kOut) == 0 && g.R32(kOut) == 0);
    // Interfaces that are not modelled say so.
    assert(g.M(dev, 3, g.Guid(u"{5CDF2C82-841E-4546-9722-0CF74078229A}"), 0x17, 0, kOut) == ws::kENoInterface && g.R64(kOut) == 0);
    // A PC with no output: E_NOTFOUND.
    g.out->devs.clear();
    g.out->def = 0;
    assert(g.M(en, 4, 0, 0, kOut) == ws::kENotFound);
    assert(g.M(en, 2) == 0);
}

// A stereo device offered as it is (MACKY_AUDIO_ESPACIAL=0).
void TestStream() {
    setenv("MACKY_AUDIO_ESPACIAL", "0", 1);
    Guest g;
    const uint64_t en = g.Enumerator(), cl = g.DefaultClient(en);
    // Mix format: the device's rate and channels, float32 extensible.
    assert(g.M(cl, 8, kOut) == 0);
    const uint64_t mix = g.R64(kOut);
    assert((g.R32(mix) & 0xFFFF) == 0xFFFE && g.R32(mix) >> 16 == 2 && g.R32(mix + 4) == 48000 && g.R32(mix + 20) == 3);
    assert(g.M(cl, 9, kOut, kOut + 8) == 0 && g.R64(kOut) == 100000);
    // Before Initialize; formats; flags.
    assert(g.M(cl, 4, kOut) == ws::kNotInitialized && g.M(cl, 10) == ws::kNotInitialized);
    assert(g.M(cl, 7, 0, g.Format(3, 2, 44100, 32), kOut) == macky::com::kSFalse && g.R32(g.R64(kOut) + 4) == 48000);
    assert(g.M(cl, 7, 0, g.Format(1, 2, 48000, 16), kOut) == 0 && g.R64(kOut) == 0);
    assert(g.M(cl, 3, 0, ws::kFlagEventCallback, 200000, 0, g.Format(3, 2, 44100, 32)) == ws::kUnsupportedFormat);
    assert(g.M(cl, 3, 0, ws::kFlagEventCallback, 200000, 0, g.Format(3, 6, 48000, 32)) == ws::kUnsupportedFormat);
    assert(g.M(cl, 3, 1, 0, 200000, 200000, mix) == ws::kExclusiveNotAllowed);
    assert(g.M(cl, 3, 0, ws::kFlagEventCallback, 853333, 0, mix) == 0); // 4 blocks of 1024
    assert(g.M(cl, 3, 0, ws::kFlagEventCallback, 853333, 0, mix) == ws::kAlreadyInitialized);
    assert(g.M(cl, 4, kOut) == 0 && g.R32(kOut) == 4096 && g.out->rate == 48000 && g.out->channels == 2);
    // The event.
    const uint64_t ev = g.Call("kernel32.dll", "CreateEventA", {0, 0, 0, 0});
    assert(g.M(cl, 10) == ws::kEventHandleNotSet && g.M(cl, 13, 0) == macky::com::kEInvalidArg && g.M(cl, 13, ev) == 0);
    // Render service and the GetBuffer / ReleaseBuffer contract.
    assert(g.M(cl, 14, g.Guid(u"{C8ADBD64-E71E-48A0-A4DE-185C395CD317}"), kOut) == ws::kENoInterface); // capture
    assert(g.M(cl, 14, g.Guid(u"{F294ACFC-3146-4483-A7BF-ADDCA7C260E2}"), kOut) == 0);
    const uint64_t rc = g.R64(kOut);
    assert(g.M(rc, 4, 16, 0) == ws::kOutOfOrder);
    assert(g.M(rc, 3, 4097, kOut) == ws::kBufferTooLarge);
    assert(g.M(rc, 3, 1024, kOut) == 0);
    const uint64_t buf = g.R64(kOut);
    assert(g.M(rc, 3, 16, kOut) == ws::kOutOfOrder && g.M(cl, 12) == ws::kBufferOperationPending);
    assert(g.M(rc, 4, 1025, 0) == ws::kInvalidSize);
    std::vector<float> pcm(2048);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = std::sin(static_cast<float>(i) * 0.05f) * 0.5f;
    g.ex.WriteMem(buf, pcm.data(), pcm.size() * 4);
    assert(g.M(rc, 4, 1024, 0) == 0);
    assert(g.M(cl, 6, kOut) == 0 && g.R32(kOut) == 1024);
    // Playing: the device consumes, the padding goes down, the event is raised, silence follows the data.
    assert(g.M(cl, 10) == 0 && g.M(cl, 10) == ws::kNotStopped && g.M(cl, 12) == ws::kNotStopped);
    auto got = g.out->Pump(512);
    assert(std::memcmp(got.data(), pcm.data(), got.size() * 4) == 0);
    assert(g.M(cl, 6, kOut) == 0 && g.R32(kOut) == 512);
    assert(g.Call("kernel32.dll", "WaitForSingleObject", {ev, 200}) == 0);
    got = g.out->Pump(768);
    assert(std::memcmp(got.data(), pcm.data() + 1024, 1024 * 4) == 0 && got[1024] == 0.0f && got.back() == 0.0f);
    auto s = g.mod->GetStats();
    assert(s.callbacks == 2 && s.underruns == 1 && s.missing_frames == 256 && s.frames_in == 1024 && s.peak > 0.49 && s.rms > 0.1);
    // SILENT ignores what the buffer holds; the stream volume scales; the clock counts what was played.
    assert(g.M(rc, 3, 256, kOut) == 0 && g.M(rc, 4, 256, ws::kBufferFlagSilent) == 0);
    for (float v : g.out->Pump(256)) assert(v == 0.0f);
    assert(g.M(cl, 14, g.Guid(u"{CD63314F-3FBA-4A1B-812C-EF96358728E7}"), kOut) == 0);
    const uint64_t clock = g.R64(kOut);
    assert(g.M(clock, 3, kOut) == 0 && g.R64(kOut) == 48000 && g.M(clock, 4, kOut, 0) == 0 && g.R64(kOut) == 1280);
    assert(g.M(cl, 14, g.Guid(u"{87CE5498-68D6-44E5-9215-6DA47EF883D8}"), kOut) == 0);
    const uint64_t vol = g.R64(kOut);
    assert(g.M(vol, 5, 1, 0) == 0 && g.M(vol, 5, 1, 0) == macky::com::kSFalse);
    assert(g.M(rc, 3, 64, kOut) == 0);
    g.ex.WriteMem(g.R64(kOut), pcm.data(), 64 * 8);
    assert(g.M(rc, 4, 64, 0) == 0);
    for (float v : g.out->Pump(64)) assert(v == 0.0f);
    assert(g.M(cl, 11) == 0 && g.M(cl, 11) == macky::com::kSFalse && g.M(cl, 12) == 0 && g.M(cl, 6, kOut) == 0 && g.R32(kOut) == 0);
    // Four references: the client and its three services; the stream closes with the last.
    assert(g.M(vol, 2) == 3 && g.M(clock, 2) == 2 && g.M(cl, 2) == 1 && g.out->live && g.M(rc, 2) == 0 && !g.out->live);
    unsetenv("MACKY_AUDIO_ESPACIAL");
}

// ---- Spatial audio

// A client of `ch` float channels on device `dev`, with a tone in `lit` only; returns 40 device callbacks of 512 frames.
std::vector<float> PlayTone(Guest& g, uint32_t dev, uint16_t ch, uint16_t lit, bool mix_format, std::vector<float>* sent = nullptr) {
    g.out->def = dev;
    const uint64_t cl = g.DefaultClient(g.Enumerator());
    const uint32_t rate = dev == 7 ? 48000 : 44100;
    uint64_t f = g.Format(3, ch, rate, 32);
    if (mix_format) { assert(g.M(cl, 8, kOut) == 0); f = g.R64(kOut); assert(g.R32(f) >> 16 == ch); }
    assert(g.M(cl, 3, 0, 0, 853333, 0, f) == 0);
    assert(g.M(cl, 14, g.Guid(u"{F294ACFC-3146-4483-A7BF-ADDCA7C260E2}"), kOut) == 0);
    const uint64_t rc = g.R64(kOut);
    assert(g.M(cl, 10) == 0);
    std::vector<float> got;
    for (uint32_t b = 0; b < 40; ++b) {
        std::vector<float> pcm(size_t{512} * ch, 0.0f);
        for (uint32_t i = 0; i < 512; ++i)
            pcm[i * ch + lit] = 0.4f * std::sin(static_cast<float>(b * 512 + i) * 2 * 3.14159265f * (lit == 3 && ch > 4 ? 60.0f : 1500.0f) / static_cast<float>(rate));
        assert(g.M(rc, 3, 512, kOut) == 0);
        g.ex.WriteMem(g.R64(kOut), pcm.data(), pcm.size() * 4);
        assert(g.M(rc, 4, 512, 0) == 0);
        const auto v = g.out->Pump(512);
        got.insert(got.end(), v.begin(), v.end());
        if (sent) sent->insert(sent->end(), pcm.begin(), pcm.end());
    }
    return got;
}
std::vector<double> Energy(const std::vector<float>& v, uint32_t ch) {
    std::vector<double> e(ch, 0.0);
    for (size_t i = 0; i < v.size(); ++i) e[i % ch] += double{v[i]} * v[i];
    return e;
}

void TestSpatial() {
    unsetenv("MACKY_AUDIO_ESPACIAL"); // the default
    setenv("MACKY_AUDIO_ESPACIAL_SALIDA", "headphones", 1);
    { // Every place a client reads the layout from says 7.1 on a stereo device.
        Guest g;
        const uint64_t en = g.Enumerator(), cl = g.DefaultClient(en);
        assert(g.M(cl, 8, kOut) == 0);
        const uint64_t mix = g.R64(kOut);
        assert(g.R32(mix) >> 16 == 8 && g.R32(mix + 8) == 48000 * 32 && (g.R32(mix + 12) & 0xFFFF) == 32 && g.R32(mix + 20) == 0x63F);
        assert(g.M(en, 4, 0, 0, kOut) == 0 && g.M(g.R64(kOut), 4, 0, kOut) == 0);
        const uint64_t store = g.R64(kOut), key = kData + 0x600, pv = kData + 0x640;
        auto value = [&](const char16_t* fmtid, uint32_t pid) {
            macky::com::Guid k;
            assert(macky::com::ParseGuid(fmtid, k));
            g.ex.WriteMem(key, k.data(), 16);
            g.ex.WriteMem(key + 16, &pid, 4);
            assert(g.M(store, 5, key, pv) == 0);
        };
        value(u"{1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}", 3);
        assert(g.R32(pv) == 19 && g.R32(pv + 8) == 0x63F);
        value(u"{F19F064D-082C-4E27-BC73-6882A1BB8E4C}", 0);
        assert(g.R32(pv) == 65 && g.R32(g.R64(pv + 16)) >> 16 == 8);
    }
    // One tone per channel, binaural: the ear of its side hears it louder; centre and LFE, both the same.
    const int side[8] = {-1, 1, 0, 0, -1, 1, -1, 1}; // FL FR FC LFE BL BR SL SR
    std::vector<double> back_side;
    for (uint16_t c = 0; c < 8; ++c) {
        Guest g;
        const auto e = Energy(PlayTone(g, 7, 8, c, true), 2);
        const auto s = g.mod->GetStats();
        std::printf("[test_x64_wasapi] 7.1 channel %u, headphones: energy L/R %.2f / %.2f, spatial frames %llu\n", c, e[0], e[1],
                    static_cast<unsigned long long>(s.spatial_frames));
        assert(g.out->channels == 2 && e[0] + e[1] > 1.0);
        if (side[c] < 0) assert(e[0] > 1.5 * e[1]);
        else if (side[c] > 0) assert(e[1] > 1.5 * e[0]);
        else assert(std::abs(e[0] - e[1]) < 0.1 * (e[0] + e[1]));
        assert((s.spatial_frames != 0) == (c >= 2)); // the fronts alone keep the flat stereo
        if (c == 4 || c == 6) back_side.push_back(e[0]);
    }
    assert(std::abs(back_side[0] - back_side[1]) > 0.01 * back_side[0]); // back and side are different places
    { // A stereo client is never upmixed: its samples, bit for bit.
        Guest g;
        std::vector<float> sent;
        const auto got = PlayTone(g, 7, 2, 0, false, &sent);
        assert(got == sent && g.mod->GetStats().spatial_frames == 0);
    }
    { // The mixer cannot be made: the flat fold, not silence.
        ha::FailSpatialForTests(1);
        Guest g;
        const auto e = Energy(PlayTone(g, 7, 8, 4, true), 2);
        assert(e[0] > 1.0 && e[1] == 0.0 && g.mod->GetStats().spatial_frames == 0);
        ha::FailSpatialForTests(0);
    }
    { // A 5.1 device: its own layout, each channel in its place, no spatial mixer.
        for (uint16_t c = 0; c < 6; ++c) {
            Guest g;
            const auto e = Energy(PlayTone(g, 9, 6, c, true), 6);
            assert(g.out->channels == 6 && g.mod->GetStats().spatial_frames == 0);
            for (uint16_t k = 0; k < 6; ++k) assert((e[k] > 1.0) == (k == c));
        }
    }
    { // A 7.1 device: Windows' backs are the bed's 6 and 7, its sides the 4 and 5.
        const uint16_t to[8] = {0, 1, 2, 3, 6, 7, 4, 5};
        for (uint16_t c = 0; c < 8; ++c) {
            Guest g;
            g.out->devs.push_back(Dev(11, "uid-71", "AVR", 44100, 8));
            const auto e = Energy(PlayTone(g, 11, 8, c, true), 8);
            for (uint16_t k = 0; k < 8; ++k) assert((e[k] > 1.0) == (k == to[c]));
        }
    }
    // Speaker labels (AudioChannelLabel): L R C LFE Ls Rs Rls Rrs; L C R Ls Rs LFE (film order); 5.1 labelled as rears; none.
    using V = std::vector<int32_t>;
    assert((ha::SpeakerMap({1, 2, 3, 4, 5, 6, 33, 34}, 8, 8) == V{0, 1, 2, 3, 4, 5, 6, 7}));
    assert((ha::SpeakerMap({1, 2, 3, 4, 33, 34, 5, 6}, 8, 8) == V{0, 1, 2, 3, 6, 7, 4, 5}));
    assert((ha::SpeakerMap({1, 3, 2, 5, 6, 4}, 6, 6) == V{0, 2, 1, 4, 5, 3}));
    assert((ha::SpeakerMap({1, 2, 3, 4, 33, 34}, 6, 6) == V{0, 1, 2, 3, 4, 5}));
    assert((ha::SpeakerMap({}, 10, 8) == V{0, 1, 2, 3, 4, 5, 6, 7, -1, -1}));
    unsetenv("MACKY_AUDIO_ESPACIAL_SALIDA");
}

// 16-bit stereo to a 5.1 endpoint, and a small request: never less than two device callbacks and a period.
void TestConversion() {
    Guest g;
    g.out->def = 9;
    const uint64_t cl = g.DefaultClient(g.Enumerator());
    assert(g.M(cl, 3, 0, 0, 0, 0, g.Format(1, 2, 44100, 16)) == 0);
    assert(g.M(cl, 4, kOut) == 0 && g.R32(kOut) == 2 * 512 + 441);
    assert(g.M(cl, 13, 4) == ws::kEventHandleNotExpected);
    assert(g.M(cl, 14, g.Guid(u"{F294ACFC-3146-4483-A7BF-ADDCA7C260E2}"), kOut) == 0);
    const uint64_t rc = g.R64(kOut);
    assert(g.M(rc, 3, 2, kOut) == 0);
    const int16_t pcm[4] = {16384, -16384, 32767, -32768};
    g.ex.WriteMem(g.R64(kOut), pcm, 8);
    assert(g.M(rc, 4, 2, 0) == 0 && g.M(cl, 10) == 0);
    const auto v = g.out->Pump(2);
    assert(g.out->channels == 6 && v[0] == 0.5f && v[1] == -0.5f && v[2] == 0 && v[5] == 0 && v[7] == -1.0f);
}

// A wait on the stream's event ends when the device's callback runs on its own host thread: no deadlock report, no clock jump.
void TestHostWake() {
    Guest g;
    const uint64_t en = g.Enumerator(), cl = g.DefaultClient(en);
    assert(g.M(cl, 3, 0, ws::kFlagEventCallback, 853333, 0, g.Format(3, 2, 48000, 32)) == 0);
    const uint64_t ev = g.Call("kernel32.dll", "CreateEventA", {0, 0, 0, 0});
    assert(g.M(cl, 13, ev) == 0 && g.M(cl, 10) == 0);
    auto wait = [&](uint32_t ms) {
        std::thread t([&] { usleep(20000); g.out->Pump(512); });
        const auto r = g.RunImport("WaitForSingleObject", ev, ms);
        t.join();
        assert(r.reason == X64StopReason::Returned);
        return static_cast<uint32_t>(r.final_cpu.gpr[macky::X64CpuState::RAX]);
    };
    assert(wait(0xFFFFFFFF) == 0); // the only thread
    const uint64_t t0 = g.ex.VirtualNow();
    assert(wait(2000) == 0);
    assert(g.ex.VirtualNow() - t0 < 1000000); // the 2 s did not pass
    // With the notification worker as a second guest thread, the scheduler decides.
    const uint8_t sink3[] = {0xFF, 0x41, 0x0C, 0x44, 0x89, 0x41, 0x20, 0x31, 0xC0, 0xC3}; // ++[+0Ch]; [+20h] = state; S_OK
    const uint8_t sink6[] = {0xFF, 0x41, 0x08, 0x4C, 0x89, 0x49, 0x10, 0x31, 0xC0, 0xC3}; // ++[+08h]; [+10h] = id; S_OK
    g.ex.WriteMem(kCode + 0x800, sink3, sizeof sink3);
    g.ex.WriteMem(kCode + 0x840, sink6, sizeof sink6);
    g.ex.WriteU64(kSink, kVt);
    g.ex.WriteU64(kVt + 8 * 3, kCode + 0x800);
    g.ex.WriteU64(kVt + 8 * 6, kCode + 0x840);
    assert(g.M(en, 6, 0) == macky::com::kEPointer && g.M(en, 6, kSink) == 0);
    assert(wait(0xFFFFFFFF) == 0);
    assert(wait(2000) == 0);
    // Another default output: told once per role, and the open stream goes on.
    g.out->def = 9;
    g.out->changed();
    assert(g.RunImport("Sleep", 5, 0).reason == X64StopReason::Returned);
    assert(g.R32(kSink + 8) == 3 && g.R64(kSink + 0x10) != 0 && g.R32(kSink + 12) == 0);
    assert(g.M(cl, 6, kOut) == 0);
    // The stream's device goes away: DEVICE_STATE_NOTPRESENT, the waiter wakes and every call says so.
    g.out->devs.erase(g.out->devs.begin());
    g.out->changed();
    assert(g.RunImport("WaitForSingleObject", ev, 0xFFFFFFFF).reason == X64StopReason::Returned);
    assert(g.RunImport("Sleep", 5, 0).reason == X64StopReason::Returned);
    assert(g.R32(kSink + 12) == 1 && g.R32(kSink + 0x20) == 4);
    assert(g.M(cl, 6, kOut) == ws::kDeviceInvalidated && g.M(cl, 10) == ws::kDeviceInvalidated);
    assert(g.M(en, 7, kSink) == 0 && g.M(en, 7, kSink) == ws::kENotFound);
}

} // namespace

int main() {
    TestDevices();
    TestStream();
    TestConversion();
    TestSpatial();
    TestHostWake();
    std::puts("test_x64_wasapi OK");
    return 0;
}
