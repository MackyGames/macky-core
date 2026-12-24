// x64_fmod_probe: drives a game's own FMOD Studio DLLs (the x64 fmodstudio.dll and the fmod.dll it imports) as guest DLLs,
// without the game: creates the Studio system on the default output (WASAPI over CoreAudio), loads banks, plays one event
// and reports the mixer's health. Development tool: nothing of the game is copied or written.
//
//   x64_fmod_probe <dir with fmodstudio.dll> <bank> [<bank>...] [--event <event:/path>] [--instances N] [--seconds N]
//                  [--busy N] [--spu N] [--at X,Y,Z] [--list] [--sound <audio table key>] [--stream] [--param NAME=VALUE]...
//                  [--wav <file>]
//   MACKY_AUDIO_STATS=2 MACKY_AUDIO_WAV=out.wav: see x64_shims_wasapi.hpp. Sound plays on the default output.
//   MACKY_X64_DLL_MODULES=<dir>: run the DLLs' native modules (macky_recomp <dll> --dll-cache <dir>).
//
// --at places the event around the listener, which looks at +Z with +X to its right (a 3D event pans to those speakers).
// --sound plays that audio table entry through the event's programmer instrument, as AoMRT does with every sound it has
// (event:/Categories/Music and the rest): getSoundInfo, a non-blocking createSound, start once it is ready.
// --wav mixes offline into a WAV file (FMOD's WAVWRITER_NRT: no device, no real time, the same bytes every run) and
// --seconds then counts mixed time; it ends when the event stops. A bank FMOD rejects is reported and skipped.
// --busy N adds N guest threads that never wait (what a loading game does to the mixer). --list prints the event paths.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using E = X64HybridExecutor;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;

struct Options {
    std::string dir, event, sound, wav;
    std::vector<std::pair<std::string, float>> params;
    bool stream = false;
    std::vector<std::string> banks;
    int seconds = 10, busy = 0, instances = 1;
    uint64_t spu = 3000; // the rate the AoM harness uses
    bool list = false, placed = false;
    float at[3] = {};
};

struct Probe {
    const Options& o;
    E ex;
    int failed = 0;

    uint64_t Fn(const char* dll, const char* name) {
        const uint64_t f = ex.FindGuestDllExport(dll, name);
        if (!f) std::fprintf(stderr, "no export %s!%s\n", dll, name);
        return f;
    }
    uint32_t Studio(const char* name, std::initializer_list<uint64_t> a) {
        const uint64_t f = Fn("fmodstudio.dll", name);
        if (!f) return ~0u;
        const uint32_t r = static_cast<uint32_t>(ex.CallGuest(f, a));
        if (r && !ex.GuestCallFailed()) std::fprintf(stderr, "%s: FMOD error %u\n", name, r);
        return ex.GuestCallFailed() ? ~0u : r;
    }
    bool Place(uint64_t inst) { // FMOD_3D_ATTRIBUTES: position, velocity, forward, up
        if (!o.placed) return true;
        const float a[12] = {o.at[0], o.at[1], o.at[2], 0, 0, 0, 0, 0, 1, 0, 1, 0};
        const uint64_t p = ex.HeapAlloc(sizeof a, true);
        return ex.WriteMem(p, a, sizeof a) && !Studio("FMOD_Studio_EventInstance_Set3DAttributes", {inst, p});
    }
    void Sleep(uint32_t ms) { ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "Sleep"), {ms}); }
    uint64_t Ptr(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t U32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t Str(const std::string& s) {
        const uint64_t p = ex.HeapAlloc(s.size() + 1, true);
        ex.WriteMem(p, s.data(), s.size());
        return p;
    }

    // The value goes in XMM2, which CallGuest does not set: a few bytes of guest code load it.
    uint32_t SetParam(uint64_t inst, const std::string& name, float value) {
        const uint64_t f = Fn("fmodstudio.dll", "FMOD_Studio_EventInstance_SetParameterByName");
        if (!f) return ~0u;
        uint8_t code[] = {0x66, 0x41, 0x0F, 0x6E, 0xD0, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0}; // movd xmm2, r8d; jmp f
        std::memcpy(code + 7, &f, 8);
        ex.WriteMem(kCode + 0x200, code, sizeof code);
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t r = static_cast<uint32_t>(ex.CallGuest(kCode + 0x200, {inst, Str(name), bits, 0}));
        if (r) std::fprintf(stderr, "parameter %s: FMOD error %u\n", name.c_str(), r);
        return r;
    }

    // What AoMRT_s.exe does (0x1410aeaf0): the key's sound info, a non-blocking sound, and the event's callback hands it over.
    bool ProgrammerSound(uint64_t sys, uint64_t inst) {
        const uint64_t info = ex.HeapAlloc(0x200, true), out = kData + 0x180;
        if (Studio("FMOD_Studio_System_GetSoundInfo", {sys, Str(o.sound), info})) return false;
        if (Studio("FMOD_Studio_System_GetCoreSystem", {sys, out})) return false;
        const uint64_t create = Fn("fmod.dll", "FMOD_System_CreateSound"), state = Fn("fmod.dll", "FMOD_Sound_GetOpenState");
        const uint64_t length = Fn("fmod.dll", "FMOD_Sound_GetLength"), sub = Fn("fmod.dll", "FMOD_Sound_GetSubSound");
        if (!create || !state || !length || !sub) return false;
        const uint32_t mode = (U32(info + 8) & 0xfffffc7fu) | 0x10002u | (o.stream ? 0x80u : 0x200u);
        const uint32_t subsound = U32(info + 0xF0);
        if (const uint64_t r = ex.CallGuest(create, {Ptr(out), Ptr(info), mode, info + 0x10, out + 8})) {
            std::fprintf(stderr, "createSound: FMOD error %llu\n", static_cast<unsigned long long>(r));
            return false;
        }
        const uint64_t sound = Ptr(out + 8);
        for (int i = 0; i < 2000; ++i) {
            const uint64_t r = ex.CallGuest(state, {sound, out + 16, 0, 0, 0});
            if (r || U32(out + 16) == 2 /* ERROR */) { std::fprintf(stderr, "sound failed to open: %llu\n", static_cast<unsigned long long>(r)); return false; }
            if (U32(out + 16) == 0 /* READY */) break;
            Sleep(5);
        }
        if (!ex.CallGuest(sub, {sound, subsound, out + 24}) && !ex.CallGuest(length, {Ptr(out + 24), out + 32, 1 /* ms */}))
            std::printf("sound %s: subsound %u, %u ms, mode 0x%x\n", o.sound.c_str(), subsound, U32(out + 32), mode);
        ex.RegisterImport("MackyProbeEventCallback", [sound, subsound](macky::X64CpuState& cpu, E& e) {
            const uint32_t type = static_cast<uint32_t>(e.Arg(0));
            if (type == 0x80) { // CREATE_PROGRAMMER_SOUND: {name, sound, subsoundIndex}
                e.WriteU64(e.Arg(2) + 8, sound);
                e.WriteU32(e.Arg(2) + 16, subsound);
            }
            cpu.gpr[macky::X64CpuState::RAX] = 0;
            return true;
        });
        return !Studio("FMOD_Studio_EventInstance_SetCallback", {inst, ex.AddImportTrampoline("probe", "MackyProbeEventCallback"), 0xFFFFFFFFu});
    }

    bool Main() { // on the guest's main thread
        const uint64_t out = kData + 0x100, sys_p = kData + 0x108;
        // The way AoMRT_s.exe does it (0x1410ad5ef): create, then initialize with 512 channels on the automatic output.
        if (Studio("FMOD_Studio_System_Create", {sys_p, 0x20307})) return false;
        const uint64_t sys = Ptr(sys_p);
        uint64_t driver_data = 0;
        if (!o.wav.empty()) {
            const uint64_t f = Fn("fmod.dll", "FMOD_System_SetOutput");
            if (Studio("FMOD_Studio_System_GetCoreSystem", {sys, out}) || !f || ex.CallGuest(f, {Ptr(out), 5 /* WAVWRITER_NRT */})) return false;
            driver_data = Str("C:\\Out\\" + std::filesystem::path(o.wav).filename().string());
        }
        if (Studio("FMOD_Studio_System_Initialize", {sys, 512, 0, o.wav.empty() ? 0ull : 1ull /* STREAM_FROM_UPDATE: offline mixing outruns the stream thread */, driver_data})) return false;
        if (!Studio("FMOD_Studio_System_GetCoreSystem", {sys, out})) {
            const uint64_t core = Ptr(out);
            if (const uint64_t f = Fn("fmod.dll", "FMOD_System_GetOutput")) {
                ex.CallGuest(f, {core, out});
                std::printf("output type %u (6 = WASAPI)\n", U32(out));
            }
            if (const uint64_t f = Fn("fmod.dll", "FMOD_System_GetDSPBufferSize")) {
                ex.CallGuest(f, {core, out, out + 4});
                std::printf("DSP buffer %u frames x %u\n", U32(out), U32(out + 4));
            }
            if (const uint64_t f = Fn("fmod.dll", "FMOD_System_GetSoftwareFormat")) {
                ex.CallGuest(f, {core, out, out + 4, out + 8});
                std::printf("software format %u Hz, speaker mode %u\n", U32(out), U32(out + 4));
            }
        }
        std::vector<uint64_t> banks;
        for (const auto& b : o.banks) {
            const std::string guest = "C:\\Banks\\" + std::filesystem::path(b).filename().string();
            if (Studio("FMOD_Studio_System_LoadBankFile", {sys, Str(guest), 0, out})) {
                std::fprintf(stderr, "  %s was not loaded\n", guest.c_str());
                continue;
            }
            banks.push_back(Ptr(out));
        }
        uint64_t desc = 0;
        for (uint64_t bank : banks) {
            Studio("FMOD_Studio_Bank_GetEventCount", {bank, out});
            const uint32_t n = std::min(U32(out), 4096u);
            if (!n) continue;
            const uint64_t list = ex.HeapAlloc(8ull * n, true), path = ex.HeapAlloc(512, true);
            Studio("FMOD_Studio_Bank_GetEventList", {bank, list, n, out});
            for (uint32_t i = 0; i < n; ++i) {
                const uint64_t d = Ptr(list + 8 * i);
                if (Studio("FMOD_Studio_EventDescription_GetPath", {d, path, 512, out})) continue;
                const std::string p = ex.ReadCString(path);
                if (o.list) std::printf("%s\n", p.c_str());
                if (!desc && (o.event.empty() || p == o.event)) { desc = d; std::printf("event %s\n", p.c_str()); }
            }
        }
        if (o.list) return true;
        if (!desc) { std::fprintf(stderr, "event not found\n"); return false; }
        if (Studio("FMOD_Studio_EventDescription_CreateInstance", {desc, out})) return false;
        uint64_t inst = Ptr(out);
        if (!o.sound.empty() && !ProgrammerSound(sys, inst)) return false;
        for (const auto& [name, value] : o.params)
            if (SetParam(inst, name, value)) return false;
        if (!Place(inst) || Studio("FMOD_Studio_EventInstance_Start", {inst})) return false;
        for (int i = 1; i < o.instances; ++i) {
            if (Studio("FMOD_Studio_EventDescription_CreateInstance", {desc, out})) return false;
            inst = Ptr(out);
            if (!Place(inst) || Studio("FMOD_Studio_EventInstance_Start", {inst})) return false;
        }
        for (int i = 0; i < o.busy; ++i) ex.CreateGuestThread(kCode + 0x100, 0, {});
        const auto t0 = std::chrono::steady_clock::now();
        if (!o.wav.empty()) {
            uint32_t state = 0;
            int blocks = 0;
            for (; blocks < o.seconds * 48000 / 512 && state != 2 /* STOPPED */; ++blocks) { // one 512-frame block per update
                if (Studio("FMOD_Studio_System_Update", {sys})) return false;
                Studio("FMOD_Studio_EventInstance_GetPlaybackState", {inst, out});
                state = U32(out);
            }
            std::printf("playback state %u (2 = stopped) after %.2f s mixed in %.2f s\n", state, blocks * 512 / 48000.0,
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            return !Studio("FMOD_Studio_System_Release", {sys}); // closes the file
        }
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(o.seconds)) {
            if (Studio("FMOD_Studio_System_Update", {sys})) return false;
            Sleep(16); // real time only with MACKY_CLOCK=wall; the default clock jumps, which keeps this thread busy
        }
        Studio("FMOD_Studio_EventInstance_GetPlaybackState", {inst, out});
        const auto ns = ex.GetNativeStats();
        std::printf("playback state %u (0 = playing); %llu steps, %.1f%% native\n", U32(out),
                    static_cast<unsigned long long>(ex.StepsExecuted()), 100.0 * static_cast<double>(ns.native_steps) / static_cast<double>(ex.StepsExecuted()));
        return true;
    }
};

} // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--event") o.event = next();
        else if (a == "--seconds") o.seconds = std::atoi(next().c_str());
        else if (a == "--busy") o.busy = std::atoi(next().c_str());
        else if (a == "--instances") o.instances = std::atoi(next().c_str());
        else if (a == "--at") o.placed = std::sscanf(next().c_str(), "%f,%f,%f", &o.at[0], &o.at[1], &o.at[2]) == 3;
        else if (a == "--spu") o.spu = std::strtoull(next().c_str(), nullptr, 10);
        else if (a == "--list") o.list = true;
        else if (a == "--sound") o.sound = next();
        else if (a == "--stream") o.stream = true;
        else if (a == "--wav") o.wav = next();
        else if (a == "--param") {
            const std::string v = next();
            const size_t eq = v.find('=');
            if (eq != std::string::npos) o.params.emplace_back(v.substr(0, eq), std::strtof(v.c_str() + eq + 1, nullptr));
        }
        else if (o.dir.empty()) o.dir = a;
        else o.banks.push_back(a);
    }
    if (o.dir.empty() || o.banks.empty()) {
        std::fprintf(stderr, "usage: x64_fmod_probe <dir with fmodstudio.dll> <bank>... [--event P] [--instances N] [--seconds N] [--busy N] [--spu N] [--at X,Y,Z] [--list] [--sound KEY] [--stream] [--param N=V] [--wav FILE]\n");
        return 2;
    }
    Probe p{o};
    E& ex = p.ex;
    if (!ex.Reset() || !ex.MapRegion(kCode, 0x1000, "code") || !ex.MapRegion(kData, 0x10000, "data")) return 1;
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\probe.exe";
    cfg.path_map.emplace_back("C:\\Game", o.dir);
    cfg.path_map.emplace_back("C:\\Banks", std::filesystem::absolute(o.banks[0]).parent_path().string()); // every bank in one folder
    if (!o.wav.empty()) {
        cfg.path_map.emplace_back("C:\\Out", std::filesystem::absolute(o.wav).parent_path().string());
        cfg.writable_prefixes.push_back("C:\\Out");
    }
    cfg.steam_config.emplace();
    cfg.steam_config->url_launcher = [](const std::string&) { return false; };
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    // No main image is loaded: the CRT of the DLLs reads PEB.ProcessParameters->Flags when a thread ends.
    if (const uint64_t params = ex.HeapAlloc(0x440, true)) ex.WriteU64(E::kPebVa + 0x20, params);
    ex.SetGuestDllDirectory(o.dir);
    ex.SetStepsPerMicrosecond(o.spu);
    bool ok = false;
    ex.RegisterImport("MackyProbeMain", [&](macky::X64CpuState&, E& e) {
        std::string err;
        // Under Run, so that DllMain and everything after it runs with the guest's threads scheduled.
        if (!e.LoadGuestDll(o.dir + "/fmodstudio.dll", &err)) { std::fprintf(stderr, "%s\n", err.c_str()); return false; }
        ok = p.Main();
        e.RequestExit(ok ? 0 : 1);
        return true;
    });
    const uint64_t t = ex.AddImportTrampoline("probe", "MackyProbeMain");
    uint8_t code[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3};
    std::memcpy(code + 6, &t, 8);
    ex.WriteMem(kCode, code, sizeof code);
    const uint8_t spin[] = {0x48, 0xFF, 0xC0, 0xEB, 0xFB}; // inc rax; jmp $-3
    ex.WriteMem(kCode + 0x100, spin, sizeof spin);
    const auto r = ex.Run(kCode, ~0ull);
    std::fflush(stdout);
    if (!ok) std::fprintf(stderr, "stopped: reason %d at 0x%llx %s!%s %s\n", static_cast<int>(r.reason), static_cast<unsigned long long>(r.rip),
                          r.import_dll.c_str(), r.import_function.c_str(), r.error.c_str());
    return ok ? 0 : 1;
}
