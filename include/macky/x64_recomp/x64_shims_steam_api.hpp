#pragma once

// steam_api64.dll for PE32+ guests: the Windows x64 adapter over the real macky::steam_bridge (host ARM64).
//
// Every one of the 12 functions AoMRT_s.exe imports is covered, plus SteamAPI_Init (the pre-1.59 name) in case a
// game imports it. Nothing is faked: there is no offline mode, no invented license, no invented login. Init, the
// AppID check and every interface come from the REAL Steam client (steamclient.dylib) through steam_bridge; when
// that is not available the guest gets the bridge's honest failure (ESteamAPIInitResult + SteamErrMsg).
//
// MS x64 ABI; every function is a plain C export, so there is no `this`:
//   bool SteamAPI_RestartAppIfNecessary(uint32 appid)            -> steam_bridge::SteamAPI_RestartAppIfNecessary
//   int  SteamInternal_SteamAPI_Init(const char* versions, char (*err)[1024])
//                                         `versions` = guest strings separated by NUL and ended by "\0\0"
//                                         `err` = guest buffer of 1024 bytes, filled with the bridge's message
//   bool SteamAPI_Init()                  -> same as above with no versions, the error discarded
//   void* SteamInternal_ContextInit(void* CSteamAPIContextInitData{fn, counter, ctx...})
//                                         fn(&ctx) runs IN THE GUEST (CallGuest) once per Steam init generation
//   HSteamUser SteamAPI_GetHSteamUser(), void SteamAPI_Shutdown(), void SteamAPI_RunCallbacks()
//   SteamAPI_RegisterCallback / UnregisterCallback / RegisterCallResult / UnregisterCallResult
//                                         guest CCallbackBase {vtable, +8 flags, +0xC id}: vtable[0] RunResult,
//                                         vtable[1] Run, vtable[2] GetCallbackSizeBytes, called with CallGuest from
//                                         SteamAPI_RunCallbacks; the Steam message is copied to a guest buffer.
//   void* SteamInternal_CreateInterface(const char* version)
//   void* SteamInternal_FindOrCreateUserInterface(HSteamUser, const char* version)
//
// vtable bridge x64 guest -> ARM64 native (interfaces ISteamClient / ISteamUser / ISteamApps / ISteamUtils ...):
// steam_bridge returns pointers to objects of steamclient.dylib (ARM64, Itanium ABI). Guest code cannot jump there, so
// the adapter hands the guest a PROXY: an 8-byte object in the guest heap whose vtable has kProxySlots entries, each an
// import trampoline of this module. A call to slot N arrives with `this` = the proxy; the adapter looks up the native
// object and calls its vtable[N] with the integer arguments (this + up to 7 more: ARM64 x0..x7 take the same order as
// Win64 rcx, rdx, r8, r9 + stack). Honest limits:
//   - Only INTEGER / pointer arguments are forwarded. Float/double arguments (xmm) and struct-by-value larger than 8
//     bytes are not; interface methods that take them need an explicit entry.
//   - A guest pointer argument (a mapped guest address) is bounced: up to 4 KiB are copied to a host buffer, the native
//     call gets the host pointer, and changed bytes are copied back. This covers `const char*` and small out structs.
//   - A native return value that is itself an interface pointer (ISteamClient::GetISteam*) is NOT wrapped.
//   - MSVC and clang order overloaded virtual methods differently; the Steam SDK avoids overloads in the interfaces a
//     game uses, but a slot after an overload would be off by one.
// All of it only runs when steam_bridge has a connected client: without Steam the proxy never exists.

#include "macky/steam_bridge/steam_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace macky {

struct SteamApiOptions {
    // steam_bridge::Configure(config) is called at registration. app_dir is where steam_appid.txt is looked up.
    steam_bridge::Config config;
};

class SteamApiAdapter;  // keeps the guest-side state (callback objects, proxies, context mirrors)

inline constexpr int kSteamProxySlots = 256;

// Registers every steam_api64.dll import. The handlers keep the returned adapter alive.
std::shared_ptr<SteamApiAdapter> RegisterX64SteamApiShims(X64HybridExecutor& ex, const SteamApiOptions& options = {});

// Guest proxy for a native interface pointer (the same object for the same pointer). 0 for nullptr. Exposed for tests.
uint64_t SteamApiProxyFor(SteamApiAdapter& adapter, X64HybridExecutor& ex, void* native, const std::string& version);
size_t SteamApiProxyCount(const SteamApiAdapter& adapter);

} // namespace macky
