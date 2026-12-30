// What every launcher's helper answers the same way (docs/launcher.md, "A launcher for another game").
#pragma once

#include "macky/diag_export.hpp"
#include "macky/step_list.hpp"

#include <string>
#include <vector>

namespace macky::helper {

// "texts": {"result":"text","key":...,"value":...} for every key with one of `prefixes`, English where the language
// has none, then {"result":"system_language",...} and one {"result":"language",...} per language of the game.
struct TextsOptions {
    std::vector<std::string> folders;    // Resources/locale/macky, Resources/locale
    std::vector<std::string> prefixes;   // "macky.launcher.", "sims2.launcher."
    std::string language;                // the one in use
    std::vector<std::string> supported;  // the game's
};
int Texts(steps::Writer& out, const TextsOptions& options);

// "tools" as a step: Apple's Command Line Tools are there. It never installs anything by itself: error tools_missing,
// and "install_tools" opens Apple's installer when the player asks for it.
steps::Step ToolsStep();
int InstallTools(steps::Writer& out);

// "steam_client" as a step: ensures Valve's official signed Windows steamclient.dll (and steamclient64.dll when
// require_64bit is true) is available locally, downloading it from Valve's public Steam client CDN when missing.
steps::Step SteamClientStep(bool require_64bit = false);

// Runs a program of the app as (part of) a step: its own process group, `extra_env` ("NAME=value") over this
// process's, output to `log`. A stop ends it with SIGTERM, and with SIGKILL after 10 s. Returns the exit status, -1 =
// it could not start or a signal ended it. `tick` is called about five times per second.
int RunProgram(const std::vector<std::string>& argv, const std::vector<std::string>& extra_env, const std::string& log,
               const std::function<void()>& tick = {});

// What a launcher remembers: <state>/launcher.cfg, "key=value" lines ("root", "setup", "log"...). "" = not there.
std::string Value(const std::string& state_dir, const std::string& key);
bool SetValue(const std::string& state_dir, const std::string& key, const std::string& value);

// "play" becomes the game, so its exit status is the game's; these two say that it did not even start.
enum class PlayRefused { NotReady = 75, StoreClosed = 76 };

// "report": a .zip with the last log, without names or paths, and what the diagnostic export has. Before the first
// start there is only the log and this Mac.
int Report(steps::Writer& out, const diag::Options& options, const std::string& zip);

} // namespace macky::helper
