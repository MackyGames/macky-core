#include "macky/game_input.hpp"

#include "macky/guion.hpp"

#include <SDL2/SDL.h>

#include <algorithm>

namespace macky::game {
namespace {

constexpr uint32_t kWmMouseMove = 0x0200u, kWmLButtonDown = 0x0201u, kWmLButtonUp = 0x0202u, kWmRButtonDown = 0x0204u,
                   kWmRButtonUp = 0x0205u, kWmMButtonDown = 0x0207u, kWmMButtonUp = 0x0208u, kWmMouseWheel = 0x020Au,
                   kWmActivateApp = 0x001Cu, kWmMouseLeave = 0x02A3u;

} // namespace

uint32_t MouseKeyFlags(uint32_t sdl_buttons, bool left_is_right) {
    uint32_t mk = 0;
    if (sdl_buttons & SDL_BUTTON_LMASK) mk |= left_is_right ? 0x0002u : 0x0001u; // MK_LBUTTON / MK_RBUTTON
    if (sdl_buttons & SDL_BUTTON_RMASK) mk |= 0x0002u;                           // MK_RBUTTON
    if (sdl_buttons & SDL_BUTTON_MMASK) mk |= 0x0010u;                           // MK_MBUTTON
    const SDL_Keymod mod = SDL_GetModState();
    if (mod & KMOD_SHIFT) mk |= 0x0004u;                    // MK_SHIFT
    if ((mod & KMOD_CTRL) && !left_is_right) mk |= 0x0008u; // MK_CONTROL (not while Ctrl stands in for the right button)
    return mk;
}

GuestInput::GuestInput(const win32kbd::KeyboardProfile& profile) { kbd_.SetProfile(profile); }

void GuestInput::SyncLockToggles(Guest& guest) {
    const SDL_Keymod mods = SDL_GetModState();
    guest.SetKeyToggle(win32kbd::VK_CAPITAL, (mods & KMOD_CAPS) != 0);
    guest.SetKeyToggle(win32kbd::VK_NUMLOCK, (mods & KMOD_NUM) != 0);
}

void GuestInput::Post(Guest& guest) {
    for (const auto& m : out_) guest.PostWindowMessage(m.message, m.wparam, m.lparam);
}

bool GuestInput::OnEvent(const SDL_Event& e, Guest& guest, const PointMapper& map) {
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        out_.clear();
        kbd_.OnKey(static_cast<unsigned>(e.key.keysym.scancode), e.type == SDL_KEYDOWN, e.key.repeat != 0, out_);
        if (key_filter) key_filter(e, out_);
        Post(guest);
        SyncLockToggles(guest);
        return true;
    }
    if (e.type == SDL_TEXTINPUT) {
        out_.clear();
        kbd_.OnText(e.text.text, out_);
        Post(guest);
        return true;
    }
    if (const uint32_t tt = guion::SdlTextEventType(); tt != 0 && e.type == tt) { // the script's escribir
        out_.clear();
        kbd_.OnText(guion::TakeSdlText(e.user.data1), out_);
        Post(guest);
        return true;
    }
    if (e.type == SDL_WINDOWEVENT &&
        (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
        // WM_ACTIVATEAPP: wParam 1 = this app is now active, 0 = another app took focus.
        const bool gained = e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED;
        if (!gained) { // keys released while in the background would stay down for the game
            out_.clear();
            kbd_.OnFocusLost(out_);
            Post(guest);
        } else {
            SyncLockToggles(guest);
        }
        guest.PostWindowMessage(kWmActivateApp, gained ? 1u : 0u, 0u);
        return true;
    }
    if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_LEAVE) {
        // The TrackMouseEvent shim turns this into the WM_MOUSELEAVE the game asked for, once per request.
        guest.PostWindowMessage(kWmMouseLeave, 0u, 0u);
        return true;
    }
    if (e.type != SDL_MOUSEMOTION && e.type != SDL_MOUSEBUTTONDOWN && e.type != SDL_MOUSEBUTTONUP &&
        e.type != SDL_MOUSEWHEEL)
        return false;

    float mx = 0.0f, my = 0.0f;
    if (e.type == SDL_MOUSEMOTION) {
        mx = static_cast<float>(e.motion.x);
        my = static_cast<float>(e.motion.y);
    } else if (e.type == SDL_MOUSEWHEEL) {
        mx = static_cast<float>(e.wheel.mouseX);
        my = static_cast<float>(e.wheel.mouseY);
    } else {
        mx = static_cast<float>(e.button.x);
        my = static_cast<float>(e.button.y);
    }
    const GamePoint p = map ? map(mx, my) : GamePoint{true, static_cast<uint32_t>(std::max(0.0f, mx)), static_cast<uint32_t>(std::max(0.0f, my))};
    if (!p.inside && (e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEWHEEL)) return true; // clicks on the bars
    const uint32_t lp = (p.y << 16) | (p.x & 0xFFFFu);
    const uint32_t held = SDL_GetMouseState(nullptr, nullptr);
    if (e.type == SDL_MOUSEMOTION) {
        guest.PostWindowMessage(kWmMouseMove, MouseKeyFlags(e.motion.state, left_is_right_), lp);
    } else if (e.type == SDL_MOUSEWHEEL) {
        // WM_MOUSEWHEEL: HIWORD(wParam) = signed delta in WHEEL_DELTA (120) units, positive = away from the user.
        // Trackpads send fractional steps: accumulate them so slow pinches and scrolls still count.
        const float dir = (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -1.0f : 1.0f;
        wheel_accum_ += e.wheel.preciseY * dir * 120.0f;
        const int delta = static_cast<int>(wheel_accum_);
        if (delta != 0) {
            wheel_accum_ -= static_cast<float>(delta);
            const int16_t d16 = static_cast<int16_t>(std::clamp(delta, -32768, 32767));
            const uint32_t wp = (static_cast<uint32_t>(static_cast<uint16_t>(d16)) << 16) |
                                (MouseKeyFlags(held, left_is_right_) & 0xFFFFu);
            guest.PostWindowMessage(kWmMouseWheel, wp, lp);
        }
    } else {
        const bool down = e.type == SDL_MOUSEBUTTONDOWN;
        uint8_t button = e.button.button;
        // Mac trackpads: Ctrl + click is a right click. The release follows the press even if Ctrl is let go
        // first, so the game never sees a stuck button.
        if (button == SDL_BUTTON_LEFT) {
            if (down) left_is_right_ = (SDL_GetModState() & KMOD_CTRL) != 0;
            if (left_is_right_) button = SDL_BUTTON_RIGHT;
            if (!down) left_is_right_ = false;
        }
        uint32_t mk = MouseKeyFlags(held, left_is_right_ && down);
        if (down) mk |= (button == SDL_BUTTON_LEFT) ? 0x0001u : (button == SDL_BUTTON_RIGHT) ? 0x0002u
                      : (button == SDL_BUTTON_MIDDLE) ? 0x0010u : 0u; // the pressed button is held
        if (button == SDL_BUTTON_LEFT) guest.PostWindowMessage(down ? kWmLButtonDown : kWmLButtonUp, mk, lp);
        else if (button == SDL_BUTTON_RIGHT) guest.PostWindowMessage(down ? kWmRButtonDown : kWmRButtonUp, mk, lp);
        else if (button == SDL_BUTTON_MIDDLE) guest.PostWindowMessage(down ? kWmMButtonDown : kWmMButtonUp, mk, lp);
    }
    return true;
}

void PostClick(Guest& guest, uint32_t x, uint32_t y, int button) {
    const uint32_t lp = (y << 16) | (x & 0xFFFFu);
    const bool right = button == 1;
    guest.PostWindowMessage(kWmMouseMove, 0u, lp);
    guest.PostWindowMessage(right ? kWmRButtonDown : kWmLButtonDown, right ? 0x0002u : 0x0001u, lp);
    guest.PostWindowMessage(right ? kWmRButtonUp : kWmLButtonUp, 0u, lp);
}

} // namespace macky::game
