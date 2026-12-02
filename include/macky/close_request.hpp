#pragma once

// Close requests from the host (red button, Cmd+Q, app menu "Salir", SIGTERM/SIGINT) for any game.
//
// A game on Windows decides for itself what to do when the user closes its window (it gets WM_CLOSE
// and may open its own "save before quitting?" dialog). Rules:
//   - The FIRST request always posts WM_CLOSE, even when the game is slow (a game at 0.6 fps is not hung).
//   - Nothing that could lose a save is forced by the host on its own: not a quick second click, not the
//     passing of time. Instead the host asks the user (AskUser: a native dialog whose safe default is
//     "keep waiting" and whose other button is "quit without saving") when the game has not taken the close
//     in pending_ms, or when the user asks to close again while the first request is still pending.
//   - Only the user's answer in that dialog (OnDialogAnswer) or a system signal (SIGTERM/SIGINT: nobody
//     is there to click) forces the stop. If the game handled the close while the dialog was open, nothing
//     is forced.
// Before forcing, the host flushes its state (HKCU registry, shared cache, ...); that belongs to the caller.
// This header is only the policy (pure, unit tested) plus the signal flag.

#include <atomic>
#include <csignal>
#include <cstdint>

namespace macky {

constexpr uint32_t kWmClose = 0x0010u;

class CloseRequestPolicy {
public:
    enum class Action { None, PostClose, AskUser, ForceQuit };

    struct Config {
        uint64_t pending_ms = 10000;  // a posted close the game has not taken after this long -> ask the user
    };

    CloseRequestPolicy() = default;
    explicit CloseRequestPolicy(const Config& c) : cfg_(c) {}

    // Call every host loop iteration. Returns AskUser once per posted close that stays unanswered.
    // Never returns ForceQuit.
    Action Tick(uint64_t now_ms) {
        if (forced_ || asking_ || !pending_ || tick_asked_) return Action::None;
        if (now_ms - post_ms_ <= cfg_.pending_ms) return Action::None;
        tick_asked_ = true;
        asking_ = true;
        return Action::AskUser;
    }

    // The user asked to close. Never returns ForceQuit.
    Action OnCloseRequest(uint64_t now_ms) {
        if (forced_ || asking_) return Action::None;  // already forcing, or a dialog is already open
        if (pending_) {
            asking_ = true;
            return Action::AskUser;
        }
        pending_ = true;
        tick_asked_ = false;
        post_ms_ = now_ms;
        return Action::PostClose;
    }

    // The dialog was answered. `close_without_saving` is the destructive button; `guest_handled` says the
    // game took the close meanwhile (then nothing is forced). Waiting keeps the request pending, so the
    // next request asks again, but Tick does not repeat the question.
    Action OnDialogAnswer(bool close_without_saving, bool guest_handled) {
        asking_ = false;
        if (forced_ || guest_handled || !close_without_saving) return Action::None;
        forced_ = true;
        return Action::ForceQuit;
    }

    // A signal (SIGTERM/SIGINT) always forces, once.
    Action OnSignal() {
        if (forced_) return Action::None;
        forced_ = true;
        return Action::ForceQuit;
    }

    bool Forced() const { return forced_; }
    bool Asking() const { return asking_; }

private:
    Config cfg_{};
    bool pending_ = false, asking_ = false, tick_asked_ = false, forced_ = false;
    uint64_t post_ms_ = 0;
};

// SIGTERM / SIGINT set a flag the host loop polls (the handler only stores to a lock-free atomic).
inline std::atomic<bool>& TerminationFlag() {
    static std::atomic<bool> flag{false};
    return flag;
}
inline void InstallTerminationSignals() {
    auto handler = [](int) { TerminationFlag().store(true, std::memory_order_relaxed); };
    std::signal(SIGTERM, handler);
    std::signal(SIGINT, handler);
}
inline bool TerminationRequested() { return TerminationFlag().load(std::memory_order_relaxed); }

}  // namespace macky
