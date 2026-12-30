#pragma once

// What a game's host loop needs from the running guest, whatever executor runs it (issue #63):
//   - post a window message to the game (input, WM_CLOSE, WM_ACTIVATEAPP),
//   - the message-pump counter (grows while the game reads its messages: alive vs hung),
//   - ask the executor to stop (close flow, test script),
//   - Caps / Num lock as the host reports them.
// CloseFlow (close_flow.hpp) and GuestInput (game_input.hpp) work on a Guest, so the same host code serves a 32-bit
// game on X86HybridExecutor (X86Guest) and a 64-bit one on X64HybridExecutor (X64Guest). Tests use a fake.

#include <cstdint>
#include <memory>

namespace macky {
class X86HybridExecutor;
class X64HybridExecutor;
class X64Windowing;
} // namespace macky

namespace macky::game {

class Guest {
public:
    virtual ~Guest() = default;
    // A message for the game's window, as the host would get it on Windows (thread-safe).
    virtual void PostWindowMessage(uint32_t message, uint32_t wparam, uint32_t lparam) = 0;
    // Grows each time a thread with a visible window looks for its next message.
    virtual uint64_t MessagePumpCount() const = 0;
    // Stop the run cleanly at the next check (coverage and saves still written by the host).
    virtual void RequestStop() = 0;
    // Caps / Num / Scroll lock (VK_CAPITAL, VK_NUMLOCK, VK_SCROLL) as the host reports them.
    virtual void SetKeyToggle(uint32_t vk, bool on) = 0;
};

// Guest over the 32-bit hybrid executor. Does not own it.
class X86Guest final : public Guest {
public:
    explicit X86Guest(X86HybridExecutor& ex) : ex_(ex) {}
    void PostWindowMessage(uint32_t message, uint32_t wparam, uint32_t lparam) override;
    uint64_t MessagePumpCount() const override;
    void RequestStop() override;
    void SetKeyToggle(uint32_t vk, bool on) override;
    X86HybridExecutor& executor() { return ex_; }

private:
    X86HybridExecutor& ex_;
};

// Guest over the 64-bit hybrid executor. Does not own it. Messages and the pump counter go through the USER32
// window shims (RegisterX64User32WindowShims); before they are registered, posts are dropped and the counter is 0.
class X64Guest final : public Guest {
public:
    explicit X64Guest(X64HybridExecutor& ex);
    void PostWindowMessage(uint32_t message, uint32_t wparam, uint32_t lparam) override;
    uint64_t MessagePumpCount() const override;
    void RequestStop() override;
    void SetKeyToggle(uint32_t vk, bool on) override;
    X64HybridExecutor& executor() { return ex_; }

private:
    X64Windowing* Windowing() const;
    X64HybridExecutor& ex_;
    mutable std::shared_ptr<X64Windowing> w_; // looked up again while still null
};

} // namespace macky::game
