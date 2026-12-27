// Test isolation of the x64 steam_api64 adapter: with SteamApiOptions::isolation_dir no account write reaches Steam.
// The fake client counts every call on every vtable slot; the slots allowed to be hit are listed here by hand (Itanium
// slots of the SDK headers), not taken from the product's list. A run with isolation off proves the counter sees writes.

#include "macky/steam_bridge/steam_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_steam_api.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace sb = macky::steam_bridge;
namespace fs = std::filesystem;
using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x8000, kOut = kData + 0x9000;
constexpr int kSlots = 128;
constexpr const char* kStorage = "STEAMREMOTESTORAGE_INTERFACE_VERSION016";
constexpr const char* kStats = "STEAMUSERSTATS_INTERFACE_VERSION013";
constexpr const char* kUgc = "STEAMUGC_INTERFACE_VERSION021";

// ---------------------------------------------------------------- fake client: one counting object per interface version
struct Object { void** vtable; std::array<void*, kSlots> vt; std::map<int, int> hits; };
std::map<std::string, Object> g_objects;
std::map<void*, Object*> g_by_this;

template <int N> uint64_t Trip(void* self) { ++g_by_this.at(self)->hits[N]; return 0; }
template <int... N> void FillTrips(Object& o, std::integer_sequence<int, N...>) { ((o.vt[N] = reinterpret_cast<void*>(&Trip<N>)), ...); }

bool Known(const char* n) { return std::strcmp(n, "KILLS") == 0 || std::strcmp(n, "DIST") == 0; }
bool GetStatInt(void* s, const char* n, int32_t* v) { ++g_by_this.at(s)->hits[0]; *v = 7; return Known(n); }
bool GetStatFloat(void* s, const char* n, float* v) { ++g_by_this.at(s)->hits[1]; *v = 1.5f; return Known(n); }
bool GetAchievement(void* s, const char* n, bool* v) { ++g_by_this.at(s)->hits[5]; *v = false; return std::strcmp(n, "ACH_WIN") == 0; }
bool GetQuota(void* s, uint64_t* total, uint64_t* avail) { ++g_by_this.at(s)->hits[20]; *total = 1000; *avail = 1; return true; }
bool True(void*) { return true; }
bool Owns(void*, sb::AppId_t) { return true; }
uint64_t Id(void*) { return 76561198000000001ull; }
sb::AppId_t AppId(void*) { return 1934680; }
int32_t Pipe(void*) { return 7; }
int32_t User(void*, int32_t) { return 3; }

Object* Get(const char* version) {
    auto [it, fresh] = g_objects.try_emplace(version);
    Object& o = it->second;
    if (!fresh) return &o;
    o.vtable = o.vt.data();
    g_by_this[&o] = &o;
    FillTrips(o, std::make_integer_sequence<int, kSlots>{});
    const std::string v = version;
    auto set = [&](int slot, auto fn) { o.vt[static_cast<size_t>(slot)] = reinterpret_cast<void*>(fn); };
    if (v == kStats) { set(0, GetStatInt); set(1, GetStatFloat); set(5, GetAchievement); }
    if (v == kStorage) set(20, GetQuota);
    if (v == "SteamUser023") { set(1, True); set(2, Id); }
    if (v == "STEAMAPPS_INTERFACE_VERSION008") set(6, Owns);
    if (v == "SteamUtils010") set(9, AppId);
    return &o;
}
void* SubInterface(void*, int32_t, int32_t, const char* v) { return Get(v); }
void* UtilsInterface(void*, int32_t, const char* v) { return Get(v); }
void* Create(const char* v, int32_t*) {
    Object* o = Get(v);
    if (std::strcmp(v, "SteamClient021") == 0) {
        o->vt[0] = reinterpret_cast<void*>(Pipe);
        o->vt[1] = reinterpret_cast<void*>(True);
        o->vt[2] = reinterpret_cast<void*>(User);
        o->vt[23] = reinterpret_cast<void*>(True);
        for (int s : {5, 6, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 24, 25, 26, 27, 28, 29, 33, 34, 35, 36, 37, 38})
            o->vt[static_cast<size_t>(s)] = reinterpret_cast<void*>(SubInterface);
        o->vt[9] = reinterpret_cast<void*>(UtilsInterface);
    }
    return o;
}
bool NoCallback(sb::HSteamPipe, sb::CallbackMsg*) { return false; }
void FreeLast(sb::HSteamPipe) {}
bool NoResult(sb::HSteamPipe, sb::SteamAPICall_t, void*, int32_t, int32_t, bool*) { assert(!"a local call reached Steam"); return false; }
sb::ClientLibrary g_lib;

// ---------------------------------------------------------------- guest
struct Seen { int count = 0; std::vector<uint8_t> data; uint64_t call = 0; };
std::map<uint64_t, Seen> g_seen; // guest callback object -> what it received

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::SteamApiAdapter> adapter;
    uint64_t next = kData + 0x100;
    explicit Guest(const std::string& dir, const std::string& isolation, bool invites = false) {
        sb::SteamAPI_Shutdown();
        g_objects.clear(); g_by_this.clear(); g_seen.clear();
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        macky::SteamApiOptions opt;
        opt.config.app_dir = dir;
        opt.config.injected_library = &g_lib;
        opt.config.url_launcher = [](const std::string&) { return false; };
        opt.isolation_dir = isolation;
        opt.isolation_invites = invites;
        adapter = macky::RegisterX64SteamApiShims(ex, opt);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        ex.RegisterImport("t_run", [](X64CpuState&, X64HybridExecutor& e) { Record(e, 0); return true; });
        ex.RegisterImport("t_result", [](X64CpuState&, X64HybridExecutor& e) { assert((e.Arg(2) & 0xFF) == 0); Record(e, e.Arg(3)); return true; });
        ex.RegisterImport("t_size", [](X64CpuState& cpu, X64HybridExecutor&) { cpu.gpr[X64CpuState::RAX] = 152; return true; });
        assert(Fn("SteamAPI_Init", {}) == 1);
    }
    static void Record(X64HybridExecutor& e, uint64_t call) {
        Seen& s = g_seen[e.Arg(0)];
        ++s.count; s.call = call; s.data.assign(152, 0);
        e.ReadMem(e.Arg(1), s.data.data(), 152);
    }
    uint64_t Va(uint64_t va, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(va, a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t Fn(const char* n, std::initializer_list<uint64_t> a) { return Va(ex.AddImportTrampoline("steam_api64.dll", n), a); }
    uint64_t Str(const std::string& s) {
        if (next + s.size() + 16 > kBuf) next = kData + 0x100;
        const uint64_t va = next;
        ex.WriteMem(va, s.c_str(), s.size() + 1);
        next += s.size() + 16;
        return va;
    }
    uint64_t Iface(const char* v) { return Fn("SteamInternal_FindOrCreateUserInterface", {3, Str(v)}); }
    uint64_t M(uint64_t obj, int slot, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t f = 0) {
        uint64_t vt = 0, fn = 0;
        assert(obj && ex.ReadU64(obj, vt) && ex.ReadU64(vt + 8 * static_cast<uint64_t>(slot), fn));
        return Va(fn, {obj, a, b, c, d, f});
    }
    uint64_t Callback(int32_t id) { // CCallbackBase {vtable, flags, id}
        const uint64_t at = next, vt = at + 16;
        next += 64;
        ex.WriteU64(vt, ex.AddImportTrampoline("t.dll", "t_result"));
        ex.WriteU64(vt + 8, ex.AddImportTrampoline("t.dll", "t_run"));
        ex.WriteU64(vt + 16, ex.AddImportTrampoline("t.dll", "t_size"));
        ex.WriteU64(at, vt);
        ex.WriteU64(at + 8, 0);
        ex.WriteU32(at + 12, static_cast<uint32_t>(id));
        return at;
    }
    std::string Bytes(uint64_t va, size_t n) { std::string s(n, 0); assert(ex.ReadMem(va, s.data(), n)); return s; }
};

int Hits(const char* version) { int n = 0; for (auto& h : g_objects[version].hits) n += h.second; return n; }

std::string TempDir() {
    char t[] = "/tmp/macky_x64_iso_XXXXXX";
    assert(mkdtemp(t));
    std::ofstream(fs::path(t) / "steam_appid.txt") << "1934680\n";
    return t;
}

// ---------------------------------------------------------------- tests

// The counter works: without isolation a FileWrite does reach the client.
void TestControl(const std::string& dir) {
    Guest gu(dir, "");
    const uint64_t rs = gu.Iface(kStorage);
    gu.M(rs, 0, gu.Str("a.dat"), kBuf, 4);
    assert(g_objects[kStorage].hits[0] == 1);
}

// Every slot of every interface: only the slots listed here may be hit.
void TestEverySlot(const std::string& dir, const std::string& iso) {
    auto range = [](std::set<int> s, int a, int b) { for (int i = a; i <= b; ++i) s.insert(i); return s; };
    struct Case { const char* version; int slots; std::set<int> allowed; };
    const Case cases[] = {
        {kStorage, 59, {20, 21, 22, 24, 25, 26, 27, 28, 29, 39, 41, 43, 46, 48, 49, 52, 53}},
        {kStats, 44, range(range({0, 1, 5, 8, 10, 11, 13, 14, 15, 16, 17, 18, 19}, 22, 29), 32, 43)},
        {kUgc, 96, range({67, 69, 74, 75, 76, 77, 78, 89, 92, 93}, 0, 43)},
        {"STEAMINVENTORY_INTERFACE_V003", 37, range(range(range({}, 0, 9), 20, 24), 26, 29)},
        {"STEAMSCREENSHOTS_INTERFACE_VERSION003", 9, {3, 7}},
        {"STEAMMUSIC_INTERFACE_VERSION001", 9, {0, 1, 2, 8}},
        {"STEAMMUSICREMOTE_INTERFACE_VERSION001", 32, {2}},
        {"SteamParties002", 12, {0, 1, 2, 4, 5, 11}},
        {"STEAMREMOTEPLAY_INTERFACE_VERSION003", 15, {0, 1, 2, 3, 4, 5, 10}},
        {"STEAMAPPS_INTERFACE_VERSION008", 25, range(range({15}, 0, 11), 17, 23)},
        // Not a single slot of a version without a typed table: nobody knows what its slots do.
        {"STEAMREMOTESTORAGE_INTERFACE_VERSION014", 60, {}},
        {"STEAMREMOTESTORAGE_INTERFACE_VERSION017", 60, {}},
        {"STEAMUSERSTATS_INTERFACE_VERSION012", 50, {}},
        {"STEAMUGC_INTERFACE_VERSION020", 100, {}},
        {"SteamFriends017", 80, {}},
    };
    for (const Case& c : cases) {
        Guest gu(dir, iso);
        const uint64_t p = gu.Iface(c.version);
        const uint64_t sret = kOut;
        g_objects[c.version].hits.clear();
        for (int s = 0; s < c.slots; ++s) gu.M(p, s, sret, sret + 64, 4, sret + 128, 0);
        for (const auto& [slot, n] : g_objects[c.version].hits) {
            if (!c.allowed.count(slot)) { std::fprintf(stderr, "%s native slot %d reached Steam (%d)\n", c.version, slot, n); std::abort(); }
        }
    }
    {   // Account writes of the interfaces that also carry the session.
        struct W { const char* version; std::vector<int> slots; };
        for (const W& w : {W{"SteamFriends018", {27, 28, 29, 30, 31, 32, 41, 42, 47, 52, 53, 56, 60, 61, 62, 63, 71, 72, 73}},
                           W{"SteamUser023", {3, 4, 5, 20, 25, 32}}, W{"SteamMatchMaking009", {2, 3, 16}}, W{"SteamUtils010", {27, 29, 36}},
                           W{"SteamClient021", {3, 7}}}) {
            Guest gu(dir, iso);
            const uint64_t p = std::strcmp(w.version, "SteamClient021") == 0 ? gu.Fn("SteamInternal_CreateInterface", {gu.Str(w.version)}) : gu.Iface(w.version);
            g_objects[w.version].hits.clear();
            for (int s : w.slots) gu.M(p, s, kOut, kOut + 64, 4);
            assert(Hits(w.version) == 0);
        }
    }
    std::printf("[x64_steam_isolation] every slot of 15 interface versions checked\n");
}

// The other ways to the interface: ISteamClient::GetISteamRemoteStorage / UserStats / UGC and GetISteamGenericInterface.
void TestRoutes(const std::string& dir, const std::string& iso) {
    Guest gu(dir, iso);
    const uint64_t client = gu.Fn("SteamInternal_CreateInterface", {gu.Str("SteamClient021")});
    const uint64_t rs = gu.M(client, 17, 3, 7, gu.Str(kStorage));
    assert(rs && gu.M(rs, 0, gu.Str("route.dat"), kBuf, 4) == 1 && gu.M(rs, 6, gu.Str("route.dat")) == 1);
    const uint64_t old = gu.M(client, 17, 3, 7, gu.Str("STEAMREMOTESTORAGE_INTERFACE_VERSION014"));
    assert(old && gu.M(old, 0, gu.Str("route.dat"), kBuf, 4) == 0);
    gu.M(gu.M(client, 13, 3, 7, gu.Str(kStats)), 9);
    gu.M(gu.M(client, 26, 3, 7, gu.Str(kUgc)), 72, 1234);
    assert(gu.M(client, 12, 3, 7, gu.Str(kStorage)) == 0); // void* of an unnamed type: the adapter never returns it
    const uint64_t direct = gu.Fn("SteamInternal_CreateInterface", {gu.Str(kStorage)});
    assert(gu.M(direct, 0, gu.Str("route.dat"), kBuf, 4) == 1 && gu.M(direct, 6, gu.Str("route.dat")) == 1);
    assert(Hits(kStorage) == 0 && Hits("STEAMREMOTESTORAGE_INTERFACE_VERSION014") == 0 && Hits(kStats) == 0 && Hits(kUgc) == 0);
}

void TestStorage(const std::string& dir, const std::string& iso) {
    Guest gu(dir, iso);
    const uint64_t rs = gu.Iface(kStorage);
    auto name = [&] { return gu.Str("users@UserProfile.xml"); };
    // Starts empty, whatever the account has.
    assert(gu.M(rs, 18) == 0 && gu.M(rs, 13, name()) == 0 && gu.M(rs, 15, name()) == 0 && gu.M(rs, 1, name(), kOut, 16) == 0);
    gu.ex.WriteMem(kBuf, "hello world", 11);
    assert(gu.M(rs, 0, name(), kBuf, 11) == 1);
    assert(gu.M(rs, 13, name()) == 1 && gu.M(rs, 14, name()) == 1 && gu.M(rs, 15, name()) == 11);
    assert(gu.M(rs, 1, name(), kOut, 5) == 5 && gu.Bytes(kOut, 5) == "hello");
    assert(gu.M(rs, 1, name(), kOut, 100) == 11 && gu.Bytes(kOut, 11) == "hello world");
    const uint64_t t = gu.M(rs, 16, name());
    assert(t + 60 > static_cast<uint64_t>(std::time(nullptr)) && t <= static_cast<uint64_t>(std::time(nullptr)) + 1);
    // Bad arguments; a name cannot leave the folder.
    assert(gu.M(rs, 0, name(), kBuf, 0xFFFFFFFF) == 0 && gu.M(rs, 0, gu.Str(""), kBuf, 1) == 0 && gu.M(rs, 0, name(), 0x10, 4) == 0);
    assert(gu.M(rs, 0, gu.Str("../../escape.txt"), kBuf, 2) == 1 && !fs::exists(fs::path(iso).parent_path() / "escape.txt"));
    assert(gu.M(rs, 18) == 2);
    gu.ex.WriteU32(kOut, 0);
    assert(gu.ex.ReadCString(gu.M(rs, 19, 0, kOut)) == "../../escape.txt" && gu.Bytes(kOut, 1)[0] == 2);
    assert(gu.ex.ReadCString(gu.M(rs, 19, 1, kOut)) == "users@UserProfile.xml" && gu.ex.ReadCString(gu.M(rs, 19, 2, kOut)).empty());
    // Quota: the account's total, minus the local files.
    uint64_t total = 0, avail = 0;
    assert(gu.M(rs, 20, kOut, kOut + 8) == 1 && gu.ex.ReadU64(kOut, total) && gu.ex.ReadU64(kOut + 8, avail) && total == 1000 && avail == 987);
    assert(gu.M(rs, 6, gu.Str("../../escape.txt")) == 1 && gu.M(rs, 6, gu.Str("../../escape.txt")) == 0);
    // Streams.
    uint64_t h = gu.M(rs, 9, gu.Str("s.bin"));
    assert(gu.M(rs, 10, h, kBuf, 5) == 1 && gu.M(rs, 10, h, kBuf + 5, 6) == 1 && gu.M(rs, 13, gu.Str("s.bin")) == 0);
    assert(gu.M(rs, 11, h) == 1 && gu.M(rs, 11, h) == 0 && gu.M(rs, 15, gu.Str("s.bin")) == 11);
    h = gu.M(rs, 9, gu.Str("c.bin"));
    assert(gu.M(rs, 10, h, kBuf, 5) == 1 && gu.M(rs, 12, h) == 1 && gu.M(rs, 13, gu.Str("c.bin")) == 0);
    // Forget, platforms, batch, cloud switch, and what has no local equivalent.
    assert(gu.M(rs, 5, gu.Str("s.bin")) == 1 && gu.M(rs, 14, gu.Str("s.bin")) == 0 && gu.M(rs, 13, gu.Str("s.bin")) == 1);
    assert(gu.M(rs, 17, name()) == 0xFFFFFFFF && gu.M(rs, 8, name(), 2) == 1 && gu.M(rs, 17, name()) == 2);
    assert(gu.M(rs, 57) == 1 && gu.M(rs, 57) == 0 && gu.M(rs, 58) == 1 && gu.M(rs, 58) == 0);
    gu.M(rs, 23, 0);
    assert(gu.M(rs, 22) == 0);
    assert(gu.M(rs, 7, name()) == 0 && gu.M(rs, 31, 5) == ~0ull && gu.M(rs, 42, 5) == 0);
    // Asynchronous write and read, delivered by SteamAPI_RunCallbacks and pollable through ISteamUtils.
    const uint64_t utils = gu.Iface("SteamUtils010");
    const uint64_t w = gu.M(rs, 2, gu.Str("async.dat"), kBuf, 11), cw = gu.Callback(1331);
    assert(w && gu.M(utils, 11, w, kOut) == 1);
    gu.Fn("SteamAPI_RegisterCallResult", {cw, w});
    assert(g_seen[cw].count == 0);
    gu.Fn("SteamAPI_RunCallbacks", {});
    assert(g_seen[cw].count == 1 && g_seen[cw].call == w && g_seen[cw].data[0] == 1);
    gu.Fn("SteamAPI_RunCallbacks", {});
    assert(g_seen[cw].count == 1);
    const uint64_t r = gu.M(rs, 3, gu.Str("async.dat"), 6, 100), cr = gu.Callback(1332);
    gu.Fn("SteamAPI_RegisterCallResult", {cr, r});
    gu.Fn("SteamAPI_RunCallbacks", {});
    uint32_t off = 0, got = 0;
    std::memcpy(&off, &g_seen[cr].data[12], 4); std::memcpy(&got, &g_seen[cr].data[16], 4);
    assert(g_seen[cr].count == 1 && off == 6 && got == 5);
    assert(gu.M(rs, 4, r, kOut, 4) == 0 && gu.M(rs, 4, r, kOut, 5) == 1 && gu.Bytes(kOut, 5) == "world" && gu.M(rs, 4, r, kOut, 5) == 0);
    const uint64_t r2 = gu.M(rs, 3, gu.Str("async.dat"), 0, 5), c2 = gu.Callback(1332); // cancelled before delivery
    gu.Fn("SteamAPI_RegisterCallResult", {c2, r2});
    gu.Fn("SteamAPI_UnregisterCallResult", {c2, r2});
    gu.Fn("SteamAPI_RunCallbacks", {});
    assert(g_seen[c2].count == 0 && gu.M(utils, 13, r2, kOut, 24, 1332, kOut + 32) == 1 && gu.M(utils, 11, r2, kOut) == 0);
    assert(gu.M(rs, 3, gu.Str("missing"), 0, 5) == 0);
    for (const auto& [slot, n] : g_objects[kStorage].hits) assert(slot == 20 && n == 1); // only GetQuota
    // The next run finds the files.
    Guest again(dir, iso);
    const uint64_t rs2 = again.Iface(kStorage);
    assert(again.M(rs2, 15, again.Str("users@UserProfile.xml")) == 11 && Hits(kStorage) == 0);
    std::printf("[x64_steam_isolation] remote storage ok\n");
}

void TestStats(const std::string& dir, const std::string& iso) {
    {
        Guest gu(dir, iso);
        const uint64_t st = gu.Iface(kStats);
        const uint64_t stored = gu.Callback(0), ach = gu.Callback(0);
        gu.Fn("SteamAPI_RegisterCallback", {stored, 1101});
        gu.Fn("SteamAPI_RegisterCallback", {ach, 1103});
        uint32_t v = 0;
        assert(gu.M(st, 1, gu.Str("KILLS"), kOut) == 1 && gu.ex.ReadU32(kOut, v) && v == 7); // real value
        assert(gu.M(st, 3, gu.Str("KILLS"), 42) == 1 && gu.M(st, 1, gu.Str("KILLS"), kOut) == 1 && gu.ex.ReadU32(kOut, v) && v == 42);
        assert(gu.M(st, 3, gu.Str("NOPE"), 1) == 0 && gu.M(st, 2, gu.Str("DIST")) == 1);
        assert(gu.M(st, 6, gu.Str("NOPE")) == 0 && gu.M(st, 6, gu.Str("ACH_WIN")) == 1);
        assert(gu.M(st, 5, gu.Str("ACH_WIN"), kOut) == 1 && gu.Bytes(kOut, 1)[0] == 1);
        assert(gu.M(st, 8, gu.Str("ACH_WIN"), kOut, kOut + 4) == 1 && gu.ex.ReadU32(kOut + 4, v) && v != 0);
        gu.Fn("SteamAPI_RunCallbacks", {});
        assert(g_seen[stored].count == 0);
        assert(gu.M(st, 9) == 1);
        gu.Fn("SteamAPI_RunCallbacks", {});
        uint32_t app = 0;
        std::memcpy(&app, g_seen[stored].data.data(), 4);
        assert(g_seen[stored].count == 1 && app == 1934680 && g_seen[stored].data[8] == 1);
        assert(g_seen[ach].count == 1 && std::strcmp(reinterpret_cast<char*>(&g_seen[ach].data[9]), "ACH_WIN") == 0);
        assert(gu.M(st, 30, 1, 1, 100) == 0 && gu.M(st, 21, gu.Str("board"), 1, 1) == 0); // leaderboards
        for (const auto& h : g_objects[kStats].hits) assert(h.first == 0 || h.first == 1 || h.first == 5);
    }
    {   // Kept for the next run; ResetAllStats hides the real values too.
        Guest gu(dir, iso);
        const uint64_t st = gu.Iface(kStats);
        uint32_t v = 0;
        assert(gu.M(st, 1, gu.Str("KILLS"), kOut) == 1 && gu.ex.ReadU32(kOut, v) && v == 42);
        assert(gu.M(st, 5, gu.Str("ACH_WIN"), kOut) == 1 && gu.Bytes(kOut, 1)[0] == 1);
        assert(gu.M(st, 20, 1) == 1 && gu.M(st, 1, gu.Str("KILLS"), kOut) == 1 && gu.ex.ReadU32(kOut, v) && v == 0);
        assert(gu.M(st, 5, gu.Str("ACH_WIN"), kOut) == 1 && gu.Bytes(kOut, 1)[0] == 0);
        for (const auto& h : g_objects[kStats].hits) assert(h.first == 0 || h.first == 1 || h.first == 5);
    }
    std::printf("[x64_steam_isolation] stats and achievements ok\n");
}

// License and login are the client's answer, isolated or not.
void TestSessionIsReal(const std::string& dir, const std::string& iso) {
    Guest gu(dir, iso);
    const uint64_t apps = gu.Iface("STEAMAPPS_INTERFACE_VERSION008"), user = gu.Iface("SteamUser023");
    assert(gu.M(apps, 6, 1934680) == 1);
    g_objects["STEAMAPPS_INTERFACE_VERSION008"].vt[6] = reinterpret_cast<void*>(&Trip<6>); // answers false
    assert(gu.M(apps, 6, 1934680) == 0 && Hits("STEAMAPPS_INTERFACE_VERSION008") == 1);
    assert(gu.M(user, 1) == 1);
    gu.M(user, 13, kOut, 64, kOut + 64);
    assert(g_objects["SteamUser023"].hits[13] == 1); // GetAuthSessionTicket
}

// The player's app: an invitation reaches Steam, and no other write does because of it.
void TestInvites(const std::string& dir, const std::string& iso) {
    Guest gu(dir, iso, true);
    const uint64_t mm = gu.Iface("SteamMatchMaking009"), fr = gu.Iface("SteamFriends018");
    g_objects["SteamMatchMaking009"].hits.clear();
    g_objects["SteamFriends018"].hits.clear();
    gu.M(mm, 16, 0x18600000000001ull, 0x110000100000001ull);
    assert(g_objects["SteamMatchMaking009"].hits[16] == 1);
    gu.M(mm, 2, kOut, kOut + 64, 4);
    gu.M(gu.Iface(kStorage), 0, gu.Str("a.dat"), kBuf, 4);
    for (int s : {41, 42, 47, 52, 53}) gu.M(fr, s, kOut, kOut + 64, 4);
    assert(Hits("SteamMatchMaking009") == 1 && Hits("SteamFriends018") == 0 && Hits(kStorage) == 0);
}

} // namespace

int main() {
    g_lib.create_interface = Create;
    g_lib.get_callback = NoCallback;
    g_lib.free_last_callback = FreeLast;
    g_lib.get_api_call_result = NoResult;
    unsetenv("SteamAppId");
    const std::string dir = TempDir();
    TestControl(dir);
    TestEverySlot(dir, dir + "/iso_slots");
    TestRoutes(dir, dir + "/iso_routes");
    TestStorage(dir, dir + "/iso_storage");
    TestStats(dir, dir + "/iso_stats");
    TestSessionIsReal(dir, dir + "/iso_session");
    TestInvites(dir, dir + "/iso_invites");
    sb::SteamAPI_Shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf("[x64_steam_isolation] all ok\n");
    return 0;
}
