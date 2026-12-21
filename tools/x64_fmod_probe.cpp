// x64_fmod_probe: drives a game's own FMOD Studio DLLs (the x64 fmodstudio.dll and the fmod.dll it imports) as guest DLLs,
// without the game: creates the Studio system on the default output (WASAPI over CoreAudio), loads banks, plays one event
// and reports the mixer's health. Development tool: nothing of the game is copied or written.
//
//   x64_fmod_probe <dir with fmodstudio.dll> <bank> [<bank>...] [--event <event:/path>] [--instances N] [--seconds N]
//                  [--busy N] [--spu N] [--at X,Y,Z] [--list]
//   MACKY_AUDIO_STATS=2 MACKY_AUDIO_WAV=out.wav: see x64_shims_wasapi.hpp. Sound plays on the default output.
//   MACKY_X64_DLL_MODULES=<dir>: run the DLLs' native modules (macky_recomp <dll> --dll-cache <dir>).
//
// --at places the event around the listener, which looks at +Z with +X to its right (a 3D event pans to those speakers).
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
    std::string dir, event;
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

    bool Main() { // on the guest's main thread
        const uint64_t out = kData + 0x100, sys_p = kData + 0x108;
        // The way AoMRT_s.exe does it (0x1410ad5ef): create, then initialize with 512 channels on the automatic output.
        if (Studio("FMOD_Studio_System_Create", {sys_p, 0x20307})) return false;
        const uint64_t sys = Ptr(sys_p);
        if (Studio("FMOD_Studio_System_Initialize", {sys, 512, 0, 0, 0})) return false;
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
            if (Studio("FMOD_Studio_System_LoadBankFile", {sys, Str(guest), 0, out})) return false;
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
        if (!Place(inst) || Studio("FMOD_Studio_EventInstance_Start", {inst})) return false;
        for (int i = 1; i < o.instances; ++i) {
            if (Studio("FMOD_Studio_EventDescription_CreateInstance", {desc, out})) return false;
            inst = Ptr(out);
            if (!Place(inst) || Studio("FMOD_Studio_EventInstance_Start", {inst})) return false;
        }
        for (int i = 0; i < o.busy; ++i) ex.CreateGuestThread(kCode + 0x100, 0, {});
        const auto t0 = std::chrono::steady_clock::now();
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
        else if (o.dir.empty()) o.dir = a;
        else o.banks.push_back(a);
    }
    if (o.dir.empty() || o.banks.empty()) {
        std::fprintf(stderr, "usage: x64_fmod_probe <dir with fmodstudio.dll> <bank>... [--event P] [--instances N] [--seconds N] [--busy N] [--spu N] [--at X,Y,Z] [--list]\n");
        return 2;
    }
    Probe p{o};
    E& ex = p.ex;
    if (!ex.Reset() || !ex.MapRegion(kCode, 0x1000, "code") || !ex.MapRegion(kData, 0x10000, "data")) return 1;
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\probe.exe";
    cfg.path_map.emplace_back("C:\\Game", o.dir);
    cfg.path_map.emplace_back("C:\\Banks", std::filesystem::absolute(o.banks[0]).parent_path().string()); // every bank in one folder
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
