// steam_bridge: implementación host de steam_api64.dll contra el steamclient.dylib real.
// Ver include/macky/steam_bridge/steam_bridge.hpp para el contexto y las reglas.
//
// Procedencia de cada comportamiento (orden de autoridad de AGENTS.md):
//   - Lista de 12 exportaciones: `rabin2 -ij AoMRT_s.exe` (aomretold-mac/docs/analisis.md §6).
//   - Exportaciones de steamclient.dylib (arm64): `nm -gU` en esta máquina, 2026-11-30.
//   - Índices de vtable, versiones de interfaz, códigos y textos de error, y la semántica de las
//     12 exportaciones: desensamblado (r2, solo lectura) de steam_api64.dll que trae AoMRT,
//     image base 0x13b400000. Cada comportamiento lleva su VA en el comentario.

#include "macky/steam_bridge/steam_bridge.hpp"

#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

extern char** environ;

namespace macky::steam_bridge {
namespace {

// Índices de vtable de ISteamClient021, leídos del desensamblado de steam_api64.dll de AoMRT
// (VA con base 0x13b400000; MSVC y la ABI Itanium del cliente arm64 coinciden porque estas
// interfaces no tienen destructores virtuales ni sobrecargas en los índices usados).
constexpr int kClientCreateSteamPipe = 0;               // call [rax]        0x13b406eae
constexpr int kClientBReleaseSteamPipe = 1;             // call [rax+0x08]   0x13b408aea
constexpr int kClientConnectToGlobalUser = 2;           // call [r8+0x10]    0x13b406ec2
constexpr int kClientReleaseUser = 4;                   // call [rax+0x20]   0x13b408acd
constexpr int kClientGetISteamUser = 5;                 // call [rax+0x28]   0x13b407024
constexpr int kClientGetISteamGenericInterface = 12;    // call [rax+0x60]   0x13b406f7c, 0x13b408f49
constexpr int kClientGetISteamApps = 15;                // no lo usa el original (ver DESVIACIÓN)
constexpr int kClientBShutdownIfAllPipesClosed = 23;    // call [rax+0xb8]   0x13b408b26
// ISteamUtils010
constexpr int kUtilsGetAppID = 9;                       // call [rax+0x48]   0x13b407091
// ISteamUser023
constexpr int kUserBLoggedOn = 1;
constexpr int kUserGetSteamID = 2;                      // call [rax+0x10]   0x13b407359
// ISteamApps008
constexpr int kAppsBIsSubscribedApp = 6;

// Única versión que pide el original: lea r9, "SteamClient021" en 0x13b406deb.
constexpr const char* kClientVersion = "SteamClient021";
constexpr const char* kUtilsVersion = "SteamUtils010";  // 0x13b406f69
constexpr const char* kUserVersion = "SteamUser023";    // 0x13b40700d
constexpr const char* kAppsVersion = "STEAMAPPS_INTERFACE_VERSION008";

template <typename R, typename... A>
R VCall(void* object, int index, A... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    return reinterpret_cast<R (*)(void*, A...)>(vtable[index])(object, args...);
}

using CallbackMap = std::multimap<int32_t, CallbackTarget*>;            // 0x13b403f40
using CallResultMap = std::multimap<SteamAPICall_t, CallbackTarget*>;   // 0x13b403e00

struct State {
    std::recursive_mutex mutex;
    Config config;
    ClientLibrary library;
    bool library_loaded = false;
    // Espejo de los globales del original: [0x13b449820] client, [0x13b449828] módulo,
    // [0x13b449830] pipe, [0x13b449834] user, [0x13b449838] contador de ContextInit.
    void* client = nullptr;
    bool module_loaded = false;
    void* user_iface = nullptr;
    void* apps_iface = nullptr;
    Status status;
    uintptr_t context_counter = 0;
    CallbackMap callbacks;
    CallbackMap::iterator dispatch_cursor;  // [r14+0x10]: iterador vivo durante el despacho
    bool dispatching = false;
    HSteamPipe dispatch_pipe = 0;           // [r14+0x1c]
    CallResultMap call_results;
    // RunCallbacks: contador atómico [0x13b4498e0] y bandera "otra vuelta" [0x13b4498e4].
    std::atomic<int32_t> run_depth{0};
    std::atomic<bool> run_again{false};
};

State& S() {
    static State* state = new State();  // nunca se destruye: puede usarse en atexit del juego
    return *state;
}

// Handler interno de SteamAPICallCompleted_t (703) que el original registra como un CCallback
// más la primera vez que se llama RegisterCallResult (0x13b403e2e..0x13b403e46).
void OnCallCompleted(void* key, void* param);
CallbackTarget g_call_completed{nullptr, OnCallCompleted, nullptr, nullptr, 0, 0};

void SetError(SteamErrMsg* out, const std::string& text) {
    if (!out) return;
    std::snprintf(*out, sizeof(SteamErrMsg), "%s", text.c_str());
}

void DebugLog(const std::string& text) {  // OutputDebugStringA del original
    std::fputs(text.c_str(), stderr);
}

bool DefaultUrlLauncher(const std::string& url) {
    const char* argv[] = {"/usr/bin/open", url.c_str(), nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, argv[0], nullptr, nullptr, const_cast<char* const*>(argv), environ) != 0) {
        return false;
    }
    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    return WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0;
}

std::string ResolveClientPath(const Config& config) {
    if (!config.steamclient_path.empty()) return config.steamclient_path;
    if (const char* env = std::getenv("MACKY_STEAMCLIENT_PATH"); env && *env) return env;
    return DefaultSteamClientPath();
}

const char* CpuName(cpu_type_t type) {
    switch (type) {
        case CPU_TYPE_ARM64: return "arm64";
        case CPU_TYPE_X86_64: return "x86_64";
        case CPU_TYPE_X86: return "i386";
        case CPU_TYPE_ARM: return "arm";
        default: return "unknown";
    }
}

void SetEnvIfUnset(const char* name, const std::string& value) {
    const char* cur = std::getenv(name);
    if (!cur || !*cur) setenv(name, value.c_str(), 1);
}

// Cuerpo de SteamAPI_Shutdown (0x13b408a90). Requiere el mutex tomado.
void ShutdownLocked(State& s) {
    if (s.client && s.status.pipe && s.status.user) {
        VCall<bool>(s.client, kClientReleaseUser, s.status.pipe, s.status.user);
    }
    s.status.user = 0;
    if (s.client && s.status.pipe) VCall<bool>(s.client, kClientBReleaseSteamPipe, s.status.pipe);
    s.status.pipe = 0;
    // PENDIENTE: el original también libera un segundo pipe [0x13b449848] que Init crea solo si
    // aún no resolvió Steam_ReleaseThreadLocalMemory (0x13b406f47); aquí no se crea.
    if (s.client) VCall<bool>(s.client, kClientBShutdownIfAllPipesClosed);
    s.client = nullptr;
    s.user_iface = nullptr;
    s.apps_iface = nullptr;
    if (s.module_loaded) {
        // DESVIACIÓN (Mac): el original hace FreeLibrary(steamclient) aquí; dlclose de
        // steamclient.dylib con hilos del cliente vivos no es seguro, así que queda cargado.
        // El contador sí se incrementa igual que en 0x13b408b82..0x13b408b8c.
        ++s.context_counter;
        s.module_loaded = false;
    }
    const std::string path = s.status.steamclient_path;
    s.status = Status{};
    s.status.steamclient_path = path;
}

}  // namespace

// --- Utilidades -------------------------------------------------------------------------------

std::string DefaultSteamClientPath() {
    const char* home = std::getenv("HOME");
    return std::string(home ? home : "") +
           "/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/steamclient.dylib";
}

std::vector<std::string> MachOArchitectures(const std::string& path) {
    std::vector<std::string> archs;
    std::ifstream in(path, std::ios::binary);
    if (!in) return archs;
    uint32_t magic = 0;
    if (!in.read(reinterpret_cast<char*>(&magic), sizeof(magic))) return archs;

    if (magic == MH_MAGIC_64 || magic == MH_MAGIC) {
        cpu_type_t cpu = 0;
        if (in.read(reinterpret_cast<char*>(&cpu), sizeof(cpu))) archs.emplace_back(CpuName(cpu));
        return archs;
    }
    const uint32_t be_magic = OSSwapBigToHostInt32(magic);
    if (be_magic != FAT_MAGIC && be_magic != FAT_MAGIC_64) return archs;
    uint32_t count_be = 0;
    if (!in.read(reinterpret_cast<char*>(&count_be), sizeof(count_be))) return archs;
    const uint32_t count = std::min<uint32_t>(OSSwapBigToHostInt32(count_be), 32);
    const size_t entry_size = be_magic == FAT_MAGIC_64 ? sizeof(fat_arch_64) : sizeof(fat_arch);
    for (uint32_t i = 0; i < count; ++i) {
        std::vector<char> entry(entry_size);
        if (!in.read(entry.data(), static_cast<std::streamsize>(entry_size))) break;
        cpu_type_t cpu_be = 0;
        std::memcpy(&cpu_be, entry.data(), sizeof(cpu_be));  // cputype es el primer campo
        archs.emplace_back(CpuName(static_cast<cpu_type_t>(OSSwapBigToHostInt32(cpu_be))));
    }
    return archs;
}

std::optional<AppId_t> ResolveAppId(const std::string& app_dir) {
    auto parse = [](const std::string& text) -> std::optional<AppId_t> {
        char* end = nullptr;
        const unsigned long value = std::strtoul(text.c_str(), &end, 10);
        if (end == text.c_str() || value == 0 || value > 0xFFFFFFFFul) return std::nullopt;
        return static_cast<AppId_t>(value);
    };
    if (const char* env = std::getenv("SteamAppId"); env && *env) {
        if (auto id = parse(env)) return id;
    }
    const std::string file = (app_dir.empty() ? std::string(".") : app_dir) + "/steam_appid.txt";
    std::ifstream in(file);
    std::string line;
    if (in && std::getline(in, line)) return parse(line);
    return std::nullopt;
}

bool LoadSteamClient(const std::string& path, ClientLibrary* out, std::string* error) {
    auto fail = [&](const std::string& text) {
        if (error) *error = text;
        return false;
    };
    const auto archs = MachOArchitectures(path);
    if (archs.empty()) return fail("No se encontró steamclient.dylib en " + path + " (¿Steam para macOS instalado?)");
    if (std::find(archs.begin(), archs.end(), "arm64") == archs.end()) {
        return fail("steamclient.dylib no trae slice arm64 (solo " + archs.front() +
                    "); no se carga con Rosetta: hace falta un cliente de Steam universal");
    }
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return fail(std::string("dlopen de steamclient.dylib falló: ") + dlerror());

    ClientLibrary lib;
    lib.dl_handle = handle;
    lib.create_interface = reinterpret_cast<decltype(lib.create_interface)>(dlsym(handle, "CreateInterface"));
    lib.get_callback = reinterpret_cast<decltype(lib.get_callback)>(dlsym(handle, "Steam_BGetCallback"));
    lib.free_last_callback = reinterpret_cast<decltype(lib.free_last_callback)>(dlsym(handle, "Steam_FreeLastCallback"));
    lib.get_api_call_result = reinterpret_cast<decltype(lib.get_api_call_result)>(dlsym(handle, "Steam_GetAPICallResult"));
    if (!lib.create_interface || !lib.get_callback || !lib.free_last_callback || !lib.get_api_call_result) {
        dlclose(handle);
        return fail("steamclient.dylib no exporta CreateInterface / Steam_BGetCallback / "
                    "Steam_FreeLastCallback / Steam_GetAPICallResult");
    }
    // Opcionales (el original sigue si GetProcAddress devuelve NULL).
    lib.is_known_interface = reinterpret_cast<decltype(lib.is_known_interface)>(dlsym(handle, "Steam_IsKnownInterface"));
    lib.notify_missing_interface =
        reinterpret_cast<decltype(lib.notify_missing_interface)>(dlsym(handle, "Steam_NotifyMissingInterface"));
    *out = lib;
    return true;
}

void Configure(const Config& config) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    s.config = config;
    // Cambiar de backend obliga a reconectar (sobre todo entre pruebas con tablas inyectadas).
    if (s.client) ShutdownLocked(s);
    if (s.library_loaded && s.library.dl_handle == nullptr) s.library_loaded = false;
    if (config.injected_library) s.library_loaded = false;
}

Status GetStatus() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    return s.status;
}


// --- Las 12 exportaciones -----------------------------------------------------------------------

// 0x13b408fa0 -> núcleo 0x13b406dc0. Sin conteo de referencias: si ya hay cliente devuelve OK.
InitResult SteamInternal_SteamAPI_Init(const char* versions, SteamErrMsg* out_error) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    std::string error;  // buffer de 1024 en cero (0x13b408fc5); se copia al salir (0x13b409014)
    auto finish = [&](InitResult result) {
        SetError(out_error, error);
        return result;
    };
    if (s.client) return finish(InitResult::OK);  // 0x13b406dcb

    // DESVIACIÓN (Mac): el cliente de Windows lee SteamAppId o steam_appid.txt del directorio
    // actual del proceso; aquí steam_appid.txt vive en app_dir del guest, así que se publica en
    // el entorno antes de conectar para que steamclient.dylib lo vea. El AppID que vale es el que
    // devuelve el cliente (ISteamUtils::GetAppID), igual que el original.
    if (const auto hinted = ResolveAppId(s.config.app_dir)) SetEnvIfUnset("SteamAppId", std::to_string(*hinted));

    // 1. Módulo + CreateInterface("SteamClient021") (0x13b406e17). Cualquier fallo aquí: 1.
    const std::string path = s.config.injected_library ? "<inyectado>" : ResolveClientPath(s.config);
    if (s.config.injected_library) {
        s.library = *s.config.injected_library;
        s.library_loaded = true;
    } else if (!s.library_loaded) {
        if (!LoadSteamClient(path, &s.library, &error)) return finish(InitResult::FailedGeneric);
        s.library_loaded = true;
    }
    s.status.steamclient_path = path;
    s.module_loaded = true;
    ++s.context_counter;  // 0x13b4068d8..0x13b4068e2: cada carga del módulo abre generación
    s.client = s.library.create_interface(kClientVersion, nullptr);
    if (!s.client) {
        error = std::string("No ") + kClientVersion;  // 0x13b4068f6 "No %s"
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    s.status.client_interface = kClientVersion;

    // 2. Pipe y usuario global (0x13b406eae..0x13b406edb).
    s.status.pipe = VCall<HSteamPipe>(s.client, kClientCreateSteamPipe);
    s.status.user = VCall<HSteamUser>(s.client, kClientConnectToGlobalUser, s.status.pipe);
    if (!s.status.pipe) {  // 0x13b4073b0
        error = "Cannot create IPC pipe to Steam client process.  Steam is probably not running.";
        ShutdownLocked(s);
        return finish(InitResult::NoSteamClient);
    }
    if (!s.status.user) {  // 0x13b40736b: libera el pipe y devuelve 1
        error = "ConnectToGlobalUser failed.";
        VCall<bool>(s.client, kClientBReleaseSteamPipe, s.status.pipe);
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    const HSteamPipe pipe = s.status.pipe;
    const HSteamUser user = s.status.user;
    auto missing = [&](const char* version) {  // "No %s" + Steam_NotifyMissingInterface, 3
        error = std::string("No ") + version;
        if (s.library.notify_missing_interface) s.library.notify_missing_interface(pipe, version);
        ShutdownLocked(s);
        return finish(InitResult::VersionMismatch);
    };

    // 3. Interfaces que exige el juego: solo si el cliente exporta Steam_IsKnownInterface
    //    (0x13b406ef4..0x13b406f45). El steamclient.dylib arm64 no lo exporta.
    if (versions && s.library.is_known_interface) {
        for (const char* v = versions; *v; v += std::strlen(v) + 1) {
            if (!s.library.is_known_interface(v)) return missing(v);
        }
    }

    // 4. ISteamUtils010 con usuario 0 (0x13b406f77) e ISteamUser023 (0x13b407014). El original
    //    pasa (pipe, user) a GetISteamUser: edx=[0x13b449830], r8d=[0x13b449834]. Se replica.
    void* utils = VCall<void*>(s.client, kClientGetISteamGenericInterface, HSteamUser{0}, pipe, kUtilsVersion);
    if (!utils) return missing(kUtilsVersion);
    s.user_iface = VCall<void*>(s.client, kClientGetISteamUser, static_cast<HSteamUser>(pipe),
                                static_cast<HSteamPipe>(user), kUserVersion);
    if (!s.user_iface) return missing(kUserVersion);

    // 5. AppID del cliente (0x13b407091); 0 -> texto de 0x13b42ce20 y resultado 1.
    const AppId_t app_id = VCall<AppId_t>(utils, kUtilsGetAppID);
    if (app_id == 0) {
        error = "No appID found.  Either launch the game from Steam, or put the file steam_appid.txt "
                "containing the correct appID in your game folder.";
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    s.status.app_id = app_id;
    const std::string app_text = std::to_string(app_id);
    SetEnvIfUnset("SteamAppId", app_text);  // 0x13b407116 "%u"
    const char* game_id = std::getenv("SteamGameId");
    if (!game_id || !*game_id) {  // 0x13b407157 "%llu": SteamGameId y SteamOverlayGameId
        setenv("SteamGameId", app_text.c_str(), 1);
        setenv("SteamOverlayGameId", app_text.c_str(), 1);
    }
    SetEnvIfUnset("SteamOverlayGameId", app_text);  // 0x13b4071c8
    // PENDIENTE (no se reimplementa): SetBreakpadAppID, carga de gameoverlayrenderer64.dll,
    // client->vtable[32](0x13b403ce0) (0x13b407345) y fcn 0x13b407930 con el SteamID.

    // 6. DESVIACIÓN deliberada de steam-bridge (no está en el original, que no consulta sesión
    //    ni propiedad en Init): se exige sesión iniciada y que la cuenta posea el AppID.
    s.status.steam_id = VCall<uint64_t>(s.user_iface, kUserGetSteamID);
    s.status.logged_on = VCall<bool>(s.user_iface, kUserBLoggedOn);
    if (!s.status.logged_on || s.status.steam_id == 0) {
        error = "Steam está abierto pero no hay una sesión iniciada";
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    s.apps_iface = VCall<void*>(s.client, kClientGetISteamApps, user, pipe, kAppsVersion);
    s.status.owns_app = s.apps_iface && VCall<bool>(s.apps_iface, kAppsBIsSubscribedApp, app_id);
    if (!s.status.owns_app) {
        error = "La cuenta de Steam con sesión iniciada no posee el AppID " + app_text;
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }

    s.status.initialized = true;
    return finish(InitResult::OK);
}

// 0x13b408360.
bool SteamAPI_RestartAppIfNecessary(AppId_t own_app_id) {
    if (own_app_id == 0) return false;  // 0x13b408390
    State& s = S();
    std::function<bool(const std::string&)> launcher;
    std::string args;
    {
        std::lock_guard<std::recursive_mutex> lock(s.mutex);
        // SteamAppId (1..31 chars, atoi != 0) o steam_appid.txt con atoi != 0: sigue (false).
        // DESVIACIÓN (Mac): steam_appid.txt se busca en app_dir, no en el directorio actual.
        if (const char* env = std::getenv("SteamAppId")) {
            const size_t len = std::strlen(env);
            if (len >= 1 && len <= 31 && std::atoi(env) != 0) return false;  // 0x13b4083b0
        }
        const std::string file = (s.config.app_dir.empty() ? std::string(".") : s.config.app_dir) + "/steam_appid.txt";
        if (FILE* f = std::fopen(file.c_str(), "rb")) {  // 0x13b4083da
            char line[256] = {};
            const bool got = std::fgets(line, sizeof(line), f) != nullptr;
            std::fclose(f);
            if (got && std::atoi(line) != 0) return false;
        }
        launcher = s.config.url_launcher ? s.config.url_launcher : DefaultUrlLauncher;
        args = s.config.command_line_args;
    }
    // URL de 0x13b408473 / 0x13b408484: "steam://run/%u" sin argumentos; con argumentos,
    // "steam://run/%u//" + argumentos con %XX salvo [A-Za-z0-9._-] (máscara 0x43ffffff01ffb).
    std::string url = "steam://run/" + std::to_string(own_app_id);
    if (!args.empty()) {
        static const char kHex[] = "0123456789ABCDEF";
        url += "//";
        for (unsigned char c : args) {
            if (std::isalnum(c) || c == '-' || c == '.' || c == '_') {
                url += static_cast<char>(c);
            } else {
                url += '%';
                url += kHex[c >> 4];
                url += kHex[c & 0xF];
            }
        }
    }
    // DESVIACIÓN (Mac): el original hace ShellExecuteW(steam.exe | "open", url) y devuelve si
    // ShellExecute tuvo éxito (> 32, 0x13b40880e); aquí se abre la URL con /usr/bin/open.
    return launcher(url);
}

// 0x13b408ec0: GetProcAddress(módulo, "CreateInterface") y salto con (version, NULL). No exige
// Init ni distingue versiones: cualquier nombre va directo al cliente mientras el módulo esté.
void* SteamInternal_CreateInterface(const char* version) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    if (!s.module_loaded || !s.library.create_interface) return nullptr;
    return s.library.create_interface(version, nullptr);
}

// 0x13b408f10.
void* SteamInternal_FindOrCreateUserInterface(HSteamUser user, const char* version) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    if (!version) return nullptr;  // 0x13b408f1e
    if (!s.client || !s.status.pipe) {  // 0x13b408f2a / 0x13b408f36
        char text[1024];
        std::snprintf(text, sizeof(text),
                      "[S_API FAIL] Tried to access Steam interface %s before SteamAPI_Init succeeded.\n", version);
        DebugLog(text);
        return nullptr;
    }
    // El usuario pasa tal cual (sin validar), con el pipe global (0x13b408f2f..0x13b408f49).
    void* iface = VCall<void*>(s.client, kClientGetISteamGenericInterface, user, s.status.pipe, version);
    if (!iface && s.library.notify_missing_interface) {  // 0x13b408f5d -> 0x13b407760
        s.library.notify_missing_interface(s.status.pipe, version);
    }
    return iface;
}

// 0x13b408e40: struct {fn, counter, ctx}. Lectura sin lock; si el contador difiere, lock,
// re-chequeo, fn(&ctx) con el lock tomado y counter = global. Devuelve &ctx (data + 0x10).
void* SteamInternal_ContextInit(void* context_init_data) {
    struct ContextInitData {
        void (*fn)(void* ctx);
        uintptr_t counter;
    };
    static_assert(sizeof(ContextInitData) == 0x10, "ctx empieza en +0x10 (0x13b408e78)");
    if (!context_init_data) return nullptr;  // el original no lo valida; evita desreferenciar NULL
    auto* data = static_cast<ContextInitData*>(context_init_data);
    void* ctx = static_cast<char*>(context_init_data) + sizeof(ContextInitData);
    State& s = S();
    if (__atomic_load_n(&data->counter, __ATOMIC_ACQUIRE) == __atomic_load_n(&s.context_counter, __ATOMIC_ACQUIRE)) {
        return ctx;  // 0x13b408e5c
    }
    std::lock_guard<std::recursive_mutex> lock(s.mutex);  // EnterCriticalSection 0x13b408e65
    if (data->counter != s.context_counter) {
        data->fn(ctx);  // call [rdi] con rcx = rdi+0x10 (0x13b408e7c)
        __atomic_store_n(&data->counter, s.context_counter, __ATOMIC_RELEASE);
    }
    return ctx;
}

namespace {

// Despacho de un mensaje (0x13b404240): recorre equal_range(id) con un cursor vivo que
// UnregisterCallback adelanta si borra el nodo actual, y solo llama a los CCallback cuyo bit
// "game server" coincide con el despacho de cliente (0). Requiere el lock; lo suelta al llamar.
void DispatchMessage(State& s, std::unique_lock<std::recursive_mutex>& lock, const CallbackMsg& msg) {
    s.dispatch_cursor = s.callbacks.lower_bound(msg.callback_id);
    while (s.dispatch_cursor != s.callbacks.end() && s.dispatch_cursor->first == msg.callback_id) {
        CallbackTarget* t = s.dispatch_cursor->second;
        ++s.dispatch_cursor;  // 0x13b4042d7 avanza antes de llamar
        if ((t->flags & kCallbackFlagGameServer) != 0) continue;  // 0x13b4042e0..0x13b4042eb
        lock.unlock();
        if (t->run) t->run(t->key, msg.param);  // vtable[1] (0x13b4042ff)
        lock.lock();
    }
    s.dispatch_cursor = s.callbacks.end();
}

// SteamAPICallCompleted_t (0x13b4044d0). Para cada CCallResult con ese handle: tamaño y id del
// propio objeto (vtable[2] y +0x0C), una sola lectura de Steam_GetAPICallResult con el tamaño
// del primero, Run(buf, bFailed, call) y se borra. El valor de retorno de GetAPICallResult se
// descarta: io_failure es solo bFailed.
void OnCallCompleted(void*, void* param) {
    State& s = S();
    std::unique_lock<std::recursive_mutex> lock(s.mutex);
    SteamAPICallCompleted done{};
    std::memcpy(&done, param, sizeof(done));
    std::vector<uint8_t> buffer;
    bool have_buffer = false;
    bool failed = false;
    for (;;) {
        auto range = s.call_results.equal_range(done.async_call);
        if (range.first == range.second) break;
        CallbackTarget* t = range.first->second;
        s.call_results.erase(range.first);
        if (!have_buffer) {
            const int32_t size = t->get_size ? t->get_size(t->key) : 0;
            buffer.assign(static_cast<size_t>(std::max(size, 1)), 0);
            s.library.get_api_call_result(s.dispatch_pipe, done.async_call, buffer.data(), size, t->callback_id,
                                          &failed);
            have_buffer = true;
        }
        lock.unlock();
        if (t->run_result) t->run_result(t->key, buffer.data(), failed, done.async_call);  // vtable[0]
        lock.lock();
    }
}

void DispatchPipe(State& s, HSteamPipe pipe) {  // 0x13b4046a0
    std::unique_lock<std::recursive_mutex> lock(s.mutex);
    if (s.dispatching || !s.library.get_callback || !s.library.free_last_callback) return;  // [0x13b4492d1]
    s.dispatching = true;
    s.dispatch_pipe = pipe;
    const ClientLibrary lib = s.library;
    CallbackMsg msg{};
    while (lib.get_callback(pipe, &msg)) {
        DispatchMessage(s, lock, msg);
        if (msg.param && msg.param_size > 0) std::memset(msg.param, 0, static_cast<size_t>(msg.param_size));  // 0x13b4047fe
        lib.free_last_callback(pipe);
    }
    s.dispatch_pipe = 0;
    s.dispatching = false;
}

}  // namespace

// 0x13b4088d0.
void SteamAPI_RunCallbacks() {
    State& s = S();
    HSteamPipe pipe = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(s.mutex);
        pipe = s.status.pipe;
    }
    if (!pipe) return;  // 0x13b4088d6
    // Reentrada (desde un callback u otro hilo): no despacha; marca otra vuelta y el que ya está
    // despachando repite (lock xadd en 0x13b4088fc / 0x13b408968).
    do {
        s.run_again = false;
        if (s.run_depth.fetch_add(1) == 0) {
            // PENDIENTE: fcn 0x13b407820 bombea antes ISteamUtils010::RunFrame (vtable[14]),
            // ISteamInput006::RunFrame(false) (vtable[3]) e ISteamController008::RunFrame
            // (vtable[2]); no se reimplementa hasta verificarlo contra el cliente arm64.
            DispatchPipe(s, pipe);
        } else {
            s.run_again = true;
        }
    } while (s.run_depth.fetch_sub(1) == 1 && s.run_again && [&] {
        std::lock_guard<std::recursive_mutex> lock(s.mutex);
        pipe = s.status.pipe;
        return pipe != 0;
    }());
}

// 0x13b408300 -> 0x13b403f40: bit0 de flags, m_iCallback y multimap<id, CCallbackBase*>
// (inserción al final de las claves iguales). Se permiten duplicados.
void SteamAPI_RegisterCallback(CallbackTarget* target, int32_t callback_id) {
    if (!target) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    target->flags |= kCallbackFlagRegistered;  // or byte [rdi+8], 1
    target->callback_id = callback_id;         // mov [rdi+0xc], ebx
    s.callbacks.emplace(callback_id, target);
}

// 0x13b408bb0 -> 0x13b404100: solo si el bit0 está prendido; lo apaga y borra UNA entrada
// (la primera de equal_range(m_iCallback) que apunte a este objeto). Si el cursor de despacho
// está en ese nodo, lo adelanta (0x13b404204).
void SteamAPI_UnregisterCallback(CallbackTarget* target) {
    if (!target) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    if ((target->flags & kCallbackFlagRegistered) == 0) return;
    target->flags &= static_cast<uint8_t>(~kCallbackFlagRegistered);
    auto range = s.callbacks.equal_range(target->callback_id);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second != target) continue;
        if (s.dispatching && s.dispatch_cursor == it) ++s.dispatch_cursor;
        s.callbacks.erase(it);
        return;
    }
}

// 0x13b4082d0 -> 0x13b403e00: la primera vez registra el handler interno de 703 como un
// CCallback más; luego multimap<SteamAPICall_t, CCallbackBase*>. El original no rechaza el
// handle 0 (k_uAPICallInvalid): simplemente nunca completa.
void SteamAPI_RegisterCallResult(CallbackTarget* target, SteamAPICall_t call) {
    if (!target) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    if ((g_call_completed.flags & kCallbackFlagRegistered) == 0) {
        SteamAPI_RegisterCallback(&g_call_completed, kSteamAPICallCompletedId);
    }
    s.call_results.emplace(call, target);
}

// 0x13b408ba0 -> 0x13b404850: borra TODAS las entradas (call, target).
void SteamAPI_UnregisterCallResult(CallbackTarget* target, SteamAPICall_t call) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    auto range = s.call_results.equal_range(call);
    for (auto it = range.first; it != range.second;) {
        it = it->second == target ? s.call_results.erase(it) : std::next(it);
    }
}

// 0x13b407b00: mov eax, [0x13b449834]; ret. Sin chequeos.
HSteamUser SteamAPI_GetHSteamUser() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    return s.status.user;
}

// 0x13b408a90: sin conteo de referencias ni chequeo de "inicializado". Los registros de
// callbacks y call results sobreviven (el original no los toca).
void SteamAPI_Shutdown() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    ShutdownLocked(s);
}

}  // namespace macky::steam_bridge
