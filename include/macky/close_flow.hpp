#pragma once

// The whole close flow of a game's host loop, around the pure CloseRequestPolicy (close_request.hpp). Taken
// from sims2-mac (2026-12-09), where it was ~130 lines of main() any game repeats:
//   - SDL_QUIT (red button, Cmd+Q, app menu) -> OnQuitEvent: WM_CLOSE to the game, which decides as on Windows.
//     Before the guest exists (still loading) the stop is immediate.
//   - Tick() every loop iteration: SIGTERM/SIGINT, the policy's timers against the guest's message-pump
//     counter, the native dialog ("seguir esperando" by default / "cerrar sin guardar"), the pending stop and a
//     15 s deadline after which a guest that ignores RequestStop ends the process.
//   - ForceQuit(why): the test script's 'salir' and the dialog's "close without saving": flush, then stop.
// Works on any game::Guest (game_guest.hpp: x86 or x64); the X86HybridExecutor overloads wrap it in an X86Guest.
// Every side effect (clock, dialog, flush, discarding queued quits, exit, log) is a hook in Options, so the
// stall -> ask -> force -> exit deadline path runs in tests without a window (test_close_flow).
// While DialogOpen(), the host must not read SDL events: the dialog's modal session reads them.

#include "macky/close_request.hpp"
#include "macky/game_guest.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace macky {

class X86HybridExecutor;

class CloseFlow {
public:
    struct Options {
        std::string game_title = "MackyGames"; // shown in the dialog's title
        std::string log_tag = "[macky]";
        uint64_t force_deadline_ms = 15000;
        CloseRequestPolicy::Config policy{};

        // Hooks. Empty = the default in brackets.
        std::function<void()> flush;              // before any forced stop [Win32Registry FlushHkcu]
        std::function<uint64_t()> now_ms;         // monotonic ms [steady clock since construction]
        // Opens the "keep waiting / close without saving" question and returns its poll: 0 while open, else the
        // button ID (kIdCancel = keep waiting, kIdAbort = close). Dropping the poll closes it.
        // [NativeAlertSession with the macky.close.* texts]
        std::function<std::function<int()>()> open_dialog;
        std::function<void()> discard_pending_quits; // drop queued host quit requests [SDL_FlushEvent(SDL_QUIT)]
        std::function<void()> exit_now;              // the guest ignored the stop past the deadline [std::_Exit(0)]
        std::function<void(const std::string&)> log; // one line, no newline [stderr with log_tag]
        bool install_signal_handlers = true;         // SIGTERM/SIGINT -> TerminationRequested()
    };

    explicit CloseFlow(Options o);
    ~CloseFlow();
    CloseFlow(const CloseFlow&) = delete;
    CloseFlow& operator=(const CloseFlow&) = delete;

    // `guest` is null while the game is still loading.
    void OnQuitEvent(game::Guest* guest);
    void Tick(game::Guest* guest, bool game_done);
    // The same over the 32-bit executor (code written before Guest existed).
    void OnQuitEvent(X86HybridExecutor* ex);
    void Tick(X86HybridExecutor* ex, bool game_done);

    void ForceQuit(const char* why);
    void CloseDialog(); // the game ended while the question was open
    bool DialogOpen() const { return static_cast<bool>(dialog_poll_); }
    bool UserQuit() const { return user_quit_; } // the user (or a signal, or the script) asked to stop

private:
    uint64_t NowMs() const;
    void Log(const std::string& line) const;
    void Flush();
    void OpenDialog();
    void DiscardPendingQuits();
    void Handle(CloseRequestPolicy::Action a, game::Guest* guest, const char* why);

    Options o_;
    CloseRequestPolicy policy_;
    uint64_t t0_ns_ = 0;
    bool user_quit_ = false;
    bool force_pending_ = false;    // stop wanted but the guest does not exist yet
    uint64_t force_deadline_ms_ = 0;
    bool exited_ = false;           // exit_now() already called (a hook that returns must not be called again)
    std::function<int()> dialog_poll_; // non-blocking: the game keeps running behind it
};

} // namespace macky
