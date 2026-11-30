// Pruebas de steam_bridge. La lógica se ejercita contra un cliente falso con el mismo layout de
// vtable que steamclient.dylib; el cliente real solo se toca en dos casos:
//   - MachOArchitectures sobre el steamclient.dylib instalado (si existe).
//   - MACKY_STEAM_LIVE=1: Init real contra Steam abierto (SteamAppId o steam_appid.txt en
//     MACKY_STEAM_APP_DIR). Sin esa variable se omite: no se puede asumir Steam abierto en CI.

#include "macky/steam_bridge/steam_bridge.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace sb = macky::steam_bridge;

namespace {

// ---------------------------------------------------------------- cliente falso
// Mismo layout de vtables que usa steam_api64.dll de AoMRT (ver índices en steam_bridge.cpp).
struct FakeObject {
    void** vtable;
};

struct Fake {
    bool create_ok = true;
    sb::HSteamPipe pipe = 7;
    sb::HSteamUser user = 3;
    sb::AppId_t app_id = 1934680;
    bool logged_on = true;
    uint64_t steam_id = 76561198000000001ull;
    bool owns = true;
    std::vector<std::string> missing_ifaces;
    std::vector<std::string> unknown_ifaces;
    std::vector<std::string> notified_missing;
    int released_users = 0;
    int released_pipes = 0;
    int shutdown_if_closed = 0;
    int connect_calls = 0;
    sb::AppId_t last_subscribed_query = 0;
    sb::HSteamUser last_generic_user = -1;
    std::pair<int32_t, int32_t> last_get_user_args{0, 0};
    std::deque<sb::CallbackMsg> queue;
    std::deque<std::vector<uint8_t>> payloads;
    int freed = 0;
    std::vector<uint8_t> call_result_data;
    bool call_result_failed = false;
    bool call_result_return = true;
    int call_result_reads = 0;
    int32_t last_result_size = 0;
    int32_t last_result_expected = 0;

    void* client_vt[40] = {};
    void* user_vt[10] = {};
    void* apps_vt[10] = {};
    void* utils_vt[20] = {};
    FakeObject client{client_vt};
    FakeObject user_obj{user_vt};
    FakeObject apps_obj{apps_vt};
    FakeObject utils_obj{utils_vt};
    int generic_token = 0;
} g;

sb::HSteamPipe CreatePipe(void*) { return g.pipe; }
bool ReleasePipe(void*, sb::HSteamPipe p) { assert(p == g.pipe); ++g.released_pipes; return true; }
sb::HSteamUser ConnectGlobal(void*, sb::HSteamPipe p) { assert(p == g.pipe); ++g.connect_calls; return g.user; }
bool ReleaseUser(void*, sb::HSteamPipe p, sb::HSteamUser u) {
    assert(p == g.pipe && u == g.user);
    ++g.released_users;
    return true;
}
void* GetUser(void*, int32_t a, int32_t b, const char* v) {
    g.last_get_user_args = {a, b};
    for (const auto& m : g.missing_ifaces) {
        if (m == v) return nullptr;
    }
    return std::strcmp(v, "SteamUser023") == 0 ? &g.user_obj : nullptr;
}
void* GetGeneric(void*, sb::HSteamUser u, sb::HSteamPipe p, const char* v) {
    assert(p == g.pipe);
    g.last_generic_user = u;
    for (const auto& m : g.missing_ifaces) {
        if (m == v) return nullptr;
    }
    if (std::strcmp(v, "SteamUtils010") == 0) return &g.utils_obj;
    return &g.generic_token;
}
void* GetApps(void*, sb::HSteamUser, sb::HSteamPipe, const char* v) {
    return std::strcmp(v, "STEAMAPPS_INTERFACE_VERSION008") == 0 ? &g.apps_obj : nullptr;
}
bool ShutdownIfClosed(void*) { ++g.shutdown_if_closed; return true; }
bool BLoggedOn(void*) { return g.logged_on; }
uint64_t GetSteamID(void*) { return g.steam_id; }
bool BIsSubscribedApp(void*, sb::AppId_t id) { g.last_subscribed_query = id; return g.owns; }
sb::AppId_t GetAppID(void*) { return g.app_id; }

void* FakeCreateInterface(const char* v, int32_t* rc) {
    assert(rc == nullptr);  // el original pasa NULL (xor edx, edx en 0x13b408ef5)
    if (!g.create_ok) return nullptr;
    if (std::strcmp(v, "SteamClient021") == 0) return &g.client;
    if (std::strncmp(v, "SteamClient", 11) == 0) return nullptr;  // solo se pide la 021
    return &g.generic_token;
}
bool FakeGetCallback(sb::HSteamPipe p, sb::CallbackMsg* out) {
    assert(p == g.pipe);
    if (g.queue.empty()) return false;
    *out = g.queue.front();
    return true;
}
void FakeFreeLast(sb::HSteamPipe) {
    assert(!g.queue.empty());
    g.queue.pop_front();
    ++g.freed;
}
bool FakeGetCallResult(sb::HSteamPipe p, sb::SteamAPICall_t, void* out, int32_t size, int32_t expected, bool* failed) {
    assert(p == g.pipe);
    ++g.call_result_reads;
    g.last_result_size = size;
    g.last_result_expected = expected;
    std::memcpy(out, g.call_result_data.data(), std::min<size_t>(size, g.call_result_data.size()));
    *failed = g.call_result_failed;
    return g.call_result_return;
}
bool FakeIsKnown(const char* v) {
    for (const auto& m : g.unknown_ifaces) {
        if (m == v) return false;
    }
    return true;
}
void FakeNotifyMissing(sb::HSteamPipe, const char* v) { g.notified_missing.emplace_back(v); }

sb::ClientLibrary FakeLibrary() {
    sb::ClientLibrary lib;
    lib.create_interface = FakeCreateInterface;
    lib.get_callback = FakeGetCallback;
    lib.free_last_callback = FakeFreeLast;
    lib.get_api_call_result = FakeGetCallResult;
    lib.notify_missing_interface = FakeNotifyMissing;
    return lib;  // is_known_interface: nullptr, como el steamclient.dylib arm64 real
}

void ResetFake() {
    Fake fresh;
    g.create_ok = fresh.create_ok;
    g.pipe = fresh.pipe;
    g.user = fresh.user;
    g.app_id = fresh.app_id;
    g.logged_on = fresh.logged_on;
    g.owns = fresh.owns;
    g.missing_ifaces.clear();
    g.unknown_ifaces.clear();
    g.notified_missing.clear();
    g.released_users = g.released_pipes = g.shutdown_if_closed = g.connect_calls = 0;
    g.last_generic_user = -1;
    g.queue.clear();
    g.payloads.clear();
    g.freed = 0;
    g.call_result_failed = false;
    g.call_result_return = true;
    g.call_result_reads = 0;
    g.client_vt[0] = reinterpret_cast<void*>(CreatePipe);
    g.client_vt[1] = reinterpret_cast<void*>(ReleasePipe);
    g.client_vt[2] = reinterpret_cast<void*>(ConnectGlobal);
    g.client_vt[4] = reinterpret_cast<void*>(ReleaseUser);
    g.client_vt[5] = reinterpret_cast<void*>(GetUser);
    g.client_vt[12] = reinterpret_cast<void*>(GetGeneric);
    g.client_vt[15] = reinterpret_cast<void*>(GetApps);
    g.client_vt[23] = reinterpret_cast<void*>(ShutdownIfClosed);
    g.user_vt[1] = reinterpret_cast<void*>(BLoggedOn);
    g.user_vt[2] = reinterpret_cast<void*>(GetSteamID);
    g.apps_vt[6] = reinterpret_cast<void*>(BIsSubscribedApp);
    g.utils_vt[9] = reinterpret_cast<void*>(GetAppID);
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

fs::path MakeAppDir(const char* appid_text) {
    char tmpl[] = "/tmp/macky_steam_bridge_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    assert(dir);
    if (appid_text) std::ofstream(fs::path(dir) / "steam_appid.txt") << appid_text << "\n";
    return dir;
}

sb::ClientLibrary g_lib;

void ClearSteamEnv() {
    unsetenv("SteamAppId");
    unsetenv("SteamGameId");
    unsetenv("SteamOverlayGameId");
}

void ConfigureFake(const fs::path& app_dir) {
    sb::SteamAPI_Shutdown();
    ResetFake();
    ClearSteamEnv();
    g_lib = FakeLibrary();
    sb::Config cfg;
    cfg.app_dir = app_dir.string();
    cfg.injected_library = &g_lib;
    sb::Configure(cfg);
}

// ---------------------------------------------------------------- pruebas
void TestRealSteamClientArchitecture() {
    const std::string path = sb::DefaultSteamClientPath();
    const auto archs = sb::MachOArchitectures(path);
    if (archs.empty()) {
        std::cout << "  (sin steamclient.dylib en " << path << "; se omite)\n";
        return;
    }
    std::cout << "  steamclient.dylib:";
    for (const auto& a : archs) std::cout << ' ' << a;
    std::cout << '\n';
    assert(std::find(archs.begin(), archs.end(), "arm64") != archs.end());
    assert(sb::MachOArchitectures("/etc/hosts").empty());
}

// 0x13b406e2b: si no se carga el módulo o no hay SteamClient021, el original devuelve 1.
void TestMissingClientIsHonest() {
    const fs::path dir = MakeAppDir("1934680");
    sb::SteamAPI_Shutdown();
    ClearSteamEnv();
    sb::Config cfg;
    cfg.app_dir = dir.string();
    cfg.steamclient_path = (dir / "no_existe.dylib").string();
    sb::Configure(cfg);
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(std::strlen(err) > 0);
    assert(!sb::GetStatus().initialized);
    assert(sb::SteamAPI_GetHSteamUser() == 0);
    assert(sb::SteamInternal_FindOrCreateUserInterface(3, "SteamFriends017") == nullptr);
    assert(sb::SteamInternal_CreateInterface("SteamUtils010") == nullptr);

    ConfigureFake(MakeAppDir("1934680"));
    g.create_ok = false;
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(std::strcmp(err, "No SteamClient021") == 0);
}

// El AppID sale de ISteamUtils010::GetAppID (0x13b407091), no del puente.
void TestNoAppId() {
    ConfigureFake(MakeAppDir(nullptr));
    g.app_id = 0;
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(std::strncmp(err, "No appID found.", 15) == 0);
    assert(!sb::GetStatus().initialized);
    assert(g.released_users == 1 && g.released_pipes == 1 && g.shutdown_if_closed == 1);

    // Sin steam_appid.txt pero el cliente sí conoce el AppID: Init sigue.
    ConfigureFake(MakeAppDir(nullptr));
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);
    assert(sb::GetStatus().app_id == 1934680);
    sb::SteamAPI_Shutdown();
}

void TestInitOwned() {
    ConfigureFake(MakeAppDir("1934680"));
    sb::SteamErrMsg err{};
    // Sin Steam_IsKnownInterface en el cliente, la lista no se valida (0x13b406f1c).
    const char versions[] = "SteamUser023\0SteamFriends999\0";
    assert(sb::SteamInternal_SteamAPI_Init(versions, &err) == sb::InitResult::OK);
    assert(err[0] == '\0');
    const auto st = sb::GetStatus();
    assert(st.initialized && st.logged_on && st.owns_app);
    assert(st.app_id == 1934680 && g.last_subscribed_query == 1934680);
    assert(st.steam_id == g.steam_id);
    assert(st.client_interface == "SteamClient021");
    // GetISteamUser recibe (pipe, user) como en 0x13b407014.
    assert(g.last_get_user_args.first == g.pipe && g.last_get_user_args.second == g.user);
    assert(std::strcmp(std::getenv("SteamAppId"), "1934680") == 0);
    assert(std::strcmp(std::getenv("SteamGameId"), "1934680") == 0);
    assert(std::strcmp(std::getenv("SteamOverlayGameId"), "1934680") == 0);
    assert(sb::SteamAPI_GetHSteamUser() == g.user);
    assert(sb::SteamInternal_FindOrCreateUserInterface(g.user, "SteamFriends017") == &g.generic_token);
    assert(g.last_generic_user == g.user);
    // El usuario pasa sin validar (0x13b408f1c).
    assert(sb::SteamInternal_FindOrCreateUserInterface(0, "SteamFriends017") == &g.generic_token);
    assert(g.last_generic_user == 0);
    assert(sb::SteamInternal_FindOrCreateUserInterface(g.user, nullptr) == nullptr);
    g.missing_ifaces = {"SteamFoo001"};
    assert(sb::SteamInternal_FindOrCreateUserInterface(g.user, "SteamFoo001") == nullptr);
    assert(g.notified_missing == std::vector<std::string>{"SteamFoo001"});
    g.missing_ifaces.clear();
    // CreateInterface va directo al CreateInterface del cliente con cualquier versión.
    assert(sb::SteamInternal_CreateInterface("SteamUtils010") == &g.generic_token);
    assert(sb::SteamInternal_CreateInterface("SteamClient021") == &g.client);
    // Segunda llamada: ya hay cliente, no reconecta.
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);
    assert(g.connect_calls == 1);

    sb::SteamAPI_Shutdown();
    assert(g.released_users == 1 && g.released_pipes == 1 && g.shutdown_if_closed == 1);
    assert(!sb::GetStatus().initialized);
    assert(sb::SteamAPI_GetHSteamUser() == 0);
    assert(sb::SteamInternal_CreateInterface("SteamUtils010") == nullptr);
    assert(sb::SteamInternal_FindOrCreateUserInterface(g.user, "SteamFriends017") == nullptr);
    // Shutdown repetido: el original no tiene chequeo, pero sin cliente no llama a nada.
    sb::SteamAPI_Shutdown();
    assert(g.released_pipes == 1 && g.shutdown_if_closed == 1);
}

void TestNotOwnedFails() {
    ConfigureFake(MakeAppDir("1934680"));
    g.owns = false;
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(std::strstr(err, "no posee"));
    assert(!sb::GetStatus().initialized && sb::SteamAPI_GetHSteamUser() == 0);
    assert(g.released_users == 1 && g.released_pipes == 1);  // no deja la conexión colgada
}

void TestNotLoggedOnFails() {
    ConfigureFake(MakeAppDir("1934680"));
    g.logged_on = false;
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(!sb::GetStatus().initialized);
}

void TestSteamNotRunning() {
    ConfigureFake(MakeAppDir("1934680"));
    g.pipe = 0;
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::NoSteamClient);
    assert(std::strstr(err, "Steam is probably not running"));
    assert(g.released_pipes == 0);

    // ConnectToGlobalUser falla: 1, y el pipe se libera dos veces (0x13b4073ab + Shutdown).
    ConfigureFake(MakeAppDir("1934680"));
    g.user = 0;
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::FailedGeneric);
    assert(std::strcmp(err, "ConnectToGlobalUser failed.") == 0);
    assert(g.released_pipes == 2 && g.released_users == 0);
}

void TestVersionMismatch() {
    ConfigureFake(MakeAppDir("1934680"));
    g_lib.is_known_interface = FakeIsKnown;
    g.unknown_ifaces = {"SteamFriends999"};
    sb::SteamErrMsg err{};
    const char versions[] = "SteamUser023\0SteamFriends999\0";
    assert(sb::SteamInternal_SteamAPI_Init(versions, &err) == sb::InitResult::VersionMismatch);
    assert(std::strcmp(err, "No SteamFriends999") == 0);
    assert(g.notified_missing == std::vector<std::string>{"SteamFriends999"});
    assert(!sb::GetStatus().initialized);

    ConfigureFake(MakeAppDir("1934680"));
    g.missing_ifaces = {"SteamUtils010"};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::VersionMismatch);
    assert(std::strcmp(err, "No SteamUtils010") == 0 && g.last_generic_user == 0);

    ConfigureFake(MakeAppDir("1934680"));
    g.missing_ifaces = {"SteamUser023"};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::VersionMismatch);
    assert(std::strcmp(err, "No SteamUser023") == 0);
}

struct Recorder {
    std::vector<int32_t> runs;
    std::vector<std::pair<sb::SteamAPICall_t, bool>> results;
    int32_t last_value = 0;
    int32_t size = sizeof(int32_t);
};

void RecRun(void* key, void* param) {
    auto* r = static_cast<Recorder*>(key);
    int32_t v = 0;
    std::memcpy(&v, param, sizeof(v));
    r->runs.push_back(v);
}
void RecResult(void* key, void* param, bool io_failure, sb::SteamAPICall_t call) {
    auto* r = static_cast<Recorder*>(key);
    std::memcpy(&r->last_value, param, sizeof(r->last_value));
    r->results.emplace_back(call, io_failure);
}
int32_t RecSize(void* key) { return static_cast<Recorder*>(key)->size; }

void TestCallbacks() {
    ConfigureFake(MakeAppDir("1934680"));
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);

    // Estáticos: el registro doble deja una entrada huérfana para siempre (igual que el original).
    static Recorder rec;
    static sb::CallbackTarget target{&rec, RecRun, RecResult};
    sb::SteamAPI_RegisterCallback(&target, 304);  // PersonaStateChange_t
    assert((target.flags & sb::kCallbackFlagRegistered) && target.callback_id == 304);

    int32_t payload = 42;
    PushCallback(304, &payload, sizeof(payload));
    int32_t other = 9;
    PushCallback(331, &other, sizeof(other));  // nadie escucha: se libera igual
    sb::SteamAPI_RunCallbacks();
    assert(rec.runs == std::vector<int32_t>{42});
    assert(g.freed == 2 && g.queue.empty());
    // El parámetro se pone en cero antes de liberarlo (0x13b4047fe).
    int32_t zeroed = -1;
    std::memcpy(&zeroed, g.payloads[0].data(), sizeof(zeroed));
    assert(zeroed == 0);

    // Registro doble: dos entradas. Unregister borra una y apaga el bit0; el segundo no hace nada.
    sb::SteamAPI_RegisterCallback(&target, 304);
    PushCallback(304, &payload, sizeof(payload));
    sb::SteamAPI_RunCallbacks();
    assert(rec.runs.size() == 3);
    sb::SteamAPI_UnregisterCallback(&target);
    assert(!(target.flags & sb::kCallbackFlagRegistered));
    sb::SteamAPI_UnregisterCallback(&target);
    PushCallback(304, &payload, sizeof(payload));
    sb::SteamAPI_RunCallbacks();
    assert(rec.runs.size() == 4);  // queda una entrada huérfana, como en 0x13b404127
    sb::SteamAPI_RegisterCallback(&target, 304);  // 2 entradas
    sb::SteamAPI_UnregisterCallback(&target);     // vuelve a 1: la huérfana no se puede quitar
    PushCallback(304, &payload, sizeof(payload));
    sb::SteamAPI_RunCallbacks();
    assert(rec.runs.size() == 5);

    // Bit "game server": el despacho de cliente lo salta (0x13b4042e0).
    Recorder gs;
    sb::CallbackTarget gs_target{&gs, RecRun, nullptr};
    gs_target.flags = sb::kCallbackFlagGameServer;
    sb::SteamAPI_RegisterCallback(&gs_target, 304);
    PushCallback(304, &payload, sizeof(payload));
    sb::SteamAPI_RunCallbacks();
    assert(gs.runs.empty() && rec.runs.size() == 6);
    sb::SteamAPI_UnregisterCallback(&gs_target);
    sb::SteamAPI_Shutdown();
}

// Un callback que quita al siguiente del mismo id durante el despacho: el cursor vivo lo salta.
Recorder g_first, g_second;
sb::CallbackTarget g_second_target{&g_second, RecRun, nullptr};
void RunAndUnregisterSecond(void* key, void* param) {
    RecRun(key, param);
    sb::SteamAPI_UnregisterCallback(&g_second_target);
}
int g_depth = 0, g_max_depth = 0, g_reentrant_runs = 0;
void Reentrant(void*, void*) {
    ++g_depth;
    g_max_depth = std::max(g_max_depth, g_depth);
    ++g_reentrant_runs;
    sb::SteamAPI_RunCallbacks();  // no debe despachar en anidado
    --g_depth;
}

void TestDispatchSafety() {
    ConfigureFake(MakeAppDir("1934680"));
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);
    sb::CallbackTarget first{&g_first, RunAndUnregisterSecond, nullptr};
    sb::SteamAPI_RegisterCallback(&first, 500);
    sb::SteamAPI_RegisterCallback(&g_second_target, 500);
    int32_t v = 1;
    PushCallback(500, &v, sizeof(v));
    sb::SteamAPI_RunCallbacks();
    assert(g_first.runs.size() == 1 && g_second.runs.empty());
    sb::SteamAPI_UnregisterCallback(&first);

    sb::CallbackTarget re{nullptr, Reentrant, nullptr};
    sb::SteamAPI_RegisterCallback(&re, 501);
    PushCallback(501, &v, sizeof(v));
    PushCallback(501, &v, sizeof(v));
    sb::SteamAPI_RunCallbacks();
    assert(g_reentrant_runs == 2 && g_max_depth == 1 && g.queue.empty());
    sb::SteamAPI_UnregisterCallback(&re);
    sb::SteamAPI_Shutdown();
}

void TestCallResults() {
    ConfigureFake(MakeAppDir("1934680"));
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);

    Recorder rec;
    sb::CallbackTarget target{&rec, RecRun, RecResult, RecSize};
    target.callback_id = 1101;  // m_iCallback del resultado esperado, lo fija el CCallResult
    // Un CCallback del juego para 703 también lo recibe: el handler interno es uno más.
    Recorder watcher;
    sb::CallbackTarget watch703{&watcher, RecRun, nullptr};
    sb::SteamAPI_RegisterCallback(&watch703, sb::kSteamAPICallCompletedId);

    sb::SteamAPI_RegisterCallResult(&target, 0x77);
    int32_t result_value = 1234;
    g.call_result_data.assign(reinterpret_cast<uint8_t*>(&result_value),
                              reinterpret_cast<uint8_t*>(&result_value) + sizeof(result_value));
    // El 703 trae otro id y otro tamaño: el original usa los del objeto (0x13b404556/0x13b404559).
    sb::SteamAPICallCompleted done{0x77, 9999, 64};
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    sb::SteamAPI_RunCallbacks();
    assert(rec.results.size() == 1);
    assert(rec.results[0].first == 0x77 && !rec.results[0].second);
    assert(rec.last_value == 1234);
    assert(g.last_result_expected == 1101 && g.last_result_size == static_cast<int32_t>(sizeof(int32_t)));
    assert(watcher.runs.size() == 2);
    assert(g.queue.empty());

    // Desregistrado antes de completar: no llega.
    sb::SteamAPI_RegisterCallResult(&target, 0x88);
    sb::SteamAPI_RegisterCallResult(&target, 0x88);
    sb::SteamAPI_UnregisterCallResult(&target, 0x88);  // borra todas las entradas
    done.async_call = 0x88;
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    sb::SteamAPI_RunCallbacks();
    assert(rec.results.size() == 1);

    // io_failure es solo bFailed; el bool que devuelve GetAPICallResult se descarta.
    sb::SteamAPI_RegisterCallResult(&target, 0x99);
    g.call_result_return = false;
    done.async_call = 0x99;
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    sb::SteamAPI_RunCallbacks();
    assert(rec.results.size() == 2 && !rec.results[1].second);
    g.call_result_return = true;
    sb::SteamAPI_RegisterCallResult(&target, 0x9A);
    g.call_result_failed = true;
    done.async_call = 0x9A;
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    sb::SteamAPI_RunCallbacks();
    assert(rec.results.size() == 3 && rec.results[2].second);
    g.call_result_failed = false;

    // Dos objetos con el mismo handle: una sola lectura, los dos reciben el resultado.
    Recorder rec2;
    sb::CallbackTarget target2{&rec2, RecRun, RecResult, RecSize};
    target2.callback_id = 1101;
    sb::SteamAPI_RegisterCallResult(&target, 0xAA);
    sb::SteamAPI_RegisterCallResult(&target2, 0xAA);
    const int reads = g.call_result_reads;
    done.async_call = 0xAA;
    PushCallback(sb::kSteamAPICallCompletedId, &done, sizeof(done));
    sb::SteamAPI_RunCallbacks();
    assert(g.call_result_reads == reads + 1);
    assert(rec.results.size() == 4 && rec2.results.size() == 1 && rec2.last_value == 1234);

    // El handle 0 se acepta (el original no lo filtra) y nunca completa.
    sb::SteamAPI_RegisterCallResult(&target, 0);
    sb::SteamAPI_UnregisterCallResult(&target, 0);
    sb::SteamAPI_UnregisterCallback(&watch703);

    sb::SteamAPI_Shutdown();
    // Sin pipe, RunCallbacks no toca el cliente (0x13b4088d6).
    int32_t payload = 1;
    PushCallback(304, &payload, sizeof(payload));
    sb::SteamAPI_RunCallbacks();
    assert(g.queue.size() == 1);
}

int g_ctx_fills = 0;
void FillContext(void* ctx) {
    ++g_ctx_fills;
    *static_cast<void**>(ctx) = sb::SteamInternal_FindOrCreateUserInterface(sb::SteamAPI_GetHSteamUser(), "SteamUser023");
}

// Contador global [0x13b449838]: sube al cargar el módulo en Init (0x13b4068df) y en Shutdown
// si el módulo estaba cargado (0x13b408b89). ContextInit compara y rellena con fn(data+0x10).
void TestContextInit() {
    ConfigureFake(MakeAppDir("1934680"));
    struct {
        void (*fn)(void*);
        uintptr_t counter;
        void* ctx[4];
    } data{FillContext, 0, {}};
    static_assert(offsetof(decltype(data), ctx) == 0x10, "layout de CSteamAPIContextInitData");
    sb::SteamErrMsg err{};
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);
    void* ctx = sb::SteamInternal_ContextInit(&data);
    assert(ctx == &data.ctx[0]);
    assert(g_ctx_fills == 1 && data.ctx[0] == &g.generic_token);
    const uintptr_t gen = data.counter;
    sb::SteamInternal_ContextInit(&data);
    assert(g_ctx_fills == 1 && data.counter == gen);  // misma generación: no se recalcula

    sb::SteamAPI_Shutdown();  // +1
    sb::SteamInternal_ContextInit(&data);
    assert(g_ctx_fills == 2 && data.counter == gen + 1 && data.ctx[0] == nullptr);
    sb::SteamAPI_Shutdown();  // sin módulo cargado: no sube
    sb::SteamInternal_ContextInit(&data);
    assert(g_ctx_fills == 2);

    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::OK);  // +1
    sb::SteamInternal_ContextInit(&data);
    assert(g_ctx_fills == 3 && data.counter == gen + 2 && data.ctx[0] == &g.generic_token);
    sb::SteamAPI_Shutdown();

    // Un Init fallido carga el módulo y llama a Shutdown: dos generaciones.
    const uintptr_t before = data.counter + 1;  // el Shutdown anterior ya subió una
    g.pipe = 0;
    assert(sb::SteamInternal_SteamAPI_Init(nullptr, &err) == sb::InitResult::NoSteamClient);
    g.pipe = 7;
    sb::SteamInternal_ContextInit(&data);
    assert(data.counter == before + 2 && g_ctx_fills == 4);
    assert(sb::SteamInternal_ContextInit(nullptr) == nullptr);
}

void TestRestartAppIfNecessary() {
    std::vector<std::string> urls;
    auto launcher = [&](const std::string& url) { urls.push_back(url); return true; };

    sb::SteamAPI_Shutdown();
    ClearSteamEnv();
    sb::Config cfg;
    cfg.url_launcher = launcher;
    cfg.app_dir = MakeAppDir("1934680").string();
    sb::Configure(cfg);
    assert(!sb::SteamAPI_RestartAppIfNecessary(0));        // 0x13b408390
    assert(!sb::SteamAPI_RestartAppIfNecessary(1934680));  // steam_appid.txt: sigue
    assert(urls.empty());

    cfg.app_dir = MakeAppDir("0").string();  // atoi == 0: no cuenta
    sb::Configure(cfg);
    setenv("SteamAppId", "1934680", 1);  // lanzado por Steam
    assert(!sb::SteamAPI_RestartAppIfNecessary(1934680));
    setenv("SteamAppId", "0", 1);
    assert(sb::SteamAPI_RestartAppIfNecessary(1934680));
    setenv("SteamAppId", std::string(32, '1').c_str(), 1);  // > 31 caracteres: se ignora
    assert(sb::SteamAPI_RestartAppIfNecessary(1934680));
    unsetenv("SteamAppId");
    assert(urls.size() == 2 && urls[0] == "steam://run/1934680");

    cfg.command_line_args = "-novid +connect 1.2.3.4/x_y~";
    sb::Configure(cfg);
    assert(sb::SteamAPI_RestartAppIfNecessary(1934680));
    assert(urls.back() == "steam://run/1934680//-novid%20%2Bconnect%201.2.3.4%2Fx_y%7E");

    cfg.url_launcher = [](const std::string&) { return false; };
    sb::Configure(cfg);
    assert(!sb::SteamAPI_RestartAppIfNecessary(1934680));
}

void TestLiveSteamClient() {
    const char* live = std::getenv("MACKY_STEAM_LIVE");
    if (!live || std::strcmp(live, "1") != 0) {
        std::cout << "  (MACKY_STEAM_LIVE!=1; se omite la conexión con el Steam real)\n";
        return;
    }
    sb::SteamAPI_Shutdown();
    sb::Config cfg;
    if (const char* dir = std::getenv("MACKY_STEAM_APP_DIR")) cfg.app_dir = dir;
    sb::Configure(cfg);
    sb::SteamErrMsg err{};
    const auto rc = sb::SteamInternal_SteamAPI_Init(nullptr, &err);
    const auto st = sb::GetStatus();
    std::cout << "  Init real = " << static_cast<int>(rc) << " (" << err << ")"
              << " app=" << st.app_id << " iface=" << st.client_interface
              << " logged_on=" << st.logged_on << " owns=" << st.owns_app
              << " steam_id=" << st.steam_id << '\n';
    if (rc == sb::InitResult::OK) {
        assert(st.initialized && st.logged_on && st.owns_app && st.steam_id != 0);
        sb::SteamAPI_RunCallbacks();
        sb::SteamAPI_Shutdown();
    } else {
        assert(!st.initialized && std::strlen(err) > 0);
    }
}

}  // namespace

int main() {
    std::cout << "steam_bridge:\n";
    TestRealSteamClientArchitecture();
    TestMissingClientIsHonest();
    TestNoAppId();
    TestInitOwned();
    TestNotOwnedFails();
    TestNotLoggedOnFails();
    TestSteamNotRunning();
    TestVersionMismatch();
    TestCallbacks();
    TestDispatchSafety();
    TestCallResults();
    TestContextInit();
    TestRestartAppIfNecessary();
    TestLiveSteamClient();
    std::cout << "steam_bridge: OK\n";
    return 0;
}
