#pragma once

// Close requests from the host (red button, Cmd+Q, app menu "Salir", SIGTERM/SIGINT) for any game.
//
// A game on Windows decides for itself what to do when the user closes its window (it gets WM_CLOSE
// and may open its own "save before quitting?" dialog, possibly for a long time). Rules:
//   - Every request posts WM_CLOSE, even when the game is slow or one was posted before (the user may
//     have cancelled the game's own dialog and asks again later). Repeats closer than group_ms are one.
//   - The game is alive while its message-pump counter advances (X86HybridExecutor::MessagePumpCount, bumped
//     by every Peek/Get/WaitMessage, nested modal loops included). An alive game never gets our dialog
//     because of time, however long it takes to decide.
//   - AskUser (native dialog: safe default "keep waiting", the other button "quit without saving") only when
//     a close is posted and the counter has not moved for pending_ms since then; or the user asks again with
//     the counter stopped for more than stall_ms and a WM_CLOSE still unpicked; or, as an emergency exit for an
//     alive game that ignores WM_CLOSE, burst_count separate requests within burst_window_ms.
//   - Nothing is forced without the user: only OnDialogAnswer(close_without_saving) or a system signal
//     (SIGTERM/SIGINT: nobody is there to click) returns ForceQuit. If the game revives while a dialog opened
//     for a stall is showing, DismissAsk closes it without forcing; "keep waiting" restarts the count.
// Before forcing, the host flushes its state (HKCU registry, shared cache, ...); that belongs to the caller.
// This header is only the policy (pure, unit tested) plus the signal flag.

#include <atomic>
#include <csignal>
#include <cstdint>

namespace macky {

constexpr uint32_t kWmClose = 0x0010u;

class CloseRequestPolicy {
public:
    enum class Action { None, PostClose, AskUser, DismissAsk, ForceQuit };

    struct Config {
        uint64_t pending_ms = 10000;       // counter stopped this long since the posted close -> ask
        uint64_t stall_ms = 2500;          // counter stopped this long = the game is not reading messages
        uint64_t picked_ms = 1000;         // still reading messages this long after the post = it took the close
        uint64_t group_ms = 500;           // requests closer than this count as one
        unsigned burst_count = 3;          // separate requests ...
        uint64_t burst_window_ms = 10000;  // ... within this window -> ask (emergency exit)
    };

    CloseRequestPolicy() = default;
    explicit CloseRequestPolicy(const Config& c) : cfg_(c) {}

    // Call every host loop iteration with the guest's message-pump counter. Never returns PostClose/ForceQuit.
    Action Tick(uint64_t now_ms, uint64_t pump_count) {
        Observe(now_ms, pump_count);
        if (forced_) return Action::None;
        if (asking_) {
            if (ask_stalled_ && last_change_ms_ > ask_ms_) {  // the game is reading messages again
                asking_ = false;
                unpicked_ = false;
                return Action::DismissAsk;
            }
            return Action::None;
        }
        if (!unpicked_) return Action::None;
        const uint64_t since = last_change_ms_ > post_ms_ ? last_change_ms_ : post_ms_;
        if (now_ms - since <= cfg_.pending_ms) return Action::None;
        return Ask(now_ms, true);
    }

    // The user asked to close. Never returns ForceQuit.
    Action OnCloseRequest(uint64_t now_ms, uint64_t pump_count) {
        Observe(now_ms, pump_count);
        if (forced_ || asking_) return Action::None;  // already forcing, or a dialog is already open
        if (has_request_ && now_ms - last_request_ms_ < cfg_.group_ms) return Action::None;  // same click burst
        has_request_ = true;
        last_request_ms_ = now_ms;
        if (unpicked_ && Stalled(now_ms)) return Ask(now_ms, true);
        // Emergency exit: an alive game that keeps ignoring WM_CLOSE.
        unsigned recent = 1;
        for (unsigned i = 0; i < n_hist_; ++i)
            if (now_ms - hist_[i] <= cfg_.burst_window_ms) ++recent;
        if (recent >= cfg_.burst_count) {
            n_hist_ = 0;
            return Ask(now_ms, false);
        }
        unsigned keep = 0;
        for (unsigned i = 0; i < n_hist_; ++i)
            if (now_ms - hist_[i] <= cfg_.burst_window_ms && keep < kMaxHist - 1) hist_[keep++] = hist_[i];
        n_hist_ = keep;
        if (n_hist_ < kMaxHist) hist_[n_hist_++] = now_ms;
        unpicked_ = true;
        post_ms_ = now_ms;
        return Action::PostClose;
    }

    // The dialog was answered. `close_without_saving` is the destructive button; `guest_handled` says the
    // game took the close meanwhile (then nothing is forced). Waiting restarts the count.
    Action OnDialogAnswer(uint64_t now_ms, bool close_without_saving, bool guest_handled) {
        if (!asking_ && !forced_) return Action::None;  // dismissed already
        asking_ = false;
        if (forced_ || guest_handled || !close_without_saving) {
            post_ms_ = now_ms;
            last_change_ms_ = now_ms;
            n_hist_ = 0;
            return Action::None;
        }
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
    static constexpr unsigned kMaxHist = 8;

    void Observe(uint64_t now_ms, uint64_t pump_count) {
        if (!seen_) {
            seen_ = true;
            last_pump_ = pump_count;
            last_change_ms_ = now_ms;
        } else if (pump_count != last_pump_) {
            // It reads messages (revived, or still doing so a while after the post): it took the close, and may have
            // cancelled it. A stall later (a long load) is not about that close.
            if (Stalled(now_ms) || now_ms > post_ms_ + cfg_.picked_ms) unpicked_ = false;
            last_pump_ = pump_count;
            last_change_ms_ = now_ms;
        }
    }
    bool Stalled(uint64_t now_ms) const { return now_ms - last_change_ms_ > cfg_.stall_ms; }
    Action Ask(uint64_t now_ms, bool stalled) {
        asking_ = true;
        ask_stalled_ = stalled;
        ask_ms_ = now_ms;
        return Action::AskUser;
    }

    Config cfg_{};
    bool seen_ = false, unpicked_ = false, asking_ = false, ask_stalled_ = false, forced_ = false, has_request_ = false;
    uint64_t last_pump_ = 0, last_change_ms_ = 0, post_ms_ = 0, ask_ms_ = 0, last_request_ms_ = 0;
    uint64_t hist_[kMaxHist]{};
    unsigned n_hist_ = 0;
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
