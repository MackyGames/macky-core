#pragma once

// The "Preparing the game" screen over macky::prepare (prepare.hpp), taken from sims2-mac (2026-12-09). It
// resolves the helper and the coverage inside the .app, evaluates, shows progress only when the game has to wait
// (first run: Space = play now, slower), explains and offers `xcode-select --install` without the Command Line
// Tools, and starts the background build when an older module still works. Honors MACKY_PREPARE=0 and
// MACKY_RECOMP=<path> (a macky_recomp outside the bundle). The game supplies only what is its own: its id, the
// recompiler's extra arguments and how to draw one boot-screen frame.

#include "macky/boot_screen.hpp"
#include "macky/prepare.hpp"

#include <functional>
#include <string>
#include <vector>

struct SDL_Window;

namespace macky::prepare {

struct ScreenParams {
    std::string game_id;                 // "TheSims2"
    std::string log_tag = "[macky]";
    std::string exe_path;
    std::string state_dir;               // ~/Library/Application Support/MackyGames/<GameId>
    std::string local_coverage_dir;      // where the recorder and the seed write coverage
    std::string module_path;             // "" = <state_dir>/<game_id>_native.dylib
    std::vector<std::string> recomp_args; // e.g. {"--lift-section", ".securom"}
    // Lift the whole program statically without requiring coverage (e.g. a clean/no-DRM copy from a .zip).
    bool whole_program = false;
    // Decrypted-code snapshot of a protected exe (image_snapshot.hpp): the module is lifted from it and its image
    // hash is the decrypted one; recomp_args is replaced by --image-snapshot --static (nobody has coverage of
    // code that only exists on this Mac: the whole program is lifted). "" = the exe's own bytes.
    std::string image_snapshot;
    std::function<void(const boot_screen::State&)> draw; // draws one frame of the boot screen
    // The game's single bar: this screen is its stage `plan_stage`. Null = the bar shows only this build.
    progress::Plan* plan = nullptr;
    std::string plan_stage = "native";
    // The count goes on the status line, the second line is left to the game, and nothing offers to skip the build.
    // Without the Command Line Tools there is nothing to build: that screen keeps its keys.
    bool brief = false;
};

struct ScreenOutcome {
    std::string native_module; // module to load ("" = interpreter)
    bool quit = false;         // the user closed the window while waiting
    std::string summary;       // one line for the log
};

// What to give a Preparer for these params (the helper and the coverage inside the .app included): for a launcher
// that prepares the game before it opens. false, with the reason in `summary`: nothing can be prepared now.
bool PrepareOptions(const ScreenParams& params, Options& options, std::string& summary);

// Whether RunPrepareScreen will make the player wait: asked before the bar is laid out, so a launch that builds
// nothing has no segment for it. Fast (the exe's SHA-256).
bool PrepareWillWait(const ScreenParams& params);
ScreenOutcome RunPrepareScreen(const ScreenParams& params);

// "Pipelines n of N" in the window title while MetalBackend prepares pipelines inside CreateDevice (the device,
// and so the boot screen, does not exist yet). `idle_title` comes back when they are done. Call before
// CreateDevice.
void InstallPipelineProgressTitle(SDL_Window* window, const std::string& game_title, const std::string& idle_title);

// <app>/Contents of the running executable ("" when unknown).
std::string BundleContentsDir();

} // namespace macky::prepare
