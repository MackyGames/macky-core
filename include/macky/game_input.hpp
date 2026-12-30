#pragma once

// SDL input -> Win32 window messages for any guest (game_guest.hpp), taken from sims2-mac (2026-12-09): keyboard,
// text, focus and mouse become WM_*. Ctrl+click = right click (the release follows the press even if Ctrl is let
// go first), trackpad scroll accumulated in WHEEL_DELTA units, clicks and scrolls outside the game's picture
// dropped, WM_ACTIVATEAPP with the keys released on focus loss, Caps/Num Lock synced, WM_MOUSELEAVE. Where the
// game's picture is in the window is the game's business: it passes a PointMapper.

#include "macky/game_guest.hpp"
#include "macky/win32_keyboard.hpp"

#include <cstdint>
#include <functional>
#include <vector>

union SDL_Event;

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

class GuestInput {
public:
    explicit GuestInput(const win32kbd::KeyboardProfile& profile = {});

    // Optional per-game rewrite of the key messages of one SDL key event before they are posted (Sims 2 turns
    // Cmd+A into its own select-all sequence).
    std::function<void(const SDL_Event& e, std::vector<win32kbd::PostedMessage>& msgs)> key_filter;

    // Posts what `e` means to the game. Returns true when the event was input for the game.
    bool OnEvent(const SDL_Event& e, Guest& guest, const PointMapper& map);

    win32kbd::HostKeyboard& keyboard() { return kbd_; }

private:
    void SyncLockToggles(Guest& guest);
    void Post(Guest& guest);

    win32kbd::HostKeyboard kbd_;
    std::vector<win32kbd::PostedMessage> out_;
    bool left_is_right_ = false; // the current left press is a Ctrl+click standing in for the right button
    float wheel_accum_ = 0.0f;   // fractional WHEEL_DELTA units not sent yet
};

// WM_MOUSEMOVE + button down + up at game client coordinates. button 0 = left, 1 = right.
void PostClick(Guest& guest, uint32_t x, uint32_t y, int button);

// Converts UTF-8 text via win32kbd::HostKeyboard::OnText (cp1252) and posts WM_CHAR directly to the guest.
// Avoids synthetic SDL_PushEvent(SDL_TEXTINPUT), which segfaults in sdl2-compat 2.32.76.
void PostText(Guest& guest, const std::string& utf8);

} // namespace macky::game
