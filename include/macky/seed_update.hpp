// Signed seed packages: how the pipeline list and the coverage map the maintainers merged from
// testers' shared cache come back to every player without reinstalling the app.
//
// A package (per game and exe) is a few flat files, the same on every source; a game has the ones it needs:
//   version.json       {"format":1,"game_id","exe_sha256","version":N,"date","files":{name:sha256}}
//   version.json.sig   Ed25519 signature (128 hex chars) over the exact bytes of version.json
//   pso_manifest.tsv   P2 lines (hashes + state, no game bytes)
//   pso_list_d3d12.tsv D1 lines, the same for Direct3D 12
//   exec.bin.gz        coverage bitmap, gzip
//   edges.txt.gz       "kind from to" arrival edges, gzip
// Source: the game's own repo on GitHub, one release per exe with a fixed tag (kGitHubSeedUrl), where the
// daily cache-import workflow publishes. Another source = another base URL, with the same format and signature
// (the Worker still serves <worker>/v1/seed/{game_id}/{exe_sha256}/ from R2, for tests).
// The app only downloads: it sends nothing beyond asking for the files, so it runs without consent.
// The public key lives in the app; the private one stays with the maintainers, outside the repo.
// ApplyPackage / BuildPackage are plain C++ (no network) and unit tested.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace macky::seed {

constexpr int kFormat = 1;
constexpr const char* kVersionFile = "version.json";
constexpr const char* kSigFile = "version.json.sig";
constexpr const char* kPsoFile = "pso_manifest.tsv";
constexpr const char* kPsoD3D12File = "pso_list_d3d12.tsv";
constexpr const char* kExecFile = "exec.bin.gz";
constexpr const char* kEdgesFile = "edges.txt.gz";

// game_id is the name of the game's repo.
constexpr const char* kGitHubSeedUrl = "https://github.com/MackyGames/{game_id}/releases/download/seed-{exe_sha12}/";
// Fills in {game_id}, {exe_sha256} and {exe_sha12} (its first 12 characters) and makes it end with '/'. "" stays "".
std::string ExpandSeedUrl(std::string url, const std::string& game_id, const std::string& exe_sha256);

struct Config {
    std::string game_id;
    std::string exe_sha256;       // this install's exe: a package for another exe is rejected
    std::string state_dir;        // <Application Support>/MackyGames/<Game>: seed_version + sent state
    std::string shader_cache_dir; // pso_user.tsv / pso_user_d3d12.tsv receive the seed's new lines
    std::string coverage_dir;     // exec.bin / edges.txt receive the seed's coverage (empty: skip)
    std::string base_url;         // ends with '/'; files are base_url + name
    std::string public_key_hex;   // 64 hex chars; empty = seed updates disabled
};

enum class Status { Applied, UpToDate, Rejected, NetworkError, Disabled };

struct Result {
    Status status = Status::Disabled;
    std::string message;
    uint64_t version = 0;
    uint32_t pso_added = 0;
    uint64_t addrs_added = 0;
    uint64_t edges_added = 0;
    bool recompile = false; // new coverage: the native module should be rebuilt (hook for "Preparing the game")
};

// Parses version.json (strict: unknown keys rejected). Fills what it finds.
struct Manifest {
    int format = 0;
    std::string game_id, exe_sha256, date;
    uint64_t version = 0;
    std::map<std::string, std::string> files; // name -> sha256
};
bool ParseManifest(const std::string& json, Manifest* out, std::string* error);

// Verifies and applies a package held in memory (keys: the file names). Order of checks:
// signature, manifest, game/exe, version (monotonic), every file's sha256, pipeline lines and coverage
// validity; only then it writes. Applying twice changes nothing (idempotent union).
Result ApplyPackage(const Config& cfg, const std::map<std::string, std::string>& files);

// Downloads version.json + .sig, stops early when the version is not newer, then the rest, then
// ApplyPackage. `get` returns false on any network error (the app goes on with what it has).
using HttpGet = std::function<bool(const std::string& url, std::string* body)>;
Result Update(const Config& cfg, const HttpGet& get);

// Local seed version (0 if never applied) and the "recompile the native module" flag file.
uint64_t LocalVersion(const std::string& state_dir);
bool RecompileFlagSet(const std::string& state_dir);
void ClearRecompileFlag(const std::string& state_dir);

// Publishing side (tools/seed.cpp): builds the files from the game's data/ content and signs
// version.json with `seed_hex` (64 hex chars, the private seed). Empty map + error on bad input.
std::map<std::string, std::string> BuildPackage(const std::string& game_id, const std::string& exe_sha256, uint64_t version,
                                                const std::string& date, const std::string& pso_text, const std::string& exec_bin,
                                                const std::string& edges_text, const std::string& seed_hex, std::string* error,
                                                const std::string& pso_d3d12_text = "");

// Background update at app start (thread, short timeouts, logs the outcome to stderr). Defined in shared_cache.mm.
void StartBackgroundUpdate(const Config& cfg, std::function<void(const Result&)> on_done = nullptr);
HttpGet HttpGetter(double timeout_seconds = 6.0);

}  // namespace macky::seed
