// steam_bridge: host implementation of steam_api64.dll on top of the real steamclient.dylib.
// See include/macky/steam_bridge/steam_bridge.hpp for context and rules.
//
// Source of each behavior (authority order from AGENTS.md):
//   - List of 12 exports: `rabin2 -ij AoMRT_s.exe` (aomretold-mac/docs/analisis.md §6).
//   - steamclient.dylib exports (arm64): `nm -gU` on this machine, 2026-11-30.
//   - Vtable indices, interface versions, error codes and texts, and the semantics of the
//     12 exports: disassembly (r2, read-only) of the steam_api64.dll shipped with AoMRT,
//     image base 0x13b400000. Each behavior carries its VA in the comment.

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

// ISteamClient021 vtable indices, read from the disassembly of AoMRT's steam_api64.dll
// (VA with base 0x13b400000; MSVC and the arm64 client's Itanium ABI agree because these
// interfaces have no virtual destructors or overloads at the indices used).
constexpr int kClientCreateSteamPipe = 0;               // call [rax]        0x13b406eae
constexpr int kClientBReleaseSteamPipe = 1;             // call [rax+0x08]   0x13b408aea
constexpr int kClientConnectToGlobalUser = 2;           // call [r8+0x10]    0x13b406ec2
constexpr int kClientReleaseUser = 4;                   // call [rax+0x20]   0x13b408acd
constexpr int kClientGetISteamUser = 5;                 // call [rax+0x28]   0x13b407024
constexpr int kClientGetISteamGenericInterface = 12;    // call [rax+0x60]   0x13b406f7c, 0x13b408f49
constexpr int kClientGetISteamApps = 15;                // not used by the original (see DEVIATION)
constexpr int kClientBShutdownIfAllPipesClosed = 23;    // call [rax+0xb8]   0x13b408b26
// ISteamUtils010
constexpr int kUtilsGetAppID = 9;                       // call [rax+0x48]   0x13b407091
// ISteamUser023
constexpr int kUserBLoggedOn = 1;
constexpr int kUserGetSteamID = 2;                      // call [rax+0x10]   0x13b407359
// ISteamApps008
constexpr int kAppsBIsSubscribedApp = 6;

// Only version the original asks for: lea r9, "SteamClient021" at 0x13b406deb.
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
    // Mirror of the original's globals: [0x13b449820] client, [0x13b449828] module,
    // [0x13b449830] pipe, [0x13b449834] user, [0x13b449838] ContextInit counter.
    void* client = nullptr;
    bool module_loaded = false;
    void* user_iface = nullptr;
    void* apps_iface = nullptr;
    Status status;
    uintptr_t context_counter = 0;
    CallbackMap callbacks;
    CallbackMap::iterator dispatch_cursor;  // [r14+0x10]: live iterator during dispatch
    bool dispatching = false;
    HSteamPipe dispatch_pipe = 0;           // [r14+0x1c]
    CallResultMap call_results;
    // RunCallbacks: atomic counter [0x13b4498e0] and "another round" flag [0x13b4498e4].
    std::atomic<int32_t> run_depth{0};
    std::atomic<bool> run_again{false};
};

State& S() {
    static State* state = new State();  // never destroyed: may be used from the game's atexit
    return *state;
}

// Internal SteamAPICallCompleted_t (703) handler that the original registers as one more
// CCallback the first time RegisterCallResult is called (0x13b403e2e..0x13b403e46).
void OnCallCompleted(void* key, void* param);
CallbackTarget g_call_completed{nullptr, OnCallCompleted, nullptr, nullptr, 0, 0};

void SetError(SteamErrMsg* out, const std::string& text) {
    if (!out) return;
    std::snprintf(*out, sizeof(SteamErrMsg), "%s", text.c_str());
}

void DebugLog(const std::string& text) {  // the original's OutputDebugStringA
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

// Body of SteamAPI_Shutdown (0x13b408a90). Requires the mutex held.
void ShutdownLocked(State& s) {
    if (s.client && s.status.pipe && s.status.user) {
        VCall<bool>(s.client, kClientReleaseUser, s.status.pipe, s.status.user);
    }
    s.status.user = 0;
    if (s.client && s.status.pipe) VCall<bool>(s.client, kClientBReleaseSteamPipe, s.status.pipe);
    s.status.pipe = 0;
    // PENDING: the original also releases a second pipe [0x13b449848] that Init creates only if
    // it has not yet resolved Steam_ReleaseThreadLocalMemory (0x13b406f47); not created here.
    if (s.client) VCall<bool>(s.client, kClientBShutdownIfAllPipesClosed);
    s.client = nullptr;
    s.user_iface = nullptr;
    s.apps_iface = nullptr;
    if (s.module_loaded) {
        // DEVIATION (Mac): the original does FreeLibrary(steamclient) here; dlclose of
        // steamclient.dylib with live client threads is not safe, so it stays loaded.
        // The counter is still incremented, as in 0x13b408b82..0x13b408b8c.
        ++s.context_counter;
        s.module_loaded = false;
    }
    const std::string path = s.status.steamclient_path;
    s.status = Status{};
    s.status.steamclient_path = path;
}

}  // namespace

// --- Utilities --------------------------------------------------------------------------------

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
        std::memcpy(&cpu_be, entry.data(), sizeof(cpu_be));  // cputype is the first field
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
    if (archs.empty()) return fail("steamclient.dylib not found at " + path + " (is Steam for macOS installed?)");
    if (std::find(archs.begin(), archs.end(), "arm64") == archs.end()) {
        return fail("steamclient.dylib has no arm64 slice (only " + archs.front() +
                    "); it cannot load under Rosetta: a universal Steam client is needed");
    }
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return fail(std::string("dlopen of steamclient.dylib failed: ") + dlerror());

    ClientLibrary lib;
    lib.dl_handle = handle;
    lib.create_interface = reinterpret_cast<decltype(lib.create_interface)>(dlsym(handle, "CreateInterface"));
    lib.get_callback = reinterpret_cast<decltype(lib.get_callback)>(dlsym(handle, "Steam_BGetCallback"));
    lib.free_last_callback = reinterpret_cast<decltype(lib.free_last_callback)>(dlsym(handle, "Steam_FreeLastCallback"));
    lib.get_api_call_result = reinterpret_cast<decltype(lib.get_api_call_result)>(dlsym(handle, "Steam_GetAPICallResult"));
    if (!lib.create_interface || !lib.get_callback || !lib.free_last_callback || !lib.get_api_call_result) {
        dlclose(handle);
        return fail("steamclient.dylib does not export CreateInterface / Steam_BGetCallback / "
                    "Steam_FreeLastCallback / Steam_GetAPICallResult");
    }
    // Optional (the original carries on if GetProcAddress returns NULL).
    lib.is_known_interface = reinterpret_cast<decltype(lib.is_known_interface)>(dlsym(handle, "Steam_IsKnownInterface"));
    lib.notify_missing_interface =
        reinterpret_cast<decltype(lib.notify_missing_interface)>(dlsym(handle, "Steam_NotifyMissingInterface"));
    *out = lib;
    return true;
}

std::optional<std::vector<AppId_t>> OwnedApps(const std::vector<AppId_t>& ids, const Config& config) {
    ClientLibrary library;
    std::string error;
    if (config.injected_library) library = *config.injected_library;
    else if (!LoadSteamClient(ResolveClientPath(config), &library, &error)) return std::nullopt;
    void* client = library.create_interface(kClientVersion, nullptr);
    const auto pipe = client ? VCall<HSteamPipe>(client, kClientCreateSteamPipe) : HSteamPipe{0};
    if (!pipe) return std::nullopt;
    std::optional<std::vector<AppId_t>> owned;
    if (const auto user = VCall<HSteamUser>(client, kClientConnectToGlobalUser, pipe)) {
        if (void* apps = VCall<void*>(client, kClientGetISteamApps, user, pipe, kAppsVersion)) {
            owned.emplace();
            for (const AppId_t id : ids)
                if (VCall<bool>(apps, kAppsBIsSubscribedApp, id)) owned->push_back(id);
        }
        VCall<void>(client, kClientReleaseUser, pipe, user);
    }
    VCall<bool>(client, kClientBReleaseSteamPipe, pipe);
    return owned;
}

void Configure(const Config& config) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    s.config = config;
    // Switching backend forces a reconnect (especially between tests with injected tables).
    if (s.client) ShutdownLocked(s);
    if (s.library_loaded && s.library.dl_handle == nullptr) s.library_loaded = false;
    if (config.injected_library) s.library_loaded = false;
}

Status GetStatus() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    return s.status;
}


// --- The 12 exports -----------------------------------------------------------------------------

// 0x13b408fa0 -> core 0x13b406dc0. No reference counting: if there is already a client, returns OK.
InitResult SteamInternal_SteamAPI_Init(const char* versions, SteamErrMsg* out_error) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    std::string error;  // 1024-byte zeroed buffer (0x13b408fc5); copied out on exit (0x13b409014)
    auto finish = [&](InitResult result) {
        SetError(out_error, error);
        return result;
    };
    if (s.client) return finish(InitResult::OK);  // 0x13b406dcb

    // DEVIATION (Mac): the Windows client reads SteamAppId or steam_appid.txt from the process's
    // current directory; here steam_appid.txt lives in the guest's app_dir, so it is published in
    // the environment before connecting so steamclient.dylib sees it. The AppID that counts is the
    // one the client returns (ISteamUtils::GetAppID), same as the original.
    if (const auto hinted = ResolveAppId(s.config.app_dir)) SetEnvIfUnset("SteamAppId", std::to_string(*hinted));

    // 1. Module + CreateInterface("SteamClient021") (0x13b406e17). Any failure here: 1.
    const std::string path = s.config.injected_library ? "<injected>" : ResolveClientPath(s.config);
    if (s.config.injected_library) {
        s.library = *s.config.injected_library;
        s.library_loaded = true;
    } else if (!s.library_loaded) {
        if (!LoadSteamClient(path, &s.library, &error)) return finish(InitResult::FailedGeneric);
        s.library_loaded = true;
    }
    s.status.steamclient_path = path;
    s.module_loaded = true;
    ++s.context_counter;  // 0x13b4068d8..0x13b4068e2: each module load opens a generation
    s.client = s.library.create_interface(kClientVersion, nullptr);
    if (!s.client) {
        error = std::string("No ") + kClientVersion;  // 0x13b4068f6 "No %s"
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    s.status.client_interface = kClientVersion;

    // 2. Pipe and global user (0x13b406eae..0x13b406edb).
    s.status.pipe = VCall<HSteamPipe>(s.client, kClientCreateSteamPipe);
    s.status.user = VCall<HSteamUser>(s.client, kClientConnectToGlobalUser, s.status.pipe);
    if (!s.status.pipe) {  // 0x13b4073b0
        error = "Cannot create IPC pipe to Steam client process.  Steam is probably not running.";
        ShutdownLocked(s);
        return finish(InitResult::NoSteamClient);
    }
    if (!s.status.user) {  // 0x13b40736b: releases the pipe and returns 1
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

    // 3. Interfaces the game requires: only if the client exports Steam_IsKnownInterface
    //    (0x13b406ef4..0x13b406f45). The arm64 steamclient.dylib does not export it.
    if (versions && s.library.is_known_interface) {
        for (const char* v = versions; *v; v += std::strlen(v) + 1) {
            if (!s.library.is_known_interface(v)) return missing(v);
        }
    }

    // 4. ISteamUtils010 with user 0 (0x13b406f77) and ISteamUser023 (0x13b407014). The original
    //    passes (pipe, user) to GetISteamUser: edx=[0x13b449830], r8d=[0x13b449834]. Replicated.
    void* utils = VCall<void*>(s.client, kClientGetISteamGenericInterface, HSteamUser{0}, pipe, kUtilsVersion);
    if (!utils) return missing(kUtilsVersion);
    s.user_iface = VCall<void*>(s.client, kClientGetISteamUser, static_cast<HSteamUser>(pipe),
                                static_cast<HSteamPipe>(user), kUserVersion);
    if (!s.user_iface) return missing(kUserVersion);

    // 5. Client AppID (0x13b407091); 0 -> text at 0x13b42ce20 and result 1.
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
    if (!game_id || !*game_id) {  // 0x13b407157 "%llu": SteamGameId and SteamOverlayGameId
        setenv("SteamGameId", app_text.c_str(), 1);
        setenv("SteamOverlayGameId", app_text.c_str(), 1);
    }
    SetEnvIfUnset("SteamOverlayGameId", app_text);  // 0x13b4071c8
    // PENDING (not reimplemented): SetBreakpadAppID, loading gameoverlayrenderer64.dll,
    // client->vtable[32](0x13b403ce0) (0x13b407345) and fcn 0x13b407930 with the SteamID.

    // 6. Deliberate steam-bridge DEVIATION (not in the original, which checks neither session
    //    nor ownership in Init): a signed-in session and ownership of the AppID are required.
    s.status.steam_id = VCall<uint64_t>(s.user_iface, kUserGetSteamID);
    s.status.logged_on = VCall<bool>(s.user_iface, kUserBLoggedOn);
    if (!s.status.logged_on || s.status.steam_id == 0) {
        error = "Steam is running but no user is signed in";
        ShutdownLocked(s);
        return finish(InitResult::FailedGeneric);
    }
    s.apps_iface = VCall<void*>(s.client, kClientGetISteamApps, user, pipe, kAppsVersion);
    s.status.owns_app = s.apps_iface && VCall<bool>(s.apps_iface, kAppsBIsSubscribedApp, app_id);
    if (!s.status.owns_app) {
        error = "The signed-in Steam account does not own AppID " + app_text;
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
        // SteamAppId (1..31 chars, atoi != 0) or steam_appid.txt with atoi != 0: carry on (false).
        // DEVIATION (Mac): steam_appid.txt is looked up in app_dir, not the current directory.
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
    // URL from 0x13b408473 / 0x13b408484: "steam://run/%u" without arguments; with arguments,
    // "steam://run/%u//" + arguments with %XX except [A-Za-z0-9._-] (mask 0x43ffffff01ffb).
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
    // DEVIATION (Mac): the original does ShellExecuteW(steam.exe | "open", url) and returns whether
    // ShellExecute succeeded (> 32, 0x13b40880e); here the URL is opened with /usr/bin/open.
    return launcher(url);
}

// 0x13b408ec0: GetProcAddress(module, "CreateInterface") and jump with (version, NULL). Requires
// neither Init nor a known version: any name goes straight to the client while the module is loaded.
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
    // The user is passed as is (unvalidated), with the global pipe (0x13b408f2f..0x13b408f49).
    void* iface = VCall<void*>(s.client, kClientGetISteamGenericInterface, user, s.status.pipe, version);
    if (!iface && s.library.notify_missing_interface) {  // 0x13b408f5d -> 0x13b407760
        s.library.notify_missing_interface(s.status.pipe, version);
    }
    return iface;
}

// 0x13b408e40: struct {fn, counter, ctx}. Lock-free read; if the counter differs, lock,
// re-check, fn(&ctx) with the lock held and counter = global. Returns &ctx (data + 0x10).
void* SteamInternal_ContextInit(void* context_init_data) {
    struct ContextInitData {
        void (*fn)(void* ctx);
        uintptr_t counter;
    };
    static_assert(sizeof(ContextInitData) == 0x10, "ctx starts at +0x10 (0x13b408e78)");
    if (!context_init_data) return nullptr;  // the original does not check it; avoids dereferencing NULL
    auto* data = static_cast<ContextInitData*>(context_init_data);
    void* ctx = static_cast<char*>(context_init_data) + sizeof(ContextInitData);
    State& s = S();
    if (__atomic_load_n(&data->counter, __ATOMIC_ACQUIRE) == __atomic_load_n(&s.context_counter, __ATOMIC_ACQUIRE)) {
        return ctx;  // 0x13b408e5c
    }
    std::lock_guard<std::recursive_mutex> lock(s.mutex);  // EnterCriticalSection 0x13b408e65
    if (data->counter != s.context_counter) {
        data->fn(ctx);  // call [rdi] with rcx = rdi+0x10 (0x13b408e7c)
        __atomic_store_n(&data->counter, s.context_counter, __ATOMIC_RELEASE);
    }
    return ctx;
}

namespace {

// Dispatch of one message (0x13b404240): walks equal_range(id) with a live cursor that
// UnregisterCallback advances if it erases the current node, and only calls the CCallbacks whose
// "game server" bit matches client dispatch (0). Requires the lock; releases it while calling.
void DispatchMessage(State& s, std::unique_lock<std::recursive_mutex>& lock, const CallbackMsg& msg) {
    s.dispatch_cursor = s.callbacks.lower_bound(msg.callback_id);
    while (s.dispatch_cursor != s.callbacks.end() && s.dispatch_cursor->first == msg.callback_id) {
        CallbackTarget* t = s.dispatch_cursor->second;
        ++s.dispatch_cursor;  // 0x13b4042d7 advances before calling
        if ((t->flags & kCallbackFlagGameServer) != 0) continue;  // 0x13b4042e0..0x13b4042eb
        lock.unlock();
        if (t->run) t->run(t->key, msg.param);  // vtable[1] (0x13b4042ff)
        lock.lock();
    }
    s.dispatch_cursor = s.callbacks.end();
}

// SteamAPICallCompleted_t (0x13b4044d0). For each CCallResult with that handle: the object's own
// size and id (vtable[2] and +0x0C), a single Steam_GetAPICallResult read with the first one's
// size, Run(buf, bFailed, call), then it is erased. GetAPICallResult's return value is
// discarded: io_failure is just bFailed.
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
    // Reentry (from a callback or another thread): does not dispatch; flags another round and the
    // one already dispatching repeats (lock xadd at 0x13b4088fc / 0x13b408968).
    do {
        s.run_again = false;
        if (s.run_depth.fetch_add(1) == 0) {
            // PENDING: fcn 0x13b407820 first pumps ISteamUtils010::RunFrame (vtable[14]),
            // ISteamInput006::RunFrame(false) (vtable[3]) and ISteamController008::RunFrame
            // (vtable[2]); not reimplemented until verified against the arm64 client.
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

// 0x13b408300 -> 0x13b403f40: flags bit0, m_iCallback and multimap<id, CCallbackBase*>
// (inserted after equal keys). Duplicates are allowed.
void SteamAPI_RegisterCallback(CallbackTarget* target, int32_t callback_id) {
    if (!target) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    target->flags |= kCallbackFlagRegistered;  // or byte [rdi+8], 1
    target->callback_id = callback_id;         // mov [rdi+0xc], ebx
    s.callbacks.emplace(callback_id, target);
}

// 0x13b408bb0 -> 0x13b404100: only if bit0 is set; clears it and erases ONE entry
// (the first in equal_range(m_iCallback) pointing to this object). If the dispatch cursor
// is on that node, advances it (0x13b404204).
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

// 0x13b4082d0 -> 0x13b403e00: the first time it registers the internal 703 handler as one more
// CCallback; then multimap<SteamAPICall_t, CCallbackBase*>. The original does not reject
// handle 0 (k_uAPICallInvalid): it simply never completes.
void SteamAPI_RegisterCallResult(CallbackTarget* target, SteamAPICall_t call) {
    if (!target) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    if ((g_call_completed.flags & kCallbackFlagRegistered) == 0) {
        SteamAPI_RegisterCallback(&g_call_completed, kSteamAPICallCompletedId);
    }
    s.call_results.emplace(call, target);
}

// 0x13b408ba0 -> 0x13b404850: erases ALL entries (call, target).
void SteamAPI_UnregisterCallResult(CallbackTarget* target, SteamAPICall_t call) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    auto range = s.call_results.equal_range(call);
    for (auto it = range.first; it != range.second;) {
        it = it->second == target ? s.call_results.erase(it) : std::next(it);
    }
}

// 0x13b407b00: mov eax, [0x13b449834]; ret. No checks.
HSteamUser SteamAPI_GetHSteamUser() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    return s.status.user;
}

// 0x13b408a90: no reference counting or "initialized" check. Callback and call result
// registrations survive (the original does not touch them).
void SteamAPI_Shutdown() {
    State& s = S();
    std::lock_guard<std::recursive_mutex> lock(s.mutex);
    ShutdownLocked(s);
}

}  // namespace macky::steam_bridge
