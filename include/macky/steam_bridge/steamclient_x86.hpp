#pragma once

// steamclient.dll for 32-bit Windows guests (X86HybridExecutor), over the native Steam client of the Mac.
//
// The frontier is steamclient, not steam_api (docs/steam-referentes.md §0.1, the lsteamclient pattern of
// Proton, written from scratch): the guest's own steam_api.dll, or the one a DRM module carries inside
// it (SteamStub 3.1 of The Sims 2 Legacy), runs translated as it is, finds "steamclient.dll" through
// HKCU\Software\Valve\Steam\ActiveProcess like on Windows, and every call it makes into the client goes
// through this module to steamclient.dylib (arm64) of the Steam client the user has open.
//
//  - Exports (cdecl, as in Valve's DLL): CreateInterface, Steam_BGetCallback, Steam_FreeLastCallback,
//    Steam_GetAPICallResult, Steam_ReleaseThreadLocalMemory, Steam_IsKnownInterface,
//    Steam_NotifyMissingInterface and the Breakpad_* entry points (no-op, like Proton).
//  - Interfaces: each native object handed to the guest is wrapped in a guest object {vtable, id}; every
//    vtable slot is a __thiscall thunk (ECX = this, callee pops) that converts the arguments (guest
//    pointers -> host pointers into the flat guest memory, 64-bit values in two stack words, CSteamID
//    returned through MSVC's hidden pointer) and calls the same slot of the native object. Indices
//    come from the disassembly of the game's steam_api.dll (flat API, docs in steamclient_x86.cpp).
//  - A method without a translation never answers with a guess: the run stops with
//    "steamclient!<Version>#<index>" so the next validation shows exactly what is missing.
//
// Rules (steam_bridge.hpp): nothing here decides a license. Ownership, login and tickets are whatever
// the native client answers; with no client the native library does not load and CreateInterface
// returns NULL, as Windows' steamclient.dll does when Steam is not running.

#include "macky/steam_bridge/steam_bridge.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {
class X86HybridExecutor;
}

namespace macky::steam_bridge {

struct GuestSteamClientOptions {
    // Path the guest sees for the module (registry SteamClientDll, GetModuleFileName).
    std::string guest_dll_path = "C:\\Program Files (x86)\\Steam\\steamclient.dll";
    // Tests: a client table already resolved (simulated client). nullptr: LoadSteamClient on first use
    // from steamclient_path (empty: MACKY_STEAMCLIENT_PATH or DefaultSteamClientPath()).
    const ClientLibrary* injected_library = nullptr;
    std::string steamclient_path;
    // Valve's Windows steamclient.dll on this Mac (the user's own copy, read only; never shipped). The
    // SteamStub DRM of Sims 2 Legacy opens the steamclient.dll it loaded (GetModuleHandleExA FROM_ADDRESS
    // + GetModuleFileNameW + CreateFileW at 0x10002be2), verifies the file and compares its PE headers
    // with the module in memory: "Application load error 3:0000065434" without the file, 3:0000065432
    // when the headers differ. Set: that image is mapped (no code of it runs) and its exports are detoured
    // here. Empty: a host-built image (enough for steam_api.dll, not for SteamStub).
    std::string client_dll_host_file;
    // AppID of the game (SteamAppId / SteamGameId in the host environment when unset, as Steam sets them when it
    // launches a game: the native client ties the pipe to that app). 0: leave the environment alone.
    uint32_t app_id = 0;
    // What ISteamApps::GetCurrentGameLanguage answers: the language chosen in our app (SteamLanguageName), so a
    // game that asks Steam speaks the same one as the launcher. Empty: the language set for the game in Steam.
    std::string game_language;
};

// Steam's name for a BCP 47 code of macky::locale ("es" -> "spanish", "zh-Hans" -> "schinese"); "" if Steam has none.
std::string SteamLanguageName(const std::string& code);

// What the guest asked for (diagnostics and tests): interface versions, translated calls, and the
// first untranslated method (empty while there is none).
struct GuestSteamClientLog {
    std::vector<std::string> interfaces;   // "SteamClient021", "SteamUser023 (via GetISteamUser)", ...
    std::vector<std::string> calls;        // "SteamClient021#0 CreateSteamPipe -> 1"
    std::string untranslated;              // "SteamUtils010#14"
    std::string client_error;              // why the native client did not load
    std::string client_dll;                // "valve": Valve's image with detoured exports; "host": our own image
};

// Registers steamclient.dll as a host module of `exec` (call after LoadPe). Returns its HMODULE.
uint32_t InstallGuestSteamClient(X86HybridExecutor& exec, const GuestSteamClientOptions& options = {});
const GuestSteamClientLog& GuestSteamClientTrace();

// pid of the Steam client for macOS (process steam_osx) if it is running, else 0.
uint32_t RunningSteamClientPid();

// Valve's Windows steamclient.dll on this Mac: checks the shared MackyGames cache
// (~/Library/Application Support/MackyGames/steam/steamclient.dll, populated by FetchWindowsSteamClientDlls)
// first, then any existing CrossOver / Whisky / Wine bottle (drive_c/Program Files (x86)/Steam/steamclient.dll).
// Verified to be a PE32 i386 DLL exporting CreateInterface and Steam_BGetCallback.
// Empty when there is none: macOS Steam does not ship it, and it is never bundled.
std::string FindWindowsSteamClientDll(const std::vector<std::string>& extra_bottle_roots = {});

// 64-bit counterpart (steamclient64.dll) for x64 Steam games. Checks the shared cache first, then bottles.
std::string FindWindowsSteamClient64Dll(const std::vector<std::string>& extra_bottle_roots = {});

// Registry the guest's steam_api reads to find the client (Proton's steam_helper does the same; only the
// values the SteamStub DRM of Sims 2 Legacy was seen reading at 0x100046a7/0x1000456c):
// HKCU\Software\Valve\Steam\ActiveProcess { pid (DWORD), SteamClientDll (REG_SZ) }.
// steam_pid 0 (Steam not running): pid is written as 0, as Steam leaves it when it exits (a value saved by HKCU
// persistence from an earlier launch must not look alive).
void SeedGuestSteamRegistry(uint32_t steam_pid, const std::string& client_dll_guest_path);

// OpenProcess / GetExitCodeProcess of steam_pid answer from the real host process (STILL_ACTIVE while
// steam_osx lives, its exit afterwards); other pids keep the previous handlers.
void InstallSteamProcessProbe(X86HybridExecutor& exec, uint32_t steam_pid);

} // namespace macky::steam_bridge
