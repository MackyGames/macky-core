// Is this copy one we can play? Asked before anything is copied or translated, and again on every launch: a store
// updates its games on its own. The game says what it needs; the texts for people are the launcher's.
#pragma once

#include "macky/game_sources.hpp"
#include "macky/step_list.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::copies {

struct Version {
    std::string exe_sha256;
    uint64_t store_build = 0;  // Steam's buildid, 0 = not from there
};
// Lines of <repo>/data/exe_sha256.txt: "<sha256> [<edition> [<exe>]]  # comment"; "build=<n>" anywhere gives the buildid.
std::vector<Version> ParseVersions(const std::string& text);

struct Rules {
    std::string exe;                  // "AoMRT_s.exe", relative to the root
    std::vector<std::string> needed;  // other files without which it is not whole
    std::vector<Version> versions;    // tested; empty = any
    uint32_t steam_app = 0;
};

enum class State {
    Ok,
    Missing,      // no copy of the game there, or its disk is not connected
    Incomplete,   // the exe is there and something else is not
    Updating,     // Steam has not finished with it
    TooOld,       // the store has a newer one: update it there
    TooNew,       // newer than what this app knows: update the app
    Unsupported,  // another version, and nothing says whether it is older or newer
};
const char* StateName(State s);  // "copy_missing", "copy_incomplete", "copy_updating"...: the step's error code

struct Report {
    State state = State::Missing;
    std::string root, exe_sha256, detail;  // detail: the file that is missing
    uint64_t store_build = 0;
};
Report Check(const std::string& root, const Rules& rules, const sources::SteamApp* steam = nullptr);
// The same, looking for it in every Steam library of this Mac.
Report FindInSteam(const Rules& rules, const std::string& steam_root = sources::DefaultSteamRoot());

// Disk space, added up per volume: two needs may land on the same one.
struct Need {
    std::string path;
    uint64_t bytes = 0;
};
struct Shortage {
    std::string path;       // "" = there is room
    uint64_t missing = 0;
};
Shortage CheckSpace(const std::vector<Need>& needs, const std::function<uint64_t(const std::string&)>& free = nullptr);

// "copy" as a step for a game that is played from where its store put it: nothing is copied. `find` runs every time;
// `space` is asked only when it has something to do. Errors: StateName(...) and no_space (detail = MB missing).
steps::Step InPlaceStep(std::function<Report()> find, std::function<std::vector<Need>()> space);

} // namespace macky::copies
