#pragma once

// Host glue between SDL and a 32-bit game on X86HybridExecutor, taken from sims2-mac (2026-12-09) so every x86
// game gets the behaviour Sims 2 earned over many sessions without copying its main():
//   - X86HostInput: SDL keyboard, text, focus and mouse -> WM_* messages. Ctrl+click = right click (the release
//     follows the press even if Ctrl is let go first), trackpad scroll accumulated in WHEEL_DELTA units, clicks
//     and scrolls outside the game's picture dropped, WM_ACTIVATEAPP with the keys released on focus loss,
//     Caps/Num Lock synced, WM_MOUSELEAVE. Where the game's picture is in the window is the game's business: it
//     passes a PointMapper.
//   - PostClick: a synthetic click at game client coordinates (test scripts, measurements).
//   - X86GuionHooks: the in-game test script's hooks (guion.hpp) over the executor.
//   - X86RunSummary: the "x86: N pasos en S s | native_calls=..." exit line.
//   - InstallX86Services: dev console, "Enviar datos de rendimiento" and the shared cache, wired the same way.

#include "macky/guion.hpp"
#include "macky/win32_keyboard.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

union SDL_Event;

namespace macky {
class X86HybridExecutor;
struct HybridRunResult;
} // namespace macky

namespace macky::game {

// A window point (SDL points) in the game's client coordinates. inside = false: on the bars around the picture
// (clicks and scrolls there are dropped; motion still goes, clamped).
struct GamePoint {
    bool inside = true;
    uint32_t x = 0, y = 0;
};
using PointMapper = std::function<GamePoint(float window_x, float window_y)>;

// Win32 MK_* flags for the buttons SDL reports as held (wParam of WM_MOUSEMOVE and friends).
uint32_t MouseKeyFlags(uint32_t sdl_buttons, bool left_is_right);

class X86HostInput {
public:
    explicit X86HostInput(const win32kbd::KeyboardProfile& profile = {});

    // Optional per-game rewrite of the key messages of one SDL key event before they are posted (Sims 2 turns
    // Cmd+A into its own select-all sequence).
    std::function<void(const SDL_Event& e, std::vector<win32kbd::PostedMessage>& msgs)> key_filter;

    // Posts what `e` means to the game. Returns true when the event was input for the game.
    bool OnEvent(const SDL_Event& e, X86HybridExecutor& ex, const PointMapper& map);

    win32kbd::HostKeyboard& keyboard() { return kbd_; }

private:
    void SyncLockToggles(X86HybridExecutor& ex);
    void Post(X86HybridExecutor& ex);

    win32kbd::HostKeyboard kbd_;
    std::vector<win32kbd::PostedMessage> out_;
    bool left_is_right_ = false; // the current left press is a Ctrl+click standing in for the right button
    float wheel_accum_ = 0.0f;   // fractional WHEEL_DELTA units not sent yet
};

// WM_MOUSEMOVE + button down + up at game client coordinates. button 0 = left, 1 = right.
void PostClick(X86HybridExecutor& ex, uint32_t x, uint32_t y, int button);

// Hooks for macky::guion over the running executor (exec_now() is null until the game runs): game clock, drawn
// frames, last frame's draws, click, keys and text through SDL's queue (the real keyboard's path), the states
// "juego" (executor running) and "dibujando" (first drawn frame), frame capture, and `quit`.
guion::Hooks X86GuionHooks(std::function<X86HybridExecutor*()> exec_now, std::function<void()> quit);

// "x86: <steps> pasos en <secs> s" plus the lifted-code counters when a module is loaded (no newline).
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
    std::string semilla_url;       // "" = <cache_url>/v1/seed/{game_id}/{exe_sha256}/
    std::string seed_public_key_hex;
};

// Dev console (View > Consola de desarrollo, probing `active`), Help > "Enviar datos de rendimiento…" and the
// opt-in shared cache. Call once on the main thread after SDL_Init, before the game runs.
void InstallX86Services(const ServicesOptions& o, const std::atomic<X86HybridExecutor*>* active);

} // namespace macky::game
