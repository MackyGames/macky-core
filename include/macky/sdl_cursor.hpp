#pragma once

// The guest's cursor (USER32 SetCursor / ShowCursor, published by host_cursor.hpp) shown as the native macOS
// cursor through SDL, animated .ani included. Taken from sims2-mac (2026-12-09). Main thread only: SDL/AppKit
// cursors must not be touched from the emulation thread. Call Update() once per host loop iteration.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SDL_Cursor;

namespace macky {

struct HostCursorState;

class SdlCursorPresenter {
public:
    explicit SdlCursorPresenter(std::string log_tag = "[macky]") : log_tag_(std::move(log_tag)) {}
    ~SdlCursorPresenter() { Reset(); }
    SdlCursorPresenter(const SdlCursorPresenter&) = delete;
    SdlCursorPresenter& operator=(const SdlCursorPresenter&) = delete;

    void Update();
    // Back to the macOS arrow (the game ended, or the app is closing).
    void Reset();

private:
    void Free();
    void Apply(const HostCursorState& st);
    void Animate();

    std::string log_tag_;
    std::vector<SDL_Cursor*> frames_; // custom cursor (1 frame) or animation steps
    std::vector<uint32_t> ms_;
    SDL_Cursor* system_ = nullptr;
    size_t idx_ = 0;
    uint64_t next_tick_ = 0;
    uint64_t seen_seq_ = 0;
};

} // namespace macky
