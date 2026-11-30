#pragma once

// steam_bridge: lado host (ARM64 nativo) de steam_api64.dll / steam_api.dll.
//
// Cubre las 12 funciones que importa AoMRT_s.exe (aomretold-mac/docs/analisis.md, sección 6)
// y las resuelve contra el cliente REAL de Steam para macOS: dlopen de steamclient.dylib,
// CreateInterface("SteamClient0xx") y las interfaces ISteamUser / ISteamApps del propio cliente.
//
// Arquitectura verificada en esta máquina (2026-11-30, `lipo -info`):
//   ~/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/steamclient.dylib
//   es universal x86_64 + arm64, y el slice arm64 exporta CreateInterface, Steam_BGetCallback,
//   Steam_FreeLastCallback y Steam_GetAPICallResult (`nm -gU`). Por eso no hace falta
//   libsteam_api.dylib ni Rosetta: el proceso ARM64 carga el cliente directamente.
//
// Reglas que no se negocian:
//   - Nunca se devuelve éxito sin un cliente real conectado: si no hay steamclient.dylib arm64,
//     Steam no está abierto, no hay sesión iniciada o la cuenta no posee el AppID, Init falla con
//     un mensaje honesto. No existe modo "offline" ni propiedad simulada.
//   - El lado guest (convención de llamada Win64, vtables MS) lo adapta el ejecutor x86; este
//     módulo solo expone la semántica en C++ host.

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

// Mismo valor numérico que ESteamAPIInitResult del SDK público (steam_api.h).
enum class InitResult : int32_t {
    OK = 0,
    FailedGeneric = 1,
    NoSteamClient = 2,
    VersionMismatch = 3,
};

// Igual que SteamErrMsg del SDK: buffer de texto para el motivo del fallo.
using SteamErrMsg = char[1024];

// CallbackMsg_t de steamclient (steam_api_internal.h). Los cuatro campos caben igual con
// pack 4 (macOS) que con pack 8; se reserva el tamaño mayor.
struct CallbackMsg {
    HSteamUser user;
    int32_t callback_id;
    uint8_t* param;
    int32_t param_size;
    int32_t padding_;
};

// SteamAPICallCompleted_t (k_iSteamUtilsCallbacks + 3 = 703): avisa que un SteamAPICall_t terminó.
inline constexpr int32_t kSteamAPICallCompletedId = 703;
struct SteamAPICallCompleted {
    SteamAPICall_t async_call;
    int32_t callback_id;
    uint32_t param_size;
};

// Equivalente host de CCallbackBase: `key` es la identidad del objeto (la dirección del
// CCallbackBase del guest) y las funciones son sus métodos virtuales. Layout verificado en
// steam_api64.dll de AoMRT (RVA = VA - 0x13b400000):
//   vtable[0] Run(param, io_failure, call)  -> run_result   (call en 0x13b4045a8)
//   vtable[1] Run(param)                    -> run          (call en 0x13b4042ff)
//   vtable[2] GetCallbackSizeBytes()        -> get_size     (call en 0x13b404559)
//   +0x08 m_nCallbackFlags                  -> flags        (bit0 registrado, bit1 game server)
//   +0x0C m_iCallback                       -> callback_id
// En un CCallResult, callback_id y get_size los fija el guest (son los del resultado esperado);
// en un CCallback, SteamAPI_RegisterCallback escribe callback_id y prende el bit0.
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

// Exportaciones C del slice arm64 de steamclient.dylib que usa el puente.
struct ClientLibrary {
    void* (*create_interface)(const char* version, int32_t* return_code) = nullptr;
    bool (*get_callback)(HSteamPipe pipe, CallbackMsg* out) = nullptr;
    void (*free_last_callback)(HSteamPipe pipe) = nullptr;
    bool (*get_api_call_result)(HSteamPipe pipe, SteamAPICall_t call, void* out, int32_t out_size,
                                int32_t callback_expected, bool* failed) = nullptr;
    // Opcionales: steam_api64.dll los busca con GetProcAddress y sigue si no están. El slice arm64
    // de steamclient.dylib (nm -gU, 2026-11-30) exporta Steam_ReleaseThreadLocalMemory pero NO
    // Steam_IsKnownInterface ni Steam_NotifyMissingInterface.
    bool (*is_known_interface)(const char* version) = nullptr;                    // 0x13b406efb
    void (*notify_missing_interface)(HSteamPipe pipe, const char* version) = nullptr;  // 0x13b407780
    void* dl_handle = nullptr;  // nullptr si la tabla la inyecta una prueba
};

struct Config {
    // Vacío: MACKY_STEAMCLIENT_PATH o DefaultSteamClientPath().
    std::string steamclient_path;
    // Carpeta donde se busca steam_appid.txt (vacío: directorio actual).
    std::string app_dir;
    // Solo pruebas: tabla ya resuelta en lugar de dlopen.
    const ClientLibrary* injected_library = nullptr;
    // Abre una URL steam:// (por defecto `/usr/bin/open <url>`). Lo usa RestartAppIfNecessary.
    std::function<bool(const std::string& url)> url_launcher;
    // Línea de comandos del guest sin el nombre del ejecutable (lo que steam_api64.dll saca de
    // GetCommandLineW en 0x13b405a20). RestartAppIfNecessary la añade a steam://run/<id>//.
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
    std::string client_interface;  // p. ej. "SteamClient021"
    std::string steamclient_path;
};

// --- Utilidades -------------------------------------------------------------------------------

std::string DefaultSteamClientPath();
// Arquitecturas de un Mach-O (fino o universal): {"x86_64","arm64"}. Vacío si no es Mach-O.
std::vector<std::string> MachOArchitectures(const std::string& path);
// AppID: variable SteamAppId y luego <app_dir>/steam_appid.txt (como steam_api).
std::optional<AppId_t> ResolveAppId(const std::string& app_dir);
// dlopen + dlsym del cliente. Falla con mensaje si falta el archivo, el slice arm64 o un símbolo.
bool LoadSteamClient(const std::string& path, ClientLibrary* out, std::string* error);

void Configure(const Config& config);
Status GetStatus();

// --- Las 12 exportaciones de steam_api64.dll -------------------------------------------------

// `versions`: lista de interfaces que el juego exige, separadas por '\0' y terminada en "\0\0"
// (puede ser nullptr). Se validan con Steam_IsKnownInterface solo si el cliente lo exporta.
InitResult SteamInternal_SteamAPI_Init(const char* versions, SteamErrMsg* out_error);
bool SteamAPI_RestartAppIfNecessary(AppId_t own_app_id);
void* SteamInternal_CreateInterface(const char* version);
void* SteamInternal_FindOrCreateUserInterface(HSteamUser user, const char* version);
// `context_init_data` apunta a CSteamAPIContextInitData {void(*fn)(void*); uintptr_t counter; ctx}.
void* SteamInternal_ContextInit(void* context_init_data);
void SteamAPI_RunCallbacks();
void SteamAPI_RegisterCallback(CallbackTarget* target, int32_t callback_id);
void SteamAPI_UnregisterCallback(CallbackTarget* target);
void SteamAPI_RegisterCallResult(CallbackTarget* target, SteamAPICall_t call);
void SteamAPI_UnregisterCallResult(CallbackTarget* target, SteamAPICall_t call);
HSteamUser SteamAPI_GetHSteamUser();
void SteamAPI_Shutdown();

}  // namespace macky::steam_bridge
