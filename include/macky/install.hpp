// Installing the player's own copy of a game: copy it next to the player's other games, resume after a
// quit, a full disk or an unplugged one, and uninstall. Generic: the game says what to copy and where.
//
// The original is only read. The copy lives in a folder this module creates and marks (kMarkerName), and
// nothing but a marked folder is ever deleted, so a wrong path can never erase something of the player.
//
// Resume needs no state of its own: every file is written as <name>.macky-part and renamed when complete,
// so a file that exists with the right size is done. On the same APFS volume the copy is a clone: it takes
// moments and no space until one of the two changes.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::install {

constexpr const char* kMarkerName = ".macky-install";

struct FileEntry {
    std::string path;    // relative to the root, with '/'
    uint64_t size = 0;
};

struct Tree {
    std::vector<FileEntry> files;     // sorted by path
    uint64_t bytes = 0;
};
// Every regular file under `root`. Links are not followed and not listed (a link could point outside);
// neither are macOS's own files (.DS_Store, the "._name" ones it leaves on exFAT) and the leftovers of a copy. false: `root` cannot be read.
bool ListTree(const std::string& root, Tree* out);

enum class Result {
    Ok,
    Cancelled,
    SourceMissing,   // the original went away (unplugged disk, ejected disc)
    DestMissing,     // the destination disk went away
    NoSpace,
    NotOurs,         // the destination exists, has files and is not a copy of ours of this game
    NotWritable,
    ReadError,       // one file of the original cannot be read; Progress::current says which
    WriteError,
};
const char* ResultName(Result r);  // "ok", "cancelled", "source_missing"...: stable, for the launcher

struct Progress {
    uint64_t done = 0, total = 0;  // bytes, the ones of an earlier attempt included
    std::string current;           // relative path
};
using ProgressFn = std::function<bool(const Progress&)>;  // false = stop; about ten times per second

struct Marker {
    std::string game_id;   // "sims2-mac"
    std::string source;    // "steam", "ea", "disc", "pc": the game's own words
    std::string origin;    // where it was copied from
    bool complete = false;
};
bool ReadMarker(const std::string& dest, Marker* out);
bool WriteMarker(const std::string& dest, const Marker& marker);

// Free bytes for a file of the user in the volume of `path` (or of its nearest existing parent).
uint64_t FreeSpace(const std::string& path);
// Whether CopyGame could use `dest`: missing, empty, or ours. Creates nothing.
Result CheckDestination(const std::string& dest, const std::string& game_id);

// Copies `source` into `dest`. Call it again after any failure: it goes on from there.
Result CopyGame(const std::string& source, const std::string& dest, Marker marker, const ProgressFn& progress = nullptr);
// Moves `source` into `dest` (for what came out of a .zip, which nobody needs afterwards): on the same volume, a
// missing or empty `dest` and no links inside, it is one rename and nothing is written twice. Anything else (another
// volume, links, a half copy to resume) falls back to CopyGame, and `source` stays where it is.
Result MoveGame(const std::string& source, const std::string& dest, Marker marker, const ProgressFn& progress = {});
// Deletes `dest`, only with a marker of `game_id`.
Result RemoveGame(const std::string& dest, const std::string& game_id);

} // namespace macky::install
