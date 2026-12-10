#pragma once

// What every game's main() needs before the emulator starts, taken from sims2-mac (2026-12-09) so each game
// stops copying it: the per-user launch.cfg, the state folder, per-exe file names, an atomic file write and the
// open-file limit. Pure C++17 (no SDL, no Win32 types).
//
//   ~/Library/Application Support/MackyGames/<GameId>/launch.cfg
//   exe=/path/to/Game.exe
//   native_module=/path/to/module.dylib
//   dev_console=1        View > Consola de desarrollo (same as MACKY_DEV_CONSOLE=1)
//   coverage=1           record code coverage without MACKY_COVERAGE
//   cache_url=           base URL of the shared-cache Worker (empty = sharing off)
//   semilla_url=         base URL of the signed seed package
//   pantalla_completa=1  start in native full screen (0 = window; unset = as at the last normal exit)
// Empty lines and lines starting with '#' are ignored; a leading "~/" expands to $HOME. Keys a game adds for
// itself land in `extra`.
//
// Command line (ApplyLaunchArgs; wins over launch.cfg):
//   --exe <path>  --native-module <path|none>  --no-native-module  --no-prepare  --max-steps <n>
// Anything else lands in `unknown_args`, in order, for the game's own flags (--smoke-test, --skip-intro...).

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace macky::game {

struct LaunchConfig {
    std::string exe;
    std::string native_module;
    bool dev_console = false;
    bool coverage = false;
    std::string cache_url;
    std::string semilla_url;
    int pantalla_completa = -1; // 1 / 0, -1 unset
    std::map<std::string, std::string> extra; // any other key=value, for the game

    // Command line only.
    bool no_native_module = false; // --no-native-module / --native-module none: interpreter only
    bool no_prepare = false;       // --no-prepare: skip "Preparing the game" (same as MACKY_PREPARE=0)
    uint64_t max_steps = 0;        // --max-steps <n>; 0 = no override
    std::vector<std::string> unknown_args; // argv entries not taken above, in order, for the game
};

// $HOME, or /tmp when unset.
std::string HomeDir();

// <home>/Library/Application Support/MackyGames/<game_id> (not created).
std::string StateDir(const std::string& home, const std::string& game_id);

// Reads launch.cfg; a missing file gives the defaults.
LaunchConfig ReadLaunchConfig(const std::string& path, const std::string& home);

// Applies argv (argv[0] skipped) over `cfg`: command-line values replace launch.cfg ones, and
// --no-native-module (or --native-module none) also clears a native_module= from launch.cfg.
void ApplyLaunchArgs(LaunchConfig& cfg, int argc, const char* const* argv);

// ReadLaunchConfig(path, home) then ApplyLaunchArgs(argc, argv).
LaunchConfig ReadLaunch(const std::string& path, const std::string& home, int argc, const char* const* argv);

// File name for one exe: "<base>-<first 16 hex of its SHA-256><ext>" ("<base><ext>" when the hash is unknown).
// Coverage folders and native modules are per exe, so two copies of a game never share them.
std::string PerExeName(const std::string& base, const std::string& ext, const std::string& exe_sha256);

// Writes `data` to `path` through <path>.tmp + fsync + rename, keeping the previous file as <path>.bak.
bool WriteFileAtomic(const std::string& path, const std::string& data);

// macOS starts processes with 256 descriptors; games open hundreds of archives and CreateFile would fail
// silently. Raises the soft limit to min(hard, 10240) and logs one line with `log_tag` ("[TheSims2]").
void RaiseOpenFileLimit(const std::string& log_tag);

} // namespace macky::game
