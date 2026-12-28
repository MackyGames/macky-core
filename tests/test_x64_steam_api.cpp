// x64 shims: steam_api64.dll adapter over macky::steam_bridge. A fake steamclient (same vtable layout as the real one,
// injected with Config::injected_library) stands in for the Steam client; url_launcher is injected so nothing ever opens
// /usr/bin/open. No license, login or client is faked in the product code: the fake lives only in this test.

#include "macky/steam_bridge/steam_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_steam_api.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace sb = macky::steam_bridge;
using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace fs = std::filesystem;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr const char* kDll = "steam_api64.dll";

// ------------------------------------------------------------ fake steamclient (ARM64 host side)
struct FakeObject { void** vtable; };
struct Fake {
    bool create_ok = true;
    sb::HSteamPipe pipe = 7;
    sb::HSteamUser user = 3;
    sb::AppId_t app_id = 1934680;
    bool logged_on = true;
    bool owns = true;
    std::deque<sb::CallbackMsg> queue;
    std::deque<std::vector<uint8_t>> payloads;
    std::vector<uint8_t> call_result_data;
    void* client_vt[40] = {};
    void* user_vt[10] = {};
    void* apps_vt[10] = {};
    void* utils_vt[20] = {};
    void* friends_vt[10] = {};
    void* friends18_vt[4] = {};
    void* stats_vt[8] = {};
    FakeObject client{client_vt}, user_obj{user_vt}, apps_obj{apps_vt}, utils_obj{utils_vt}, friends_obj{friends_vt},
        friends18_obj{friends18_vt}, stats_obj{stats_vt};
    void (*hook)(int, const char*) = nullptr;  // SteamAPIWarningMessageHook_t the guest installed (a host thunk)
    int stat_int_calls = 0, stat_float_calls = 0;
    int32_t stat_int_value = 0;
    int generic_token = 0;
} g;

sb::HSteamPipe CreatePipe(void*) { return g.pipe; }
bool ReleasePipe(void*, sb::HSteamPipe) { return true; }
sb::HSteamUser ConnectGlobal(void*, sb::HSteamPipe) { return g.user; }
bool ReleaseUser(void*, sb::HSteamPipe, sb::HSteamUser) { return true; }
void* GetUser(void*, int32_t, int32_t, const char* v) { return std::strcmp(v, "SteamUser023") == 0 ? &g.user_obj : nullptr; }
void* GetGeneric(void*, sb::HSteamUser, sb::HSteamPipe, const char* v) {
    if (std::strcmp(v, "SteamUtils010") == 0) return &g.utils_obj;
    if (std::strcmp(v, "SteamFriends017") == 0) return &g.friends_obj;
    if (std::strcmp(v, "SteamFriends018") == 0) return &g.friends18_obj;
    if (std::strcmp(v, "STEAMUSERSTATS_INTERFACE_VERSION013") == 0) return &g.stats_obj;
    return &g.generic_token;
}
void* GetApps(void*, sb::HSteamUser, sb::HSteamPipe, const char* v) {
    return std::strcmp(v, "STEAMAPPS_INTERFACE_VERSION008") == 0 ? &g.apps_obj : nullptr;
}
bool ShutdownIfClosed(void*) { return true; }
bool BLoggedOn(void*) { return g.logged_on; }
uint64_t GetSteamID(void*) { return 76561198000000001ull; }
bool BIsSubscribedApp(void*, sb::AppId_t) { return g.owns; }
sb::AppId_t GetAppID(void*) { return g.app_id; }
// ISteamFriends-like slot 3: (this, const char* in, char* out, uint64 n) -> strlen(in) + n; out = in upper-cased.
uint64_t FriendsSlot3(void*, const char* in, char* out, uint64_t n) {
    size_t i = 0;
    for (; in[i]; ++i) out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(in[i])));
    out[i] = 0;
    return i + n;
}

// Typed-proxy fakes (Itanium ABI, as the real steamclient.dylib): SteamClient021 slots 9 / 20 / 22, SteamUtils010 slot 4,
// SteamFriends018 slot 0, SteamUserStats013 slots 2 / 3 (SetStat int / float: declaration order).
void* GetUtilsFn(void*, sb::HSteamPipe, const char* v) { return std::strcmp(v, "SteamUtils010") == 0 ? &g.utils_obj : nullptr; }
void RunFrameFn(void*) { if (g.hook) g.hook(2, "careful"); }
void SetWarningHookFn(void*, void (*fn)(int, const char*)) { g.hook = fn; }
const char* GetIPCountryFn(void*) { static const char kCountry[] = "CO"; return kCountry; }
const char* GetPersonaNameFn(void*) { static const char kName[] = "Player One"; return kName; }
bool SetStatIntFn(void*, const char*, int32_t v) { ++g.stat_int_calls; g.stat_int_value = v; return true; }
bool SetStatFloatFn(void*, const char*, float) { ++g.stat_float_calls; return true; }

void* FakeCreateInterface(const char* v, int32_t*) {
    if (!g.create_ok) return nullptr;
    if (std::strcmp(v, "SteamClient021") == 0) return &g.client;
    return &g.generic_token;
}
bool FakeGetCallback(sb::HSteamPipe, sb::CallbackMsg* out) {
    if (g.queue.empty()) return false;
    *out = g.queue.front();
    return true;
}
void FakeFreeLast(sb::HSteamPipe) { g.queue.pop_front(); }
bool FakeGetCallResult(sb::HSteamPipe, sb::SteamAPICall_t, void* out, int32_t size, int32_t, bool* failed) {
    std::memcpy(out, g.call_result_data.data(), std::min<size_t>(size, g.call_result_data.size()));
    *failed = false;
    return true;
}
sb::ClientLibrary g_lib;

void ResetFake() {
    Fake fresh;
    g.create_ok = true; g.pipe = fresh.pipe; g.user = fresh.user; g.app_id = fresh.app_id;
    g.logged_on = true; g.owns = true; g.queue.clear(); g.payloads.clear();
    g.client_vt[0] = reinterpret_cast<void*>(CreatePipe);
    g.client_vt[1] = reinterpret_cast<void*>(ReleasePipe);
    g.client_vt[2] = reinterpret_cast<void*>(ConnectGlobal);
    g.client_vt[4] = reinterpret_cast<void*>(ReleaseUser);
    g.client_vt[5] = reinterpret_cast<void*>(GetUser);
    g.client_vt[9] = reinterpret_cast<void*>(GetUtilsFn);
    g.client_vt[12] = reinterpret_cast<void*>(GetGeneric);
    g.client_vt[20] = reinterpret_cast<void*>(RunFrameFn);
    g.client_vt[22] = reinterpret_cast<void*>(SetWarningHookFn);
    g.hook = nullptr; g.stat_int_calls = 0; g.stat_float_calls = 0; g.stat_int_value = 0;
    g.utils_vt[4] = reinterpret_cast<void*>(GetIPCountryFn);
    g.friends18_vt[0] = reinterpret_cast<void*>(GetPersonaNameFn);
    g.stats_vt[2] = reinterpret_cast<void*>(SetStatIntFn);
    g.stats_vt[3] = reinterpret_cast<void*>(SetStatFloatFn);
    g.client_vt[15] = reinterpret_cast<void*>(GetApps);
    g.client_vt[23] = reinterpret_cast<void*>(ShutdownIfClosed);
    g.user_vt[1] = reinterpret_cast<void*>(BLoggedOn);
    g.user_vt[2] = reinterpret_cast<void*>(GetSteamID);
    g.apps_vt[6] = reinterpret_cast<void*>(BIsSubscribedApp);
    g.utils_vt[9] = reinterpret_cast<void*>(GetAppID);
    g.friends_vt[3] = reinterpret_cast<void*>(FriendsSlot3);
}
void PushCallback(int32_t id, const void* data, size_t size) {
    g.payloads.emplace_back(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    sb::CallbackMsg msg{};
    msg.user = g.user;
    msg.callback_id = id;
    msg.param = g.payloads.back().data();
    msg.param_size = static_cast<int32_t>(size);
    g.queue.push_back(msg);
}

// ------------------------------------------------------------ guest harness
struct Calls {
    int run = 0, run_result = 0, ctx = 0, run_other = 0;
    uint64_t run_this = 0, run_result_this = 0, ctx_arg = 0;
    std::vector<uint8_t> run_param, result_param;
    uint64_t result_io = 99, result_call = 0;
    int warn = 0;
    uint64_t warn_severity = 0;
    std::string warn_text;
} calls;

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::SteamApiAdapter> adapter;
    std::vector<std::string> urls;
    bool launcher_result = false;
    uint64_t next_str = kData + 0x2000;

    explicit Guest(const std::string& app_dir) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        macky::SteamApiOptions opt;
        opt.config.app_dir = app_dir;
        opt.config.injected_library = &g_lib;
        opt.config.url_launcher = [this](const std::string& u) { urls.push_back(u); return launcher_result; };
        adapter = macky::RegisterX64SteamApiShims(ex, opt);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        // Guest-side callbacks, as import trampolines the test handles itself.
        ex.RegisterImport("test_ctx_fn", [](X64CpuState&, X64HybridExecutor& e) { ++calls.ctx; calls.ctx_arg = e.Arg(0); return true; });
        ex.RegisterImport("test_run", [](X64CpuState&, X64HybridExecutor& e) {
            ++calls.run; calls.run_this = e.Arg(0);
            calls.run_param.assign(16, 0);
            e.ReadMem(e.Arg(1), calls.run_param.data(), 16);
            return true;
        });
        ex.RegisterImport("test_run_result", [](X64CpuState&, X64HybridExecutor& e) {
            ++calls.run_result; calls.run_result_this = e.Arg(0);
            calls.result_param.assign(16, 0);
            e.ReadMem(e.Arg(1), calls.result_param.data(), 16);
            calls.result_io = e.Arg(2) & 0xFF; calls.result_call = e.Arg(3);
            return true;
        });
        ex.RegisterImport("test_warn", [](X64CpuState&, X64HybridExecutor& e) {
            ++calls.warn; calls.warn_severity = e.Arg(0) & 0xFFFFFFFFull; calls.warn_text = e.ReadCString(e.Arg(1));
            return true;
        });
        ex.RegisterImport("test_size16", [](X64CpuState& cpu, X64HybridExecutor&) { cpu.gpr[X64CpuState::RAX] = 16; return true; });
        ex.RegisterImport("test_size12", [](X64CpuState& cpu, X64HybridExecutor&) { cpu.gpr[X64CpuState::RAX] = 12; return true; });
    }
    uint64_t Tramp(const char* fn, const char* dll = kDll) { return ex.AddImportTrampoline(dll, fn); }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(Tramp(fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t Str(const std::string& s) {
        const uint64_t va = next_str;
        ex.WriteMem(va, s.c_str(), s.size() + 1);
        next_str += s.size() + 16;
        return va;
    }
    uint64_t Raw(const std::string& s) {  // exact bytes (embedded NULs)
        const uint64_t va = next_str;
        ex.WriteMem(va, s.data(), s.size());
        next_str += s.size() + 16;
        return va;
    }
    // CCallbackBase {vtable, flags(+8), id(+0xC)} with vtable {run_result, run, size}.
    uint64_t MakeCallback(uint64_t at, uint64_t vt, const char* size_fn, uint32_t id) {
        ex.WriteU64(vt, Tramp("test_run_result", "test.dll"));
        ex.WriteU64(vt + 8, Tramp("test_run", "test.dll"));
        ex.WriteU64(vt + 16, Tramp(size_fn, "test.dll"));
        ex.WriteU64(at, vt);
        ex.WriteU64(at + 8, 0);
        ex.WriteU32(at + 0xC, id);
        return at;
    }
};

void ResetEnv(const fs::path& dir) {
    sb::SteamAPI_Shutdown();
    ResetFake();
    unsetenv("SteamAppId"); unsetenv("SteamGameId"); unsetenv("SteamOverlayGameId");
    g_lib = sb::ClientLibrary{};
    g_lib.create_interface = FakeCreateInterface;
    g_lib.get_callback = FakeGetCallback;
    g_lib.free_last_callback = FakeFreeLast;
    g_lib.get_api_call_result = FakeGetCallResult;
    (void)dir;
    calls = Calls{};
}
fs::path MakeDir(const char* appid_text) {
    char tmpl[] = "/tmp/macky_x64_steam_XXXXXX";
    const char* d = mkdtemp(tmpl);
    assert(d);
    if (appid_text) std::ofstream(fs::path(d) / "steam_appid.txt") << appid_text << "\n";
    return d;
}

// ------------------------------------------------------------ tests
void TestRestartAppIfNecessary() {
    {   // No SteamAppId and no steam_appid.txt: Steam is asked to run the game, and the answer comes from the launcher.
        const fs::path dir = MakeDir(nullptr);
        ResetEnv(dir);
        Guest gu(dir.string());
        gu.launcher_result = true;
        assert(gu.Call("SteamAPI_RestartAppIfNecessary", {1934680}) == 1);
        assert(gu.urls.size() == 1 && gu.urls[0] == "steam://run/1934680");
        gu.launcher_result = false;  // launching failed: the game carries on
        assert(gu.Call("SteamAPI_RestartAppIfNecessary", {1934680}) == 0);
        assert(gu.urls.size() == 2);
        assert(gu.Call("SteamAPI_RestartAppIfNecessary", {0}) == 0 && gu.urls.size() == 2);  // appid 0 is never launched
    }
    {   // SteamAppId in the environment: launched from Steam already, nothing is opened.
        const fs::path dir = MakeDir(nullptr);
        ResetEnv(dir);
        setenv("SteamAppId", "1934680", 1);
        Guest gu(dir.string());
        gu.launcher_result = true;
        assert(gu.Call("SteamAPI_RestartAppIfNecessary", {1934680}) == 0 && gu.urls.empty());
        unsetenv("SteamAppId");
    }
    {   // steam_appid.txt in the install folder: same.
        const fs::path dir = MakeDir("1934680");
        ResetEnv(dir);
        Guest gu(dir.string());
        gu.launcher_result = true;
        assert(gu.Call("SteamAPI_RestartAppIfNecessary", {1934680}) == 0 && gu.urls.empty());
    }
    std::printf("[x64_steam_api] RestartAppIfNecessary ok\n");
}

void TestInit() {
    const fs::path dir = MakeDir("1934680");
    {   // success: the list "SteamUser023\0SteamUtils010\0\0" is read from the guest, SteamErrMsg stays empty.
        ResetEnv(dir);
        Guest gu(dir.string());
        const uint64_t versions = gu.Raw(std::string("SteamUser023\0SteamUtils010\0", 27) + '\0');
        const uint64_t err = kData + 0x4000;
        std::string junk(1024, '\x55');
        gu.ex.WriteMem(err, junk.data(), junk.size());
        assert(gu.ex.LoaderModuleBase("steamclient64.dll") == 0);  // not mapped before Init
        assert(static_cast<uint32_t>(gu.Call("SteamInternal_SteamAPI_Init", {versions, err})) == 0);
        // Init leaves steamclient64.dll in the loader (GetModuleHandleA finds it, as on Windows).
        assert(gu.ex.LoaderModuleBase("steamclient64.dll") != 0);
        char out[1024];
        gu.ex.ReadMem(err, out, sizeof(out));
        assert(out[0] == 0);
        assert(sb::GetStatus().initialized && sb::GetStatus().app_id == 1934680);
        assert(static_cast<int32_t>(gu.Call("SteamAPI_GetHSteamUser", {})) == 3);
        // NULL out_error is accepted; a second Init is OK and does not connect twice.
        assert(static_cast<uint32_t>(gu.Call("SteamInternal_SteamAPI_Init", {0, 0})) == 0);
        gu.Call("SteamAPI_Shutdown", {});
        assert(!sb::GetStatus().initialized);
        assert(static_cast<int32_t>(gu.Call("SteamAPI_GetHSteamUser", {})) == 0);
    }
    struct Case { const char* what; void (*setup)(); uint32_t result; const char* text; };
    const Case cases[] = {
        {"no SteamClient021", [] { g.create_ok = false; }, 1, "No SteamClient021"},
        {"Steam not running", [] { g.pipe = 0; }, 2, "Steam is probably not running"},
        {"nobody signed in", [] { g.logged_on = false; }, 1, "no user is signed in"},
        {"does not own the app", [] { g.owns = false; }, 1, "does not own AppID 1934680"},
    };
    for (const Case& c : cases) {
        ResetEnv(dir);
        c.setup();
        Guest gu(dir.string());
        const uint64_t err = kData + 0x4000;
        assert(static_cast<uint32_t>(gu.Call("SteamInternal_SteamAPI_Init", {0, err})) == c.result);
        char out[1024];
        gu.ex.ReadMem(err, out, sizeof(out));
        assert(std::string(out).find(c.text) != std::string::npos);
        assert(!sb::GetStatus().initialized);  // a failure is never reported as a connected client
        assert(gu.ex.LoaderModuleBase("steamclient64.dll") == 0);  // nor leaves steamclient64.dll mapped
        std::printf("[x64_steam_api]   init failure \"%s\": %u \"%s\"\n", c.what, c.result, out);
    }
    {   // SteamAPI_Init (older entry point): bool.
        ResetEnv(dir);
        Guest gu(dir.string());
        assert(gu.Call("SteamAPI_Init", {}) == 1);
        gu.Call("SteamAPI_Shutdown", {});
        g.create_ok = false;
        assert(gu.Call("SteamAPI_Init", {}) == 0);
    }
    std::printf("[x64_steam_api] SteamInternal_SteamAPI_Init ok\n");
}

void TestContextInit() {
    const fs::path dir = MakeDir("1934680");
    ResetEnv(dir);
    Guest gu(dir.string());
    const uint64_t data = kData + 0x400;
    gu.ex.WriteU64(data, gu.Tramp("test_ctx_fn", "test.dll"));
    gu.ex.WriteU64(data + 8, 0);
    assert(gu.Call("SteamInternal_SteamAPI_Init", {0, 0}) == 0);
    assert(gu.Call("SteamInternal_ContextInit", {data}) == data + 0x10);
    assert(calls.ctx == 1 && calls.ctx_arg == data + 0x10);  // fn(&ctx) ran in the guest
    uint64_t counter = 0;
    gu.ex.ReadU64(data + 8, counter);
    assert(counter != 0);
    assert(gu.Call("SteamInternal_ContextInit", {data}) == data + 0x10);
    assert(calls.ctx == 1);  // same Steam generation: not again
    gu.Call("SteamAPI_Shutdown", {});
    assert(gu.Call("SteamInternal_SteamAPI_Init", {0, 0}) == 0);
    assert(gu.Call("SteamInternal_ContextInit", {data}) == data + 0x10);
    assert(calls.ctx == 2);  // a new init opens a new generation
    uint64_t counter2 = 0;
    gu.ex.ReadU64(data + 8, counter2);
    assert(counter2 > counter);
    assert(gu.Call("SteamInternal_ContextInit", {0}) == 0);
    std::printf("[x64_steam_api] SteamInternal_ContextInit ok\n");
}

void TestCallbacks() {
    const fs::path dir = MakeDir("1934680");
    ResetEnv(dir);
    Guest gu(dir.string());
    assert(gu.Call("SteamAPI_Init", {}) == 1);
    const uint64_t cb = gu.MakeCallback(kData + 0x500, kData + 0x600, "test_size16", 0);
    gu.Call("SteamAPI_RegisterCallback", {cb, 1234});
    uint8_t flags = 0; uint32_t id = 0;
    gu.ex.ReadMem(cb + 8, &flags, 1); gu.ex.ReadU32(cb + 0xC, id);
    assert((flags & 1) == 1 && id == 1234);  // the bridge's writes are mirrored into the guest object

    uint8_t payload[16];
    for (int i = 0; i < 16; ++i) payload[i] = static_cast<uint8_t>(0xA0 + i);
    PushCallback(1234, payload, 16);
    PushCallback(9999, payload, 16);  // nobody listens
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run == 1 && calls.run_this == cb);  // vtable[1] ran in the guest, once
    assert(std::memcmp(calls.run_param.data(), payload, 16) == 0);
    assert(g.queue.empty());

    gu.Call("SteamAPI_UnregisterCallback", {cb});
    gu.ex.ReadMem(cb + 8, &flags, 1);
    assert((flags & 1) == 0);
    PushCallback(1234, payload, 16);
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run == 1);

    // Call result: CCallResult sets its own id (5002) and size (12); the 703 message completes the handle.
    const uint64_t cr = gu.MakeCallback(kData + 0x700, kData + 0x800, "test_size12", 5002);
    gu.Call("SteamAPI_RegisterCallResult", {cr, 0xABC});
    g.call_result_data = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    sb::SteamAPICallCompleted done{0xABC, 5002, 12};
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run_result == 1 && calls.run_result_this == cr);  // vtable[0]
    assert(calls.result_io == 0 && calls.result_call == 0xABC);
    assert(calls.result_param[0] == 1 && calls.result_param[11] == 12);
    // Once delivered the registration is gone.
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run_result == 1);
    // Unregistering before completion.
    gu.Call("SteamAPI_RegisterCallResult", {cr, 0xDEF});
    gu.Call("SteamAPI_UnregisterCallResult", {cr, 0xDEF});
    done.async_call = 0xDEF;
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run_result == 1);
    // After Shutdown, RunCallbacks does nothing.
    gu.Call("SteamAPI_Shutdown", {});
    PushCallback(1234, payload, 16);
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run == 1);
    std::printf("[x64_steam_api] callbacks / call results ok\n");
}

// Steam's macOS client packs LobbyCreated_t {EResult, uint64 lobby} to 4 bytes (12) and a Windows game reads it packed
// to 8 (16). Unconverted, the game kept half of the lobby id and every invitation to it was refused.
int32_t g_polled_size = 0;
bool PollResultFn(void*, uint64_t, void* out, int32_t size, int32_t, bool* failed) {
    g_polled_size = size;
    std::memcpy(out, g.call_result_data.data(), std::min<size_t>(static_cast<size_t>(size), g.call_result_data.size()));
    *failed = false;
    return true;
}
void TestCallbackLayouts() {
    const fs::path dir = MakeDir("1934680");
    ResetEnv(dir);
    Guest gu(dir.string());
    assert(gu.Call("SteamAPI_Init", {}) == 1);
    constexpr uint64_t kLobby = 0x0186000012345678ull;
    uint8_t mac[12] = {1};
    std::memcpy(mac + 4, &kLobby, 8);
    auto check = [&](const std::vector<uint8_t>& win) {
        uint32_t result = 0; uint64_t lobby = 0;
        std::memcpy(&result, win.data(), 4); std::memcpy(&lobby, win.data() + 8, 8);
        assert(result == 1 && lobby == kLobby);
    };
    // Broadcast.
    const uint64_t cb = gu.MakeCallback(kData + 0x500, kData + 0x600, "test_size16", 0);
    gu.Call("SteamAPI_RegisterCallback", {cb, 513});
    PushCallback(513, mac, sizeof(mac));
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run == 1);
    check(calls.run_param);
    // CCallResult.
    const uint64_t cr = gu.MakeCallback(kData + 0x700, kData + 0x800, "test_size16", 513);
    gu.Call("SteamAPI_RegisterCallResult", {cr, 0xABC});
    g.call_result_data.assign(mac, mac + sizeof(mac));
    sb::SteamAPICallCompleted done{0xABC, 513, 12};
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    gu.Call("SteamAPI_RunCallbacks", {});
    assert(calls.run_result == 1);
    check(calls.result_param);
    // ISteamUtils::GetAPICallResult (vtable +0x68), what Age of Mythology: Retold polls.
    g.utils_vt[13] = reinterpret_cast<void*>(PollResultFn);
    const uint64_t utils = gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamUtils010")});
    const uint64_t out = kData + 0x4000, failed = kData + 0x4100;
    gu.ex.WriteU64(out + 16, 0x5555555555555555ull);
    gu.ex.WriteU64(failed, 0xFF);
    uint64_t vt = 0, fn = 0;
    gu.ex.ReadU64(utils, vt); gu.ex.ReadU64(vt + 0x68, fn);
    assert((gu.ex.CallGuest(fn, {utils, 0xABC, out, 16, 513, failed}) & 0xFF) == 1 && !gu.ex.GuestCallFailed());
    std::vector<uint8_t> win(16);
    gu.ex.ReadMem(out, win.data(), 16);
    check(win);
    uint64_t after = 0; uint8_t io = 1;
    gu.ex.ReadU64(out + 16, after); gu.ex.ReadMem(failed, &io, 1);
    assert(g_polled_size == 12 && after == 0x5555555555555555ull && io == 0);
    std::printf("[x64_steam_api] callback layouts ok\n");
}

void TestInterfaceProxy() {
    const fs::path dir = MakeDir("1934680");
    ResetEnv(dir);
    Guest gu(dir.string());
    // Before Init there is no client: no interface, honest null.
    assert(gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamFriends017")}) == 0);
    assert(gu.Call("SteamAPI_Init", {}) == 1);
    const uint64_t p = gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamFriends017")});
    assert(p != 0);
    assert(gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamFriends017")}) == p);  // same native -> same proxy
    assert(gu.Call("SteamInternal_FindOrCreateUserInterface", {3, 0}) == 0);
    assert(gu.Call("SteamInternal_CreateInterface", {gu.Str("SteamClient021")}) != 0);
    assert(macky::SteamApiProxyCount(*gu.adapter) == 2);
    // Guest calls vtable[3] through the proxy: `this` + a guest string + a guest out buffer + an integer.
    uint64_t vt = 0, fn = 0;
    gu.ex.ReadU64(p, vt);
    gu.ex.ReadU64(vt + 3 * 8, fn);
    const uint64_t out = kData + 0x5000;
    const uint64_t r = gu.ex.CallGuest(fn, {p, gu.Str("hola mundo"), out, 100});
    assert(!gu.ex.GuestCallFailed());
    assert(r == 10 + 100);
    assert(gu.ex.ReadCString(out) == "HOLA MUNDO");  // the native write came back to guest memory
    std::printf("[x64_steam_api] interface proxy ok\n");
}

// Typed marshaling of the interfaces AoM asks for (SteamClient021, SteamUser023, SteamUtils010): sub-interfaces wrapped in a
// guest proxy, const char* copied into guest memory, CSteamID returned through the MSVC hidden pointer, overloads in MSVC order
// and the guest warning hook forwarded through a host thunk.
void TestTypedProxy() {
    const fs::path dir = MakeDir("1934680");
    ResetEnv(dir);
    Guest gu(dir.string());
    assert(gu.Call("SteamAPI_Init", {}) == 1);
    auto slot_fn = [&](uint64_t proxy, int slot) {
        uint64_t vt = 0, fn = 0;
        assert(gu.ex.ReadU64(proxy, vt) && gu.ex.ReadU64(vt + 8 * static_cast<uint64_t>(slot), fn));
        return fn;
    };
    auto call = [&](uint64_t proxy, int slot, std::initializer_list<uint64_t> a) {  // up to 3 arguments, the rest zero
        uint64_t v[3] = {};
        std::copy(a.begin(), a.end(), v);
        const uint64_t r = gu.ex.CallGuest(slot_fn(proxy, slot), {proxy, v[0], v[1], v[2]});
        assert(!gu.ex.GuestCallFailed());
        return r;
    };
    const uint64_t client = gu.Call("SteamInternal_CreateInterface", {gu.Str("SteamClient021")});
    assert(client != 0);

    // (a) A method that returns another interface: ISteamClient::GetISteamUtils (slot 9) -> a NEW guest proxy of the version asked.
    const uint64_t utils = call(client, 9, {7, gu.Str("SteamUtils010")});
    assert(utils != 0 && utils != client);
    assert(gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamUtils010")}) == utils);  // same native -> same proxy
    assert(call(client, 9, {7, gu.Str("SteamUtils999")}) == 0);  // the native client has no such version: honest null
    assert((call(utils, 9, {}) & 0xFFFFFFFFull) == 1934680);  // GetAppID, through the wrapped proxy
    // ISteamClient::GetISteamUser (slot 5): (user, pipe, version).
    const uint64_t user = call(client, 5, {3, 7, gu.Str("SteamUser023")});
    assert(user != 0 && user != utils);
    assert((call(user, 1, {}) & 0xFF) == 1);  // BLoggedOn: a bool, masked to its byte

    // (c) CSteamID (an 8-byte class with constructors): MSVC x64 passes a hidden pointer in rdx and returns it in rax; the
    // Itanium ARM64 native returns the id in x0.
    const uint64_t sret = kData + 0x6000;
    gu.ex.WriteU64(sret, 0);
    const uint64_t r_id = call(user, 2, {sret});
    assert(r_id == sret);
    uint64_t id = 0;
    assert(gu.ex.ReadU64(sret, id) && id == 76561198000000001ull);

    // (b) const char*: the native pointer is host memory; the guest gets a copy in its own heap, reused for the same getter.
    const uint64_t country = call(utils, 4, {});  // ISteamUtils::GetIPCountry
    assert(country != 0 && country >= 0x10000);
    assert(gu.ex.Memory().IsMapped(country, 3) && gu.ex.ReadCString(country) == "CO");
    assert(call(utils, 4, {}) == country);
    const uint64_t friends = gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("SteamFriends018")});
    assert(friends != 0);
    const uint64_t persona = call(friends, 0, {});  // ISteamFriends::GetPersonaName
    assert(gu.ex.ReadCString(persona) == "Player One" && persona != country);

    // Overloads: MSVC lays SetStat(float) before SetStat(int); the native (Itanium) order is int, then float.
    const uint64_t stats = gu.Call("SteamInternal_FindOrCreateUserInterface", {3, gu.Str("STEAMUSERSTATS_INTERFACE_VERSION013")});
    assert(stats != 0);
    assert(call(stats, 3, {gu.Str("kills"), 42}) == 1);  // MSVC slot 3 = SetStat(const char*, int32)
    assert(g.stat_int_calls == 1 && g.stat_float_calls == 0 && g.stat_int_value == 42);
    assert(call(stats, 2, {gu.Str("distance"), 0}) == 1);  // MSVC slot 2 = SetStat(const char*, float)
    assert(g.stat_int_calls == 1 && g.stat_float_calls == 1);

    // SteamAPIWarningMessageHook_t: the guest function cannot be called by the native client; a host thunk forwards it.
    assert(g.hook == nullptr);
    call(client, 22, {gu.Tramp("test_warn", "test.dll")});
    assert(g.hook != nullptr);
    call(client, 20, {});  // RunFrame: the native client warns from inside the call
    assert(calls.warn == 1 && calls.warn_severity == 2 && calls.warn_text == "careful");
    call(client, 22, {0});  // clearing the hook
    assert(g.hook == nullptr);
    std::printf("[x64_steam_api] typed interface proxy ok\n");
}

} // namespace

int main() {
    TestRestartAppIfNecessary();
    TestInit();
    TestContextInit();
    TestCallbacks();
    TestCallbackLayouts();
    TestInterfaceProxy();
    TestTypedProxy();
    sb::SteamAPI_Shutdown();
    std::printf("[x64_steam_api] all ok\n");
    return 0;
}
