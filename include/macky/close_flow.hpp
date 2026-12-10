#pragma once

// The whole close flow of a game's host loop, around the pure CloseRequestPolicy (close_request.hpp). Taken
// from sims2-mac (2026-12-09), where it was ~130 lines of main() any game repeats:
//   - SDL_QUIT (red button, Cmd+Q, app menu) -> OnQuitEvent: WM_CLOSE to the game, which decides as on Windows.
//     Before the executor exists (still loading) the stop is immediate.
//   - Tick() every loop iteration: SIGTERM/SIGINT, the policy's timers against the guest's message-pump
//     counter, the native dialog ("seguir esperando" by default / "cerrar sin guardar"), the pending stop and a
//     15 s deadline after which a guest that ignores RequestStop ends the process.
//   - ForceQuit(why): the test script's 'salir' and the dialog's "close without saving": flush, then stop.
// Before forcing, `flush` runs (default: Win32Registry FlushHkcu). While DialogOpen(), the host must not read
// SDL events: the dialog's modal session reads them.

#include "macky/close_request.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace macky {

class X86HybridExecutor;
class NativeAlertSession;

class CloseFlow {
public:
    struct Options {
        std::string game_title = "MackyGames"; // shown in the dialog's title
        std::string log_tag = "[macky]";
        uint64_t force_deadline_ms = 15000;
        CloseRequestPolicy::Config policy{};
        std::function<void()> flush; // empty = Win32Registry::Instance().FlushHkcu()
    };

    explicit CloseFlow(Options o); // also installs the SIGTERM/SIGINT handlers
    ~CloseFlow();
    CloseFlow(const CloseFlow&) = delete;
    CloseFlow& operator=(const CloseFlow&) = delete;

    void OnQuitEvent(X86HybridExecutor* ex);
    void Tick(X86HybridExecutor* ex, bool game_done);
    void ForceQuit(const char* why);
    void CloseDialog(); // the game ended while the question was open
    bool DialogOpen() const { return dialog_ != nullptr; }
    bool UserQuit() const { return user_quit_; } // the user (or a signal, or the script) asked to stop

private:
    uint64_t NowMs() const;
    void Flush();
    void OpenDialog();
    void Handle(CloseRequestPolicy::Action a, X86HybridExecutor* ex, const char* why);

    Options o_;
    CloseRequestPolicy policy_;
    uint64_t t0_ns_ = 0;
    bool user_quit_ = false;
    bool force_pending_ = false;    // stop wanted but the executor does not exist yet
    uint64_t force_deadline_ms_ = 0;
    std::unique_ptr<NativeAlertSession> dialog_; // non-blocking: the game keeps running behind it
};

} // namespace macky
