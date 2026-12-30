#pragma once

// TEST ISOLATION for the x64 steam_api64 adapter. Not product behavior: a shipped game talks to the real Steam.
//
// A development run signs in to the developer's own Steam account, so an unfiltered proxy uploads test saves to the real
// Steam Cloud and can unlock achievements, move stats or publish items. With SteamApiOptions::isolation_dir set:
//   - only the methods listed as reads or session calls (x64_steam_isolation.cpp, kForward) reach the native client;
//     anything else, a method added later and an interface version without a list included, stops here (fails closed);
//   - ISteamRemoteStorage files live in <isolation_dir>/remote, which starts empty: writes, streams, deletes and reads;
//   - ISteamUserStats changes are an overlay over the real values, kept in <isolation_dir>/stats.txt by StoreStats;
//   - other writes (Workshop, leaderboards, inventory, screenshots, favorites, DLC installs...) return the SDK's failure
//     value and log one line.
// A person who plays with isolation on may still invite friends to a lobby: SteamApiOptions::isolation_invites.
// License and login stay real: Init, BIsSubscribedApp, BLoggedOn and the auth tickets are forwarded, never answered here.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace macky {

class SteamIsolation {
public:
    explicit SteamIsolation(std::string dir, bool invites = false);

    struct Result {
        bool forward = false;       // the caller forwards the call to the native client
        uint64_t value = 0;         // otherwise: rax
        const char* text = nullptr; // ... or a const char* to copy into the guest (stable for the life of this object)
    };
    // One call of `method` (nullptr: version with no typed table) on an interface of `version`; native_slot is its Itanium slot.
    Result Call(const std::string& version, const char* method, int native_slot, X64CpuState& cpu, X64HybridExecutor& e, void* native);
    // After a forwarded ISteamRemoteStorage::GetQuota: the free space is what the local files leave.
    void FixQuota(X64HybridExecutor& e);

    // Asynchronous results produced here instead of by Steam, delivered by SteamAPI_RunCallbacks.
    struct Message { int32_t callback_id = 0; std::vector<uint8_t> data; };
    static bool IsLocalCall(uint64_t call);
    std::optional<Message> TakeCallResult(uint64_t call);
    std::vector<Message> TakeBroadcasts();

private:
    struct Stream { std::string name; std::vector<uint8_t> data; };
    struct Achievement { bool achieved = false; uint32_t time = 0; };

    std::optional<Result> Storage(const std::string& m, X64HybridExecutor& e);
    std::optional<Result> Stats(const std::string& m, X64CpuState& cpu, X64HybridExecutor& e, void* native, int native_slot);
    std::optional<Result> Utils(const std::string& m, X64HybridExecutor& e);
    std::string HostPath(const std::string& name) const;
    bool Write(const std::string& name, const std::vector<uint8_t>& data);
    std::optional<std::vector<uint8_t>> Read(const std::string& name) const;
    std::vector<std::pair<std::string, uint64_t>> List() const;
    uint64_t NewCall(int32_t id, std::vector<uint8_t> data);
    void LoadStats();
    bool SaveStats() const;

    std::string root_, files_;
    const bool invites_; // SteamApiOptions::isolation_invites
    std::mutex mu_;
    std::set<std::string> logged_, names_, forgotten_;
    std::map<std::string, uint32_t> platforms_;
    std::optional<bool> cloud_enabled_;
    bool batch_ = false;
    uint64_t next_ = 0;
    std::map<uint64_t, Stream> streams_;
    std::map<uint64_t, Message> calls_;
    std::map<uint64_t, std::vector<uint8_t>> reads_;
    std::vector<Message> broadcasts_;
    std::map<std::string, int32_t> ints_;
    std::map<std::string, float> floats_;
    std::map<std::string, Achievement> achievements_;
    std::set<std::string> unstored_;
    bool reset_stats_ = false, reset_achievements_ = false;
};

} // namespace macky
