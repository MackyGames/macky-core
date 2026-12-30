#pragma once

// Host glue between SDL and a 32-bit game on X86HybridExecutor, taken from sims2-mac (2026-12-09) so every x86
// game gets the behaviour Sims 2 earned over many sessions without copying its main():
//   - X86HostInput: GuestInput (game_input.hpp) taking the executor directly; new code passes an X86Guest.
//   - PostClick: a synthetic click at game client coordinates (test scripts, measurements).
//   - X86GuionHooks: the in-game test script's hooks (guion.hpp) over the executor.
//   - X86RunSummary: the "x86: N steps in S s | native_calls=..." exit line.
//   - InstallX86Services: dev console, "Enviar datos de rendimiento" and the shared cache, wired the same way.

#include "macky/game_input.hpp"
#include "macky/guion.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace macky {
class X86HybridExecutor;
struct HybridRunResult;
} // namespace macky

namespace macky::game {

// GuestInput over the 32-bit executor, kept so code written before Guest existed still compiles.
class X86HostInput : public GuestInput {
public:
    using GuestInput::GuestInput;
    using GuestInput::OnEvent;
    bool OnEvent(const SDL_Event& e, X86HybridExecutor& ex, const PointMapper& map);
};

// PostClick / PostText (game_input.hpp) on the 32-bit executor.
void PostClick(X86HybridExecutor& ex, uint32_t x, uint32_t y, int button);
void PostText(X86HybridExecutor& ex, const std::string& utf8);

// Hooks for macky::guion over the running executor (exec_now() is null until the game runs): game clock, drawn
// frames, last frame's draws, click, keys through SDL's queue (single keys and modifier chords), text directly as
// WM_CHAR (avoiding sdl2-compat's synthetic SDL_TEXTINPUT crash), the states "game" (executor running) and
// "drawing" (first drawn frame), with "juego" and "dibujando" as aliases, frame capture, and `quit`.
guion::Hooks X86GuionHooks(std::function<X86HybridExecutor*()> exec_now, std::function<void()> quit);

// "x86: <steps> steps in <secs> s" plus the lifted-code counters when a module is loaded (no newline).
std::string X86RunSummary(const X86HybridExecutor& ex, const HybridRunResult& r, double secs);

struct ServicesOptions {
    std::string game_id;           // repo name, e.g. "sims2-mac" (diag info and shared-cache allow list)
    std::string app_name;          // "The Sims 2"
    std::string exe_path;
    std::string state_dir;         // ~/Library/Application Support/MackyGames/<GameId>
    std::string shader_cache_dir;
    std::string coverage_dir;      // MACKY_COVERAGE wins when set
    bool dev_console = false;      // launch.cfg dev_console=1 (MACKY_DEV_CONSOLE=1 also turns it on)
    double frame_budget_ms = 0.0;  // the game's own present pace (0 = display refresh)
    std::string cache_url;         // "" = shared cache off
    bool ask_consent = true;       // false: the launcher asks about the shared cache, not the game
    std::string semilla_url;       // "" = the seed release of the game on GitHub (seed::kGitHubSeedUrl); off without cache_url
    std::string seed_public_key_hex;
    std::string known_pso_list;    // the pipeline list the app carries: never sent back
};

// The opt-in shared cache with these options (macky/shared_cache.hpp). Both Install...Services call it.
void InstallSharedCache(const ServicesOptions& o, const std::string& coverage_dir);

// Dev console (View > Consola de desarrollo, probing `active`), Help > "Enviar datos de rendimiento…" and the
// opt-in shared cache. Call once on the main thread after SDL_Init, before the game runs.
void InstallX86Services(const ServicesOptions& o, const std::atomic<X86HybridExecutor*>* active);

} // namespace macky::game
