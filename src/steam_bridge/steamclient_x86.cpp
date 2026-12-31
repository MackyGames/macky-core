// steamclient.dll for 32-bit guests over the native Steam client (see steamclient_x86.hpp).
//
// Where every number comes from (AGENTS.md: the original binary first):
//  - Exports and their cdecl convention: Valve's steamclient.dll as Proton documents it
//    (docs/steam-referentes.md §2.1); nothing of Proton's code is used.
//  - Vtable indices: disassembly (r2, read only) of the flat API of the game's own steam_api.dll
//    (The Sims 2 Legacy, EP9/TSBin, SHA-256 8d36de57…, base 0x3b400000): every
//    SteamAPI_ISteamX_Method is `mov ecx,[ebp+8]; mov eax,[ecx]; mov eax,[eax+4*index]`. Those are the
//    layouts of SteamClient021, SteamUser023, SteamUtils010 and STEAMAPPS_INTERFACE_VERSION008, the
//    versions that DLL creates. SteamClient017 and 014 share 021's slots 0..18 (GetISteamGameSearch, slot 19,
//    arrived with 021); their later slots are not translated until a disassembly confirms them.
//  - Argument types: the public Steamworks headers (method names and parameter types only).
#include "macky/steam_bridge/steamclient_x86.hpp"
#include "macky/steam_bridge/steamclient_fetch.hpp"

#include "macky/game_sources.hpp"
#include "macky/pe_loader.hpp"

#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace macky::steam_bridge {
namespace {

bool TraceSteam() {
    static const bool on = [] { const char* v = std::getenv("MACKY_TRACE_STEAM"); return v && *v && *v != '0'; }();
    return on;
}

template <typename R, typename... A>
R NativeCall(void* object, int index, A... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    return reinterpret_cast<R (*)(void*, A...)>(vtable[index])(object, args...);
}

GuestSteamClientLog& Log() {
    static GuestSteamClientLog* log = new GuestSteamClientLog();
    return *log;
}

struct State;

// One thiscall into a wrapped interface: arguments come off the guest stack in order (the callee pops,
// as __thiscall does), results go to EAX (EDX:EAX for 64-bit values).
struct Call {
    X86HybridExecutor& e;
    HybridCpuState& c;
    State& st;
    void* native;
    const std::string& version;
    bool ok = true;

    uint32_t u32() {
        uint32_t v = 0;
        ok &= e.Pop32(c, v);
        return v;
    }
    int32_t i32() { return static_cast<int32_t>(u32()); }
    bool b() { return (u32() & 0xFFu) != 0; } // MSVC passes bool in the low byte of a stack word
    uint64_t u64() {
        const uint64_t lo = u32();
        return lo | (static_cast<uint64_t>(u32()) << 32);
    }
    void* ptr() { // guest pointer -> host pointer into the flat guest memory (NULL stays NULL)
        const uint32_t va = u32();
        return va ? e.TranslateGuestPtr(va, 1) : nullptr;
    }
    const char* str() { return static_cast<const char*>(ptr()); }
    void ret(uint32_t v) { c.regs[0] = v; }
    void ret_bool(bool v) { c.regs[0] = v ? 1u : 0u; }
    void ret64(uint64_t v) {
        c.regs[0] = static_cast<uint32_t>(v);
        c.regs[2] = static_cast<uint32_t>(v >> 32);
    }
};

using Thunk = std::function<std::string(Call&)>; // returns a short result text for the trace

struct State {
    X86HybridExecutor* exec = nullptr;
    GuestSteamClientOptions options;
    ClientLibrary library{};
    bool library_tried = false;
    bool library_ok = false;
    std::vector<void*> natives;                                  // id -> native interface
    std::map<std::pair<void*, std::string>, uint32_t> wrapped;   // (native, version) -> guest object
    std::map<std::string, uint32_t> vtables;                     // version -> guest vtable
    std::map<std::string, uint32_t> guest_strings;               // copies of native const char* results
    std::map<int32_t, uint32_t> last_callback_buffer;            // pipe -> guest copy of the last callback
    uint32_t hmodule = 0;

    bool EnsureLibrary() {
        if (library_tried) return library_ok;
        library_tried = true;
        if (options.injected_library) {
            library = *options.injected_library;
            library_ok = library.create_interface != nullptr;
            if (!library_ok) Log().client_error = "simulated client without CreateInterface";
            return library_ok;
        }
        std::string path = options.steamclient_path;
        if (path.empty()) {
            if (const char* env = std::getenv("MACKY_STEAMCLIENT_PATH"); env && *env) path = env;
            else path = DefaultSteamClientPath();
        }
        std::string err;
        library_ok = LoadSteamClient(path, &library, &err);
        if (!library_ok) {
            Log().client_error = err;
            std::fprintf(stderr, "[steamclient] native client not available: %s\n", err.c_str());
        }
        return library_ok;
    }

    uint32_t GuestString(const char* s) {
        if (!s) return 0u;
        auto it = guest_strings.find(s);
        if (it != guest_strings.end()) return it->second;
        const uint32_t n = static_cast<uint32_t>(std::strlen(s)) + 1u;
        const uint32_t va = exec->HeapAllocBlock(n, false);
        if (va) exec->WriteGuestBytes(va, s, n);
        guest_strings.emplace(s, va);
        return va;
    }

    uint32_t Wrap(void* native, const std::string& version, const char* via);
    uint32_t VTableFor(const std::string& version);
};

State& S() {
    static State* s = new State();
    return *s;
}

// ---- Method tables ---------------------------------------------------------------------------------

using Table = std::map<int, std::pair<const char*, Thunk>>;

// GetISteamX(HSteamUser, HSteamPipe, const char* version) -> wrapped interface of that version.
Thunk GetUserPipeIface(int index) {
    return [index](Call& k) {
        const int32_t user = k.i32();
        const int32_t pipe = k.i32();
        const uint32_t ver_va = k.u32();
        if (!k.ok) return std::string();
        const std::string ver = k.e.ReadGuestCString(ver_va, 128);
        void* n = NativeCall<void*>(k.native, index, user, pipe, ver_va ? ver.c_str() : static_cast<const char*>(nullptr));
        k.ret(n ? k.st.Wrap(n, ver, "GetISteam*") : 0u);
        return ver + (n ? " ok" : " NULL");
    };
}

Table ClientTable(bool v021) {
    Table t;
    t[0] = {"CreateSteamPipe", [](Call& k) { const int32_t p = NativeCall<int32_t>(k.native, 0); k.ret(static_cast<uint32_t>(p)); return std::to_string(p); }};
    t[1] = {"BReleaseSteamPipe", [](Call& k) { const int32_t p = k.i32(); const bool r = NativeCall<bool>(k.native, 1, p); k.ret_bool(r); return std::to_string(r); }};
    t[2] = {"ConnectToGlobalUser", [](Call& k) { const int32_t p = k.i32(); const int32_t u = NativeCall<int32_t>(k.native, 2, p); k.ret(static_cast<uint32_t>(u)); return std::to_string(u); }};
    t[3] = {"CreateLocalUser", [](Call& k) {
        int32_t* pipe = static_cast<int32_t*>(k.ptr());
        const int32_t type = k.i32();
        const int32_t u = NativeCall<int32_t>(k.native, 3, pipe, type);
        k.ret(static_cast<uint32_t>(u));
        return std::to_string(u);
    }};
    t[4] = {"ReleaseUser", [](Call& k) { const int32_t p = k.i32(); const int32_t u = k.i32(); NativeCall<void>(k.native, 4, p, u); return std::string(); }};
    for (int i : {5, 6, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18}) {
        static const char* const names[] = {"", "", "", "", "", "GetISteamUser", "GetISteamGameServer", "", "GetISteamFriends", "",
                                            "GetISteamMatchmaking", "GetISteamMatchmakingServers", "GetISteamGenericInterface",
                                            "GetISteamUserStats", "GetISteamGameServerStats", "GetISteamApps", "GetISteamNetworking",
                                            "GetISteamRemoteStorage", "GetISteamScreenshots"};
        t[i] = {names[i], GetUserPipeIface(i)};
    }
    t[9] = {"GetISteamUtils", [](Call& k) {
        const int32_t pipe = k.i32();
        const uint32_t ver_va = k.u32();
        if (!k.ok) return std::string();
        const std::string ver = k.e.ReadGuestCString(ver_va, 128);
        void* n = NativeCall<void*>(k.native, 9, pipe, ver.c_str());
        k.ret(n ? k.st.Wrap(n, ver, "GetISteamUtils") : 0u);
        return ver + (n ? " ok" : " NULL");
    }};
    if (v021) {
        t[19] = {"GetISteamGameSearch", GetUserPipeIface(19)};
        t[21] = {"GetIPCCallCount", [](Call& k) { const uint32_t r = NativeCall<uint32_t>(k.native, 21); k.ret(r); return std::to_string(r); }};
        // The hook is a guest function: the native client cannot call it. Warnings stay in the client's log.
        t[22] = {"SetWarningMessageHook", [](Call& k) { (void)k.u32(); return std::string("ignored (guest callback)"); }};
        t[23] = {"BShutdownIfAllPipesClosed", [](Call& k) { const bool r = NativeCall<bool>(k.native, 23); k.ret_bool(r); return std::to_string(r); }};
        // Set_SteamAPI_CCheckCallbackRegisteredInProcess (steam_api.dll 0x3b409023: one argument, a guest function
        // the client may ask whether a callback is registered). Same as the hook: the client then delivers all.
        t[32] = {"Set_SteamAPI_CCheckCallbackRegisteredInProcess", [](Call& k) { (void)k.u32(); return std::string("ignored (guest callback)"); }};
        for (int i : {24, 25, 26, 27, 28, 29, 33, 34, 35, 36, 37, 38}) t[i] = {"GetISteam*", GetUserPipeIface(i)};
    }
    return t;
}

Table UserTable() { // SteamUser023
    Table t;
    t[0] = {"GetHSteamUser", [](Call& k) { const int32_t r = NativeCall<int32_t>(k.native, 0); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    t[1] = {"BLoggedOn", [](Call& k) { const bool r = NativeCall<bool>(k.native, 1); k.ret_bool(r); return std::to_string(r); }};
    // CSteamID by value: MSVC member functions return it through a hidden pointer (first stack word,
    // echoed in EAX); the arm64 client returns the 64-bit value in x0.
    t[2] = {"GetSteamID", [](Call& k) {
        const uint32_t out = k.u32();
        const uint64_t id = NativeCall<uint64_t>(k.native, 2);
        if (out) k.e.WriteGuestBytes(out, &id, 8);
        k.ret(out);
        return std::string(id ? "steamid" : "0");
    }};
    t[13] = {"GetAuthSessionTicket", [](Call& k) {
        void* buf = k.ptr();
        const int32_t cb = k.i32();
        uint32_t* pcb = static_cast<uint32_t*>(k.ptr());
        const void* identity = k.ptr(); // SteamNetworkingIdentity: same layout under pack 4 and 8
        const uint32_t r = NativeCall<uint32_t>(k.native, 13, buf, cb, pcb, identity);
        k.ret(r);
        return std::to_string(r);
    }};
    t[16] = {"EndAuthSession", [](Call& k) { const uint64_t id = k.u64(); NativeCall<void>(k.native, 16, id); return std::string(); }};
    t[17] = {"CancelAuthTicket", [](Call& k) { const uint32_t h = k.u32(); NativeCall<void>(k.native, 17, h); return std::string(); }};
    t[18] = {"UserHasLicenseForApp", [](Call& k) {
        const uint64_t id = k.u64();
        const uint32_t app = k.u32();
        const int32_t r = NativeCall<int32_t>(k.native, 18, id, app);
        k.ret(static_cast<uint32_t>(r));
        return std::to_string(r);
    }};
    t[19] = {"BIsBehindNAT", [](Call& k) { const bool r = NativeCall<bool>(k.native, 19); k.ret_bool(r); return std::to_string(r); }};
    t[21] = {"RequestEncryptedAppTicket", [](Call& k) {
        void* data = k.ptr();
        const int32_t cb = k.i32();
        const uint64_t call = NativeCall<uint64_t>(k.native, 21, data, cb);
        k.ret64(call);
        return std::to_string(call);
    }};
    t[22] = {"GetEncryptedAppTicket", [](Call& k) {
        void* buf = k.ptr();
        const int32_t cb = k.i32();
        uint32_t* pcb = static_cast<uint32_t*>(k.ptr());
        const bool r = NativeCall<bool>(k.native, 22, buf, cb, pcb);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    t[23] = {"GetGameBadgeLevel", [](Call& k) { const int32_t s = k.i32(); const bool f = k.b(); const int32_t r = NativeCall<int32_t>(k.native, 23, s, f); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    t[24] = {"GetPlayerSteamLevel", [](Call& k) { const int32_t r = NativeCall<int32_t>(k.native, 24); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    for (int i : {26, 27, 28, 29}) {
        t[i] = {"BIsPhone*/TwoFactor", [i](Call& k) { const bool r = NativeCall<bool>(k.native, i); k.ret_bool(r); return std::to_string(r); }};
    }
    return t;
}

Table UtilsTable() { // SteamUtils010
    Table t;
    for (int i : {0, 1, 3, 15}) {
        t[i] = {"uint32()", [i](Call& k) { const uint32_t r = NativeCall<uint32_t>(k.native, i); k.ret(r); return std::to_string(r); }};
    }
    t[2] = {"GetConnectedUniverse", [](Call& k) { const int32_t r = NativeCall<int32_t>(k.native, 2); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    t[4] = {"GetIPCountry", [](Call& k) { const char* r = NativeCall<const char*>(k.native, 4); k.ret(k.st.GuestString(r)); return std::string(r ? r : "NULL"); }};
    t[5] = {"GetImageSize", [](Call& k) {
        const int32_t img = k.i32();
        uint32_t* w = static_cast<uint32_t*>(k.ptr());
        uint32_t* h = static_cast<uint32_t*>(k.ptr());
        const bool r = NativeCall<bool>(k.native, 5, img, w, h);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    t[6] = {"GetImageRGBA", [](Call& k) {
        const int32_t img = k.i32();
        void* dst = k.ptr();
        const int32_t n = k.i32();
        const bool r = NativeCall<bool>(k.native, 6, img, dst, n);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    t[8] = {"GetCurrentBatteryPower", [](Call& k) { const uint8_t r = NativeCall<uint8_t>(k.native, 8); k.ret(r); return std::to_string(r); }};
    t[9] = {"GetAppID", [](Call& k) { const uint32_t r = NativeCall<uint32_t>(k.native, 9); k.ret(r); return std::to_string(r); }};
    t[10] = {"SetOverlayNotificationPosition", [](Call& k) { const int32_t p = k.i32(); NativeCall<void>(k.native, 10, p); return std::string(); }};
    t[11] = {"IsAPICallCompleted", [](Call& k) {
        const uint64_t call = k.u64();
        bool* failed = static_cast<bool*>(k.ptr());
        const bool r = NativeCall<bool>(k.native, 11, call, failed);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    t[12] = {"GetAPICallFailureReason", [](Call& k) { const uint64_t call = k.u64(); const int32_t r = NativeCall<int32_t>(k.native, 12, call); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    // Result structs are copied as the client lays them out (pack 4 on macOS; Windows uses pack 8). The
    // per-callback conversion table of steam-referentes.md §0.3 is still to be generated.
    t[13] = {"GetAPICallResult", [](Call& k) {
        const uint64_t call = k.u64();
        void* buf = k.ptr();
        const int32_t cb = k.i32();
        const int32_t expected = k.i32();
        bool* failed = static_cast<bool*>(k.ptr());
        const bool r = NativeCall<bool>(k.native, 13, call, buf, cb, expected, failed);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    // SteamAPI_RunCallbacks calls the three RunFrame every frame (steam_api.dll 0x3b40946f, 0x3b4094d0, 0x3b4094e1).
    t[14] = {"RunFrame", [](Call& k) { NativeCall<void>(k.native, 14); return std::string(); }};
    t[16] = {"SetWarningMessageHook", [](Call& k) { (void)k.u32(); return std::string("ignored (guest callback)"); }};
    for (int i : {17, 18, 24, 26, 28, 30, 34}) {
        t[i] = {"bool()", [i](Call& k) { const bool r = NativeCall<bool>(k.native, i); k.ret_bool(r); return std::to_string(r); }};
    }
    t[23] = {"GetSteamUILanguage", [](Call& k) { const char* r = NativeCall<const char*>(k.native, 23); k.ret(k.st.GuestString(r)); return std::string(r ? r : "NULL"); }};
    t[25] = {"SetOverlayNotificationInset", [](Call& k) { const int32_t a = k.i32(); const int32_t b = k.i32(); NativeCall<void>(k.native, 25, a, b); return std::string(); }};
    t[36] = {"SetGameLauncherMode", [](Call& k) { const bool m = k.b(); NativeCall<void>(k.native, 36, m); return std::string(); }};
    return t;
}

Table AppsTable() { // STEAMAPPS_INTERFACE_VERSION008
    Table t;
    for (int i : {0, 1, 2, 3, 9, 27}) {
        t[i] = {"bool()", [i](Call& k) { const bool r = NativeCall<bool>(k.native, i); k.ret_bool(r); return std::to_string(r); }};
    }
    for (int i : {6, 7, 19}) { // BIsSubscribedApp, BIsDlcInstalled, BIsAppInstalled (AppId_t)
        t[i] = {"bool(AppId)", [i](Call& k) { const uint32_t app = k.u32(); const bool r = NativeCall<bool>(k.native, i, app); k.ret_bool(r); return std::to_string(app) + " -> " + std::to_string(r); }};
    }
    t[4] = {"GetCurrentGameLanguage", [](Call& k) {
        const std::string& ours = k.st.options.game_language;
        const char* r = ours.empty() ? NativeCall<const char*>(k.native, 4) : ours.c_str();
        k.ret(k.st.GuestString(r));
        return std::string(r ? r : "NULL");
    }};
    t[5] = {"GetAvailableGameLanguages", [](Call& k) { const char* r = NativeCall<const char*>(k.native, 5); k.ret(k.st.GuestString(r)); return std::string(r ? r : "NULL"); }};
    t[8] = {"GetEarliestPurchaseUnixTime", [](Call& k) { const uint32_t app = k.u32(); const uint32_t r = NativeCall<uint32_t>(k.native, 8, app); k.ret(r); return std::to_string(r); }};
    t[10] = {"GetDLCCount", [](Call& k) { const int32_t r = NativeCall<int32_t>(k.native, 10); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    for (int i : {12, 13, 14}) { // InstallDLC, UninstallDLC, RequestAppProofOfPurchaseKey
        t[i] = {"void(AppId)", [i](Call& k) { const uint32_t app = k.u32(); NativeCall<void>(k.native, i, app); return std::string(); }};
    }
    t[15] = {"GetCurrentBetaName", [](Call& k) {
        char* buf = static_cast<char*>(k.ptr());
        const int32_t n = k.i32();
        const bool r = NativeCall<bool>(k.native, 15, buf, n);
        k.ret_bool(r);
        return std::to_string(r);
    }};
    t[16] = {"MarkContentCorrupt", [](Call& k) { const bool m = k.b(); const bool r = NativeCall<bool>(k.native, 16, m); k.ret_bool(r); return std::to_string(r); }};
    t[17] = {"GetInstalledDepots", [](Call& k) {
        const uint32_t app = k.u32();
        uint32_t* depots = static_cast<uint32_t*>(k.ptr());
        const uint32_t max = k.u32();
        const uint32_t r = NativeCall<uint32_t>(k.native, 17, app, depots, max);
        k.ret(r);
        return std::to_string(r);
    }};
    t[20] = {"GetAppOwner", [](Call& k) {
        const uint32_t out = k.u32();
        const uint64_t id = NativeCall<uint64_t>(k.native, 20);
        if (out) k.e.WriteGuestBytes(out, &id, 8);
        k.ret(out);
        return std::string(id ? "steamid" : "0");
    }};
    t[21] = {"GetLaunchQueryParam", [](Call& k) { const char* key = k.str(); const char* r = NativeCall<const char*>(k.native, 21, key); k.ret(k.st.GuestString(r)); return std::string(r ? r : "NULL"); }};
    t[23] = {"GetAppBuildId", [](Call& k) { const int32_t r = NativeCall<int32_t>(k.native, 23); k.ret(static_cast<uint32_t>(r)); return std::to_string(r); }};
    t[24] = {"RequestAllProofOfPurchaseKeys", [](Call& k) { NativeCall<void>(k.native, 24); return std::string(); }};
    t[26] = {"GetLaunchCommandLine", [](Call& k) {
        char* buf = static_cast<char*>(k.ptr());
        const int32_t n = k.i32();
        const int32_t r = NativeCall<int32_t>(k.native, 26, buf, n);
        k.ret(static_cast<uint32_t>(r));
        return std::to_string(r);
    }};
    return t;
}

Table UpTo(Table t, int last) { // the slots an older version shares with a newer one
    for (auto it = t.begin(); it != t.end();) it = it->first > last ? t.erase(it) : std::next(it);
    return t;
}

// STEAMAPPTICKET_INTERFACE_VERSION001 (GetISteamGenericInterface from the SteamStub DRM, 0x10002e69):
// one method, GetAppOwnershipTicketData(nAppID, pvBuffer, cbBufferLength, piAppId, piSteamId, piSignature,
// pcbSignature) -> bytes written. The ticket is signed by Valve and checked by the DRM itself: the bytes
// cross untouched, straight into the guest's buffer.
Table AppTicketTable() {
    Table t;
    t[0] = {"GetAppOwnershipTicketData", [](Call& k) {
        const uint32_t app = k.u32();
        void* buf = k.ptr();
        const uint32_t cb = k.u32();
        uint32_t* p_app = static_cast<uint32_t*>(k.ptr());
        uint32_t* p_steamid = static_cast<uint32_t*>(k.ptr());
        uint32_t* p_sig = static_cast<uint32_t*>(k.ptr());
        uint32_t* p_cbsig = static_cast<uint32_t*>(k.ptr());
        const uint32_t r = NativeCall<uint32_t>(k.native, 0, app, buf, cb, p_app, p_steamid, p_sig, p_cbsig);
        k.ret(r);
        return std::to_string(app) + " -> " + std::to_string(r) + " bytes";
    }};
    return t;
}

// The game only pumps these two (SteamAPI_RunCallbacks); it asks them for nothing else so far.
Table ControllerTable() { // SteamController008
    Table t;
    t[2] = {"RunFrame", [](Call& k) { NativeCall<void>(k.native, 2); return std::string(); }};
    return t;
}
Table InputTable() { // SteamInput006
    Table t;
    t[3] = {"RunFrame", [](Call& k) { const bool reserved = k.b(); NativeCall<void>(k.native, 3, reserved); return std::string(); }};
    return t;
}

const Table* TableFor(const std::string& version) {
    static const Table client021 = ClientTable(true);
    static const Table client017 = ClientTable(false);
    static const Table user023 = UserTable();
    static const Table utils010 = UtilsTable();
    static const Table apps008 = AppsTable();
    if (version == "SteamClient021") return &client021;
    // SteamClient014: the SteamStub 3.1 DRM of Sims 2 Legacy calls slots 0 (CreateSteamPipe), 1 (BReleaseSteamPipe),
    // 2 (ConnectToGlobalUser) and 9 (GetISteamUtils) with exactly those signatures (0x10002da6..0x10002df8).
    if (version == "SteamClient017" || version == "SteamClient014") return &client017;
    if (version == "SteamUser023") return &user023;
    // SteamUser017 (the DRM's, GetISteamUser at 0x10002e54): GetHSteamUser, BLoggedOn and GetSteamID keep slots
    // 0..2 in every ISteamUser version; later slots moved, so they wait for evidence.
    static const Table user017 = UpTo(UserTable(), 2);
    if (version == "SteamUser017") return &user017;
    static const Table appticket001 = AppTicketTable();
    if (version == "STEAMAPPTICKET_INTERFACE_VERSION001") return &appticket001;
    if (version == "SteamUtils010") return &utils010;
    // SteamUtils007 (the DRM's, via GetISteamUtils at 0x10002df8): slots 0..18 are the same methods as 010.
    static const Table utils007 = UpTo(UtilsTable(), 18);
    if (version == "SteamUtils007") return &utils007;
    if (version == "STEAMAPPS_INTERFACE_VERSION008") return &apps008;
    static const Table controller008 = ControllerTable();
    if (version == "SteamController008") return &controller008;
    static const Table input006 = InputTable();
    if (version == "SteamInput006") return &input006;
    return nullptr;
}

constexpr uint32_t kVTableSlots = 64u;

uint32_t State::VTableFor(const std::string& version) {
    if (auto it = vtables.find(version); it != vtables.end()) return it->second;
    const uint32_t vt = exec->HeapAllocBlock(kVTableSlots * 4u, true);
    if (!vt) return 0u;
    for (uint32_t i = 0; i < kVTableSlots; ++i) {
        const std::string name = "steamclient!" + version + "#" + std::to_string(i);
        const uint32_t tramp = exec->RegisterSyntheticTrampoline(name, [version, i, name](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            State& st = S();
            uint32_t id = 0;
            const uint32_t self = cpu.regs[1]; // __thiscall: ECX
            if (!e.ReadGuestU32(self + 4u, id) || id >= st.natives.size()) {
                std::fprintf(stderr, "[steamclient] %s: ECX=0x%08x is not a wrapped interface\n", name.c_str(), self);
                return false;
            }
            const Table* table = TableFor(version);
            const auto m = table ? table->find(static_cast<int>(i)) : Table::const_iterator();
            if (!table || m == table->end()) {
                if (Log().untranslated.empty()) Log().untranslated = version + "#" + std::to_string(i);
                std::fprintf(stderr, "[steamclient] %s#%u has no translation yet (called from 0x%08x): stopping instead of guessing\n",
                             version.c_str(), i, e.ImportReturnAddress());
                return false;
            }
            Call k{e, cpu, st, st.natives[id], version};
            const std::string result = m->second.second(k);
            if (!k.ok) return false;
            const std::string line = version + "#" + std::to_string(i) + " " + m->second.first + " -> " + result;
            if (Log().calls.size() < 4096u) Log().calls.push_back(line); // RunFrame comes every frame
            if (TraceSteam() && std::strcmp(m->second.first, "RunFrame") != 0) std::fprintf(stderr, "[steamclient] %s\n", line.c_str());
            return true;
        });
        exec->WriteGuestU32(vt + 4u * i, tramp);
    }
    vtables[version] = vt;
    return vt;
}

uint32_t State::Wrap(void* native, const std::string& version, const char* via) {
    if (!native) return 0u;
    const auto key = std::make_pair(native, version);
    if (auto it = wrapped.find(key); it != wrapped.end()) return it->second;
    const uint32_t vt = VTableFor(version);
    const uint32_t obj = exec->HeapAllocBlock(8u, true);
    if (!vt || !obj) return 0u;
    exec->WriteGuestU32(obj, vt);
    exec->WriteGuestU32(obj + 4u, static_cast<uint32_t>(natives.size()));
    natives.push_back(native);
    wrapped[key] = obj;
    Log().interfaces.push_back(version + " (" + via + ")" + (TableFor(version) ? "" : " [no table]"));
    if (TraceSteam()) std::fprintf(stderr, "[steamclient] wrap %s via %s -> 0x%08x\n", version.c_str(), via, obj);
    return obj;
}

// cdecl export arguments: the caller cleans the stack, the handler only reads them ([esp] is the first
// argument once the dispatcher has popped the return address).
uint32_t Arg(X86HybridExecutor& e, const HybridCpuState& cpu, uint32_t i) {
    uint32_t v = 0;
    e.ReadGuestU32(cpu.regs[4] + 4u * i, v);
    return v;
}

} // namespace

const GuestSteamClientLog& GuestSteamClientTrace() { return Log(); }

std::string SteamLanguageName(const std::string& code) {
    static constexpr std::pair<const char*, const char*> kNames[] = { // Steam's API language codes
        {"en", "english"}, {"en-GB", "english"}, {"es", "spanish"}, {"es-419", "latam"}, {"fr", "french"}, {"de", "german"}, {"it", "italian"},
        {"nl", "dutch"}, {"pt-BR", "brazilian"}, {"pt-PT", "portuguese"}, {"pl", "polish"}, {"ru", "russian"}, {"sv", "swedish"},
        {"nb", "norwegian"}, {"da", "danish"}, {"fi", "finnish"}, {"cs", "czech"}, {"hu", "hungarian"}, {"ja", "japanese"}, {"ko", "koreana"},
        {"zh-Hans", "schinese"}, {"zh-Hant", "tchinese"}, {"th", "thai"}, {"tr", "turkish"}, {"vi", "vietnamese"}, {"uk", "ukrainian"},
        {"ar", "arabic"}, {"bg", "bulgarian"}, {"el", "greek"}, {"ro", "romanian"}, {"id", "indonesian"}};
    for (const auto& [bcp47, steam] : kNames) if (code == bcp47) return steam;
    return {};
}

uint32_t InstallGuestSteamClient(X86HybridExecutor& exec, const GuestSteamClientOptions& options) {
    State& st = S();
    st = State();
    st.exec = &exec;
    st.options = options;
    Log() = GuestSteamClientLog();
    using H = X86HybridExecutor::ImportHandler;
    std::vector<std::pair<std::string, H>> exports;

    exports.emplace_back("CreateInterface", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const uint32_t ver_va = Arg(e, cpu, 0), rc_va = Arg(e, cpu, 1);
        const std::string ver = e.ReadGuestCString(ver_va, 128);
        void* n = nullptr;
        int32_t rc = 1; // IFACE_FAILED
        if (s.EnsureLibrary()) n = s.library.create_interface(ver.c_str(), &rc);
        if (rc_va) e.WriteGuestU32(rc_va, static_cast<uint32_t>(n ? 0 : (rc ? rc : 1)));
        cpu.regs[0] = n ? s.Wrap(n, ver, "CreateInterface") : 0u;
        if (!n) Log().calls.push_back("CreateInterface(" + ver + ") -> NULL");
        if (TraceSteam() || !n) std::fprintf(stderr, "[steamclient] CreateInterface(%s) -> %s\n", ver.c_str(), n ? "ok" : "NULL");
        return true;
    });
    // Steam_BGetCallback(HSteamPipe, CallbackMsg_t*): the guest gets a copy of the parameter block in its
    // own heap (freed by Steam_FreeLastCallback). CallbackMsg_t on x86: {user, id, param*, size}.
    exports.emplace_back("Steam_BGetCallback", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const int32_t pipe = static_cast<int32_t>(Arg(e, cpu, 0));
        const uint32_t msg_va = Arg(e, cpu, 1);
        cpu.regs[0] = 0u;
        if (!s.EnsureLibrary() || !s.library.get_callback || !msg_va) return true;
        CallbackMsg msg{};
        if (!s.library.get_callback(pipe, &msg)) return true;
        uint32_t copy = 0;
        if (msg.param && msg.param_size > 0) {
            copy = e.HeapAllocBlock(static_cast<uint32_t>(msg.param_size), false);
            if (copy) e.WriteGuestBytes(copy, msg.param, static_cast<size_t>(msg.param_size));
        }
        s.last_callback_buffer[pipe] = copy;
        const uint32_t out[4] = {static_cast<uint32_t>(msg.user), static_cast<uint32_t>(msg.callback_id), copy,
                                 static_cast<uint32_t>(msg.param_size)};
        e.WriteGuestBytes(msg_va, out, sizeof(out));
        if (TraceSteam()) std::fprintf(stderr, "[steamclient] callback %d (%d bytes)\n", msg.callback_id, msg.param_size);
        cpu.regs[0] = 1u;
        return true;
    });
    exports.emplace_back("Steam_FreeLastCallback", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const int32_t pipe = static_cast<int32_t>(Arg(e, cpu, 0));
        if (auto it = s.last_callback_buffer.find(pipe); it != s.last_callback_buffer.end()) {
            if (it->second) e.HeapFreeBlock(it->second);
            s.last_callback_buffer.erase(it);
        }
        if (s.EnsureLibrary() && s.library.free_last_callback) s.library.free_last_callback(pipe);
        cpu.regs[0] = 1u;
        return true;
    });
    // Steam_GetAPICallResult(pipe, SteamAPICall_t (two words), void* out, int size, int expected, bool* failed)
    exports.emplace_back("Steam_GetAPICallResult", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const int32_t pipe = static_cast<int32_t>(Arg(e, cpu, 0));
        const uint64_t call = Arg(e, cpu, 1) | (static_cast<uint64_t>(Arg(e, cpu, 2)) << 32);
        const uint32_t out_va = Arg(e, cpu, 3);
        const int32_t size = static_cast<int32_t>(Arg(e, cpu, 4));
        const int32_t expected = static_cast<int32_t>(Arg(e, cpu, 5));
        const uint32_t failed_va = Arg(e, cpu, 6);
        cpu.regs[0] = 0u;
        if (!s.EnsureLibrary() || !s.library.get_api_call_result) return true;
        void* out = out_va ? e.TranslateGuestPtr(out_va, size > 0 ? static_cast<size_t>(size) : 1u) : nullptr;
        bool failed = false;
        const bool r = s.library.get_api_call_result(pipe, call, out, size, expected, &failed);
        if (failed_va) {
            const uint8_t f = failed ? 1u : 0u;
            e.WriteGuestBytes(failed_va, &f, 1);
        }
        cpu.regs[0] = r ? 1u : 0u;
        return true;
    });
    exports.emplace_back("Steam_ReleaseThreadLocalMemory", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0u;
        return true;
    });
    // Not exported by the arm64 client (steam_bridge.hpp): "known" and a log line, as NotProton does.
    exports.emplace_back("Steam_IsKnownInterface", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const std::string ver = e.ReadGuestCString(Arg(e, cpu, 0), 128);
        bool known = true;
        if (s.EnsureLibrary() && s.library.is_known_interface) known = s.library.is_known_interface(ver.c_str());
        cpu.regs[0] = known ? 1u : 0u;
        return true;
    });
    exports.emplace_back("Steam_NotifyMissingInterface", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        State& s = S();
        const int32_t pipe = static_cast<int32_t>(Arg(e, cpu, 0));
        const std::string ver = e.ReadGuestCString(Arg(e, cpu, 1), 128);
        std::fprintf(stderr, "[steamclient] the guest misses interface %s\n", ver.c_str());
        if (s.EnsureLibrary() && s.library.notify_missing_interface) s.library.notify_missing_interface(pipe, ver.c_str());
        cpu.regs[0] = 0u;
        return true;
    });
    // Crash reporting of the Windows client: no-op (cdecl, so the caller's arguments are left alone).
    for (const char* bp : {"Breakpad_SteamMiniDumpInit", "Breakpad_SteamSetAppID", "Breakpad_SteamSetSteamID",
                           "Breakpad_SteamWriteMiniDumpSetComment", "Breakpad_SteamWriteMiniDumpUsingExceptionInfoWithBuildId",
                           "Breakpad_SteamSendMiniDump"}) {
        exports.emplace_back(bp, [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            cpu.regs[0] = 0u;
            return true;
        });
    }
    if (!options.client_dll_host_file.empty()) {
        // Valve's own steamclient.dll (the user's file, read only) mapped as a guest image without running
        // any of its code, and each export it shares with this module detoured to our handler with a
        // `jmp rel32` at its first byte (NotProton's detour.c does the same to the real DLL under Wine).
        // Headers, sections and export table stay Valve's: the SteamStub DRM compares the loaded module's
        // PE headers with the signed file (0x10002c80..0x10002cd9) and stops with "Application load
        // error 3:0000065432" when they differ.
        Win32Vfs::Instance().MapFile(options.guest_dll_path, options.client_dll_host_file);
        std::string err;
        const uint32_t base = exec.LoadGuestDll(options.guest_dll_path, &err, /*initialize=*/false);
        if (base != 0) {
            size_t detoured = 0;
            // Every export of Valve's image: ours go to the native client; the rest (Steam_LogOn and the old flat
            // API) stop the run by name instead of running Valve's Windows code, which would look for steam.exe.
            std::vector<std::pair<std::string, H>> all = exports;
            PeImage valve;
            if (valve.LoadFromFile(options.client_dll_host_file)) {
                for (const auto& e : valve.Exports()) {
                    if (e.name.empty() || !e.forwarder.empty()) continue;
                    bool served = false;
                    for (const auto& x : exports) served |= (x.first == e.name);
                    if (served) continue;
                    const std::string fn = e.name;
                    all.emplace_back(fn, [fn](HybridCpuState&, X86HybridExecutor& e2) -> bool {
                        if (Log().untranslated.empty()) Log().untranslated = "steamclient.dll!" + fn;
                        std::fprintf(stderr, "[steamclient] export %s has no translation yet (called from 0x%08x): stopping instead of guessing\n",
                                     fn.c_str(), e2.ImportReturnAddress());
                        return false;
                    });
                }
            }
            for (const auto& [name, handler] : all) {
                const uint32_t va = exec.GuestModuleExport(base, name);
                if (va == 0) continue;
                const uint32_t tramp = exec.RegisterSyntheticTrampoline("steamclient.dll!" + name, handler);
                uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
                const uint32_t rel = tramp - (va + 5u);
                std::memcpy(jmp + 1, &rel, 4);
                if (exec.WriteGuestBytes(va, jmp, sizeof(jmp))) ++detoured;
            }
            std::fprintf(stderr, "[steamclient] %s: Valve image at 0x%08x, %zu exports detoured to the native client\n",
                         options.guest_dll_path.c_str(), base, detoured);
            st.hmodule = base;
            Log().client_dll = "valve";
        } else {
            Log().client_error = "steamclient.dll image: " + err;
            Win32Vfs::Instance().MapFile(options.guest_dll_path, std::string());
        }
    }
    if (st.hmodule == 0) {
        st.hmodule = exec.RegisterHostModule(options.guest_dll_path, exports);
        Log().client_dll = "host";
    }
    if (options.app_id != 0) {
        const std::string id = std::to_string(options.app_id);
        setenv("SteamAppId", id.c_str(), 0);
        setenv("SteamGameId", id.c_str(), 0);
    }
    if (!options.injected_library) {
        // SteamAppId / SteamGameId the guest sets reach the native client (it reads the process
        // environment when the pipe connects), like Proton's environment sync.
        for (const char* setter : {"SetEnvironmentVariableA", "SetEnvironmentVariableW"}) {
            auto previous = exec.ImportHandlerFor(setter);
            if (!previous) continue;
            const bool wide = setter[22] == 'W';
            exec.RegisterImportHandler(setter, [previous, wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
                uint32_t name_va = 0, value_va = 0;
                e.ReadGuestU32(cpu.regs[4], name_va);
                e.ReadGuestU32(cpu.regs[4] + 4u, value_va);
                auto read = [&](uint32_t va) {
                    if (!wide) return e.ReadGuestCString(va, 256);
                    std::string s;
                    for (uint32_t i = 0; i < 256; ++i) {
                        uint16_t ch = 0;
                        if (!e.ReadGuestBytes(va + 2u * i, &ch, 2) || ch == 0) break;
                        s.push_back(static_cast<char>(ch & 0x7F));
                    }
                    return s;
                };
                const std::string name = name_va ? read(name_va) : std::string();
                if (name == "SteamAppId" || name == "SteamGameId" || name == "SteamOverlayGameId") {
                    if (value_va) setenv(name.c_str(), read(value_va).c_str(), 1);
                    else unsetenv(name.c_str());
                }
                return previous(cpu, e);
            });
        }
    }
    return st.hmodule;
}

namespace {
bool EnvFlagEnabled(const char* name) {
    const char* v = std::getenv(name);
    return v && v[0] != '\0' && std::strcmp(v, "0") != 0;
}
} // namespace

std::string FindWindowsSteamClientDll(const std::vector<std::string>& extra_bottle_roots) {
    if (!EnvFlagEnabled("MACKY_STEAM_NO_CACHE")) {
        const std::string cached = CachedSteamClientDllPath(false);
        if (IsValidWindowsSteamClientDll(cached, false)) return cached;
    }
    if (!EnvFlagEnabled("MACKY_STEAM_NO_BOTTLES")) {
        const auto drives = sources::FindBottleDriveCs(extra_bottle_roots);
        for (const std::string& dir : sources::FindInBottles(drives, {"Program Files (x86)/Steam", "Program Files/Steam"})) {
            const std::string path = dir + "/steamclient.dll";
            if (IsValidWindowsSteamClientDll(path, false)) return path;
        }
    }
    return {};
}

std::string FindWindowsSteamClient64Dll(const std::vector<std::string>& extra_bottle_roots) {
    if (!EnvFlagEnabled("MACKY_STEAM_NO_CACHE")) {
        const std::string cached = CachedSteamClientDllPath(true);
        if (IsValidWindowsSteamClientDll(cached, true)) return cached;
    }
    if (!EnvFlagEnabled("MACKY_STEAM_NO_BOTTLES")) {
        const auto drives = sources::FindBottleDriveCs(extra_bottle_roots);
        for (const std::string& dir : sources::FindInBottles(drives, {"Program Files (x86)/Steam", "Program Files/Steam"})) {
            const std::string path = dir + "/steamclient64.dll";
            if (IsValidWindowsSteamClientDll(path, true)) return path;
        }
    }
    return {};
}

uint32_t RunningSteamClientPid() {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    if (sysctl(mib, 3, nullptr, &len, nullptr, 0) != 0 || len == 0) return 0u;
    std::vector<uint8_t> buf(len + 16 * sizeof(kinfo_proc));
    len = buf.size();
    if (sysctl(mib, 3, buf.data(), &len, nullptr, 0) != 0) return 0u;
    const size_t n = len / sizeof(kinfo_proc);
    const auto* procs = reinterpret_cast<const kinfo_proc*>(buf.data());
    for (size_t i = 0; i < n; ++i) {
        if (std::strncmp(procs[i].kp_proc.p_comm, "steam_osx", sizeof(procs[i].kp_proc.p_comm)) == 0)
            return static_cast<uint32_t>(procs[i].kp_proc.p_pid);
    }
    return 0u;
}

void SeedGuestSteamRegistry(uint32_t steam_pid, const std::string& client_dll_guest_path) {
    HKEY key = nullptr;
    DWORD disp = 0;
    if (macky::RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key,
                               &disp) != ERROR_SUCCESS)
        return;
    const DWORD pid = steam_pid;
    macky::RegSetValueExA(key, "pid", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&pid), sizeof(pid));
    macky::RegSetValueExA(key, "SteamClientDll", 0, REG_SZ, reinterpret_cast<const BYTE*>(client_dll_guest_path.c_str()),
                          static_cast<DWORD>(client_dll_guest_path.size() + 1));
    macky::RegCloseKey(key);
}

void InstallSteamProcessProbe(X86HybridExecutor& exec, uint32_t steam_pid) {
    if (steam_pid == 0) return;
    constexpr uint32_t kSteamProcessHandle = 0x5E00u; // outside OpenProcess' 0x5000 + (pid & 0xFFF)
    auto open_prev = exec.ImportHandlerFor("OpenProcess");
    exec.RegisterImportHandler("OpenProcess", [open_prev, steam_pid](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t pid = 0;
        e.ReadGuestU32(cpu.regs[4] + 8u, pid);
        if (pid != steam_pid || !open_prev) return open_prev ? open_prev(cpu, e) : false;
        uint32_t a[3]{};
        for (auto& v : a) if (!e.Pop32(cpu, v)) return false;
        cpu.regs[0] = kSteamProcessHandle;
        return true;
    });
    auto exit_prev = exec.ImportHandlerFor("GetExitCodeProcess");
    exec.RegisterImportHandler("GetExitCodeProcess", [exit_prev, steam_pid](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        e.ReadGuestU32(cpu.regs[4], h);
        if (h != kSteamProcessHandle) return exit_prev ? exit_prev(cpu, e) : false;
        uint32_t code_va = 0;
        if (!e.Pop32(cpu, h) || !e.Pop32(cpu, code_va)) return false;
        const bool alive = ::kill(static_cast<pid_t>(steam_pid), 0) == 0 || errno == EPERM;
        if (code_va) e.WriteGuestU32(code_va, alive ? 259u : 0u); // STILL_ACTIVE while steam_osx lives
        cpu.regs[0] = 1u;
        return true;
    });
}

} // namespace macky::steam_bridge
