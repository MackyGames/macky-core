#pragma once

// steam_bridge: host side (native ARM64) of steam_api64.dll / steam_api.dll.
//
// Covers the 12 functions AoMRT_s.exe imports (aomretold-mac/docs/analisis.md, section 6)
// and resolves them against the REAL Steam client for macOS: dlopen of steamclient.dylib,
// CreateInterface("SteamClient0xx") and the client's own ISteamUser / ISteamApps interfaces.
//
// Architecture verified on this machine (2026-11-30, `lipo -info`):
//   ~/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/steamclient.dylib
//   is universal x86_64 + arm64, and the arm64 slice exports CreateInterface, Steam_BGetCallback,
//   Steam_FreeLastCallback and Steam_GetAPICallResult (`nm -gU`). So neither
//   libsteam_api.dylib nor Rosetta is needed: the ARM64 process loads the client directly.
//
// Non-negotiable rules:
//   - Success is never returned without a real connected client: if there is no arm64
//     steamclient.dylib, Steam is not running, nobody is signed in or the account does not own the
//     AppID, Init fails with an honest message. There is no "offline" mode or faked ownership.
//   - The guest side (Win64 calling convention, MS vtables) is adapted by the x86 executor; this
//     module only exposes the semantics in host C++.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace macky::steam_bridge {

using HSteamPipe = int32_t;
using HSteamUser = int32_t;
using SteamAPICall_t = uint64_t;
using AppId_t = uint32_t;

// Same numeric values as ESteamAPIInitResult from the public SDK (steam_api.h).
enum class InitResult : int32_t {
    OK = 0,
    FailedGeneric = 1,
    NoSteamClient = 2,
    VersionMismatch = 3,
};

// Same as the SDK's SteamErrMsg: text buffer for the failure reason.
using SteamErrMsg = char[1024];

// steamclient's CallbackMsg_t (steam_api_internal.h). The four fields fit the same with
// pack 4 (macOS) as with pack 8; the larger size is reserved.
struct CallbackMsg {
    HSteamUser user;
    int32_t callback_id;
    uint8_t* param;
    int32_t param_size;
    int32_t padding_;
};

// SteamAPICallCompleted_t (k_iSteamUtilsCallbacks + 3 = 703): signals that a SteamAPICall_t finished.
inline constexpr int32_t kSteamAPICallCompletedId = 703;
struct SteamAPICallCompleted {
    SteamAPICall_t async_call;
    int32_t callback_id;
    uint32_t param_size;
};

// Host equivalent of CCallbackBase: `key` is the object's identity (the address of the
// guest's CCallbackBase) and the functions are its virtual methods. Layout verified in
// AoMRT's steam_api64.dll (RVA = VA - 0x13b400000):
//   vtable[0] Run(param, io_failure, call)  -> run_result   (call at 0x13b4045a8)
//   vtable[1] Run(param)                    -> run          (call at 0x13b4042ff)
//   vtable[2] GetCallbackSizeBytes()        -> get_size     (call at 0x13b404559)
//   +0x08 m_nCallbackFlags                  -> flags        (bit0 registered, bit1 game server)
//   +0x0C m_iCallback                       -> callback_id
// In a CCallResult, callback_id and get_size are set by the guest (those of the expected result);
// in a CCallback, SteamAPI_RegisterCallback writes callback_id and sets bit0.
inline constexpr uint8_t kCallbackFlagRegistered = 0x01;
inline constexpr uint8_t kCallbackFlagGameServer = 0x02;
struct CallbackTarget {
    void* key = nullptr;
    void (*run)(void* key, void* param) = nullptr;
    void (*run_result)(void* key, void* param, bool io_failure, SteamAPICall_t call) = nullptr;
    int32_t (*get_size)(void* key) = nullptr;
    uint8_t flags = 0;
    int32_t callback_id = 0;
};

// C exports from the arm64 slice of steamclient.dylib that the bridge uses.
struct ClientLibrary {
    void* (*create_interface)(const char* version, int32_t* return_code) = nullptr;
    bool (*get_callback)(HSteamPipe pipe, CallbackMsg* out) = nullptr;
    void (*free_last_callback)(HSteamPipe pipe) = nullptr;
    bool (*get_api_call_result)(HSteamPipe pipe, SteamAPICall_t call, void* out, int32_t out_size,
                                int32_t callback_expected, bool* failed) = nullptr;
    // Optional: steam_api64.dll looks them up with GetProcAddress and carries on if missing. The arm64
    // slice of steamclient.dylib (nm -gU, 2026-11-30) exports Steam_ReleaseThreadLocalMemory but NOT
    // Steam_IsKnownInterface or Steam_NotifyMissingInterface.
    bool (*is_known_interface)(const char* version) = nullptr;                    // 0x13b406efb
    void (*notify_missing_interface)(HSteamPipe pipe, const char* version) = nullptr;  // 0x13b407780
    void* dl_handle = nullptr;  // nullptr if a test injects the table
};

struct Config {
    // Empty: MACKY_STEAMCLIENT_PATH or DefaultSteamClientPath().
    std::string steamclient_path;
    // Folder where steam_appid.txt is looked up (empty: current directory).
    std::string app_dir;
    // Tests only: already-resolved table instead of dlopen.
    const ClientLibrary* injected_library = nullptr;
    // Opens a steam:// URL (default `/usr/bin/open <url>`). Used by RestartAppIfNecessary.
    std::function<bool(const std::string& url)> url_launcher;
    // Guest command line without the executable name (what steam_api64.dll takes from
    // GetCommandLineW at 0x13b405a20). RestartAppIfNecessary appends it to steam://run/<id>//.
    std::string command_line_args;
};

struct Status {
    bool initialized = false;
    AppId_t app_id = 0;
    bool logged_on = false;
    uint64_t steam_id = 0;
    bool owns_app = false;
    HSteamPipe pipe = 0;
    HSteamUser user = 0;
    std::string client_interface;  // e.g. "SteamClient021"
    std::string steamclient_path;
};

// --- Utilities --------------------------------------------------------------------------------

std::string DefaultSteamClientPath();
// Architectures of a Mach-O (thin or universal): {"x86_64","arm64"}. Empty if not Mach-O.
std::vector<std::string> MachOArchitectures(const std::string& path);
// AppID: SteamAppId variable, then <app_dir>/steam_appid.txt (like steam_api).
std::optional<AppId_t> ResolveAppId(const std::string& app_dir);
// dlopen + dlsym of the client. Fails with a message if the file, the arm64 slice or a symbol is missing.
bool LoadSteamClient(const std::string& path, ClientLibrary* out, std::string* error);

// Which of these apps or DLC the signed-in account owns. Without an AppID, so Steam does not show the player as playing.
// nullopt when Steam cannot answer (closed, still starting, nobody signed in): it is never "owns none".
std::optional<std::vector<AppId_t>> OwnedApps(const std::vector<AppId_t>& ids, const Config& config = {});

void Configure(const Config& config);
Status GetStatus();

// --- The 12 exports of steam_api64.dll ----------------------------------------------------------

// `versions`: list of interfaces the game requires, separated by '\0' and terminated by "\0\0"
// (may be nullptr). Validated with Steam_IsKnownInterface only if the client exports it.
InitResult SteamInternal_SteamAPI_Init(const char* versions, SteamErrMsg* out_error);
bool SteamAPI_RestartAppIfNecessary(AppId_t own_app_id);
void* SteamInternal_CreateInterface(const char* version);
void* SteamInternal_FindOrCreateUserInterface(HSteamUser user, const char* version);
// `context_init_data` points to CSteamAPIContextInitData {void(*fn)(void*); uintptr_t counter; ctx}.
void* SteamInternal_ContextInit(void* context_init_data);
void SteamAPI_RunCallbacks();
void SteamAPI_RegisterCallback(CallbackTarget* target, int32_t callback_id);
void SteamAPI_UnregisterCallback(CallbackTarget* target);
void SteamAPI_RegisterCallResult(CallbackTarget* target, SteamAPICall_t call);
void SteamAPI_UnregisterCallResult(CallbackTarget* target, SteamAPICall_t call);
HSteamUser SteamAPI_GetHSteamUser();
void SteamAPI_Shutdown();

}  // namespace macky::steam_bridge
