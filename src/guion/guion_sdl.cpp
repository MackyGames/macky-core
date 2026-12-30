// Default input hooks of macky/guion.hpp for SDL games: synthetic events go through the game's own event loop.

#include "macky/guion.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace macky::guion {
namespace {

SDL_Scancode ResolveKeyPart(const std::string& part) {
    if (part.empty()) return SDL_SCANCODE_UNKNOWN;
    std::string lower = part;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "ctrl") return SDL_SCANCODE_LCTRL;
    if (lower == "shift") return SDL_SCANCODE_LSHIFT;
    if (lower == "alt") return SDL_SCANCODE_LALT;
    if (lower == "cmd" || lower == "gui") return SDL_SCANCODE_LGUI;
    return SDL_GetScancodeFromName(part.c_str());
}

} // namespace

bool ResolveSdlKeyChord(const std::string& name, std::vector<int>& scancodes) {
    scancodes.clear();
    if (name.empty()) return false;
    // Try the whole name first so SDL key names that contain '+' (e.g. "Keypad +") keep working.
    const SDL_Scancode direct = SDL_GetScancodeFromName(name.c_str());
    if (direct != SDL_SCANCODE_UNKNOWN) {
        scancodes.push_back(static_cast<int>(direct));
        return true;
    }
    size_t start = 0;
    while (true) {
        const size_t plus = name.find('+', start);
        const std::string part =
            plus == std::string::npos ? name.substr(start) : name.substr(start, plus - start);
        const SDL_Scancode sc = ResolveKeyPart(part);
        if (sc == SDL_SCANCODE_UNKNOWN) {
            scancodes.clear();
            return false;
        }
        scancodes.push_back(static_cast<int>(sc));
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return !scancodes.empty();
}

std::function<bool(const std::string&)> SdlKeyHook() {
    return [](const std::string& name) {
        std::vector<int> scancodes;
        if (!ResolveSdlKeyChord(name, scancodes)) return false;
        SDL_Window* w = SDL_GetKeyboardFocus();
        const uint32_t win_id = w ? SDL_GetWindowID(w) : 0;
        auto push = [win_id](SDL_Scancode sc, bool down) {
            SDL_Event e{};
            e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
            e.key.windowID = win_id;
            e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
            e.key.keysym.scancode = sc;
            e.key.keysym.sym = SDL_GetKeyFromScancode(sc);
            return SDL_PushEvent(&e) >= 0;
        };
        for (int sc : scancodes)
            if (!push(static_cast<SDL_Scancode>(sc), true)) return false;
        for (auto it = scancodes.rbegin(); it != scancodes.rend(); ++it)
            if (!push(static_cast<SDL_Scancode>(*it), false)) return false;
        return true;
    };
}

// Note: Homebrew's sdl2-compat 2.32.76 segfaults on synthetic SDL_PushEvent(SDL_TEXTINPUT).
// X86GuionHooks and X64GuionHooks post WM_CHAR directly via game::PostText instead of using this hook.
std::function<bool(const std::string&)> SdlTextHook() {
    return [](const std::string& text) {
        SDL_Window* w = SDL_GetKeyboardFocus();
        // SDL_TEXTINPUT carries at most 31 bytes: split on UTF-8 character boundaries.
        size_t i = 0;
        while (i < text.size()) {
            size_t n = std::min<size_t>(text.size() - i, sizeof(SDL_TextInputEvent::text) - 1);
            while (n > 0 && i + n < text.size() && (static_cast<unsigned char>(text[i + n]) & 0xC0) == 0x80) --n;
            if (n == 0) return false;
            SDL_Event e{};
            e.type = SDL_TEXTINPUT;
            e.text.windowID = w ? SDL_GetWindowID(w) : 0;
            std::memcpy(e.text.text, text.data() + i, n);
            if (SDL_PushEvent(&e) < 0) return false;
            i += n;
        }
        return true;
    };
}

} // namespace macky::guion
