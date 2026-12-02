#pragma once

// Close requests from the host (red button, Cmd+Q, app menu "Salir", SIGTERM/SIGINT) for any game.
//
// A game on Windows decides for itself what to do when the user closes its window (it gets WM_CLOSE
// and may open its own "quit?" dialog). So the host first posts WM_CLOSE to the guest and lets the game
// answer. The host only stops the emulator by force when:
//   - the user asks again within kDoubleRequestMs (they do not want to wait for the game's dialog),
//   - the guest is not pumping messages (hung, or a long load that never calls Peek/GetMessage), or
//   - a system signal arrives (SIGTERM/SIGINT: nobody is there to click anything).
// Before forcing, the host flushes its state (HKCU registry, shared cache, ...); that part belongs to
// the caller. This header is only the policy (pure, unit tested) plus the signal flag.

#include <atomic>
#include <csignal>
#include <cstdint>

namespace macky {

constexpr uint32_t kWmClose = 0x0010u;

class CloseRequestPolicy {
public:
    enum class Action { None, PostClose, ForceQuit };

    struct Config {
        uint64_t double_request_ms = 3000;  // second request inside this window forces the quit
        uint64_t stall_ms = 2500;           // no message-pump progress for this long = guest unresponsive
        uint64_t pending_ms = 10000;        // how long a posted close may still be answered / watched
    };

    CloseRequestPolicy() = default;
    explicit CloseRequestPolicy(const Config& c) : cfg_(c) {}

    // Call every host loop iteration with the guest's message-pump counter (any value that grows each time
    // the guest retrieves messages). Returns ForceQuit when a posted close was never answered because the
    // guest stopped pumping.
    Action Tick(uint64_t now_ms, uint64_t pump_count) {
        Observe(now_ms, pump_count);
        if (forced_) return Action::None;
        if (pending_ && now_ms - post_ms_ > cfg_.pending_ms) pending_ = false;
        if (pending_ && Stalled(now_ms)) return Force();
        return Action::None;
    }

    // The user asked to close.
    Action OnCloseRequest(uint64_t now_ms, uint64_t pump_count) {
        Observe(now_ms, pump_count);
        if (forced_) return Action::None;
        if (pending_ && now_ms - post_ms_ <= cfg_.double_request_ms) return Force();
        if (Stalled(now_ms)) return Force();
        pending_ = true;
        post_ms_ = now_ms;
        return Action::PostClose;
    }

    // A signal (SIGTERM/SIGINT) always forces, once.
    Action OnSignal() { return forced_ ? Action::None : Force(); }

    bool Forced() const { return forced_; }

private:
    void Observe(uint64_t now_ms, uint64_t pump_count) {
        if (!seen_ || pump_count != last_pump_) {
            seen_ = true;
            last_pump_ = pump_count;
            last_change_ms_ = now_ms;
        }
    }
    bool Stalled(uint64_t now_ms) const { return now_ms - last_change_ms_ > cfg_.stall_ms; }
    Action Force() {
        forced_ = true;
        return Action::ForceQuit;
    }

    Config cfg_{};
    bool seen_ = false, pending_ = false, forced_ = false;
    uint64_t last_pump_ = 0, last_change_ms_ = 0, post_ms_ = 0;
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
