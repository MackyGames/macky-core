// Default input hooks of macky/guion.hpp for SDL games: synthetic events go through the game's own event loop.

#include "macky/guion.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace macky::guion {

std::function<bool(const std::string&)> SdlKeyHook() {
    return [](const std::string& name) {
        std::vector<std::string> mod_names;
        std::string key;
        SplitKeyChord(name, &mod_names, &key);
        std::vector<SDL_Scancode> keys;
        for (const std::string& m : mod_names) keys.push_back(SDL_GetScancodeFromName(m.c_str()));
        keys.push_back(SDL_GetScancodeFromName(key.c_str()));
        for (SDL_Scancode sc : keys)
            if (sc == SDL_SCANCODE_UNKNOWN) return false;
        SDL_Window* w = SDL_GetKeyboardFocus();
        auto push = [&](SDL_Scancode sc, bool down) {
            SDL_Event e{};
            e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
            e.key.windowID = w ? SDL_GetWindowID(w) : 0;
            e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
            e.key.keysym.scancode = sc;
            e.key.keysym.sym = SDL_GetKeyFromScancode(sc);
            return SDL_PushEvent(&e) >= 0;
        };
        for (SDL_Scancode sc : keys) // modifiers first, the key last
            if (!push(sc, true)) return false;
        for (size_t i = keys.size(); i-- > 0;) // the key first, then the modifiers in reverse
            if (!push(keys[i], false)) return false;
        return true;
    };
}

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
