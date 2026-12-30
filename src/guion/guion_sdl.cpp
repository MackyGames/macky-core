// Default input hooks of macky/guion.hpp for SDL games: synthetic events go through the game's own event loop.

#include "macky/guion.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstring>
#include <memory>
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

namespace {
uint32_t g_text_event_type = 0; // main thread only (SDL's event functions are)
}

uint32_t SdlTextEventType() { return g_text_event_type; }

std::string TakeSdlText(void* data1) {
    std::unique_ptr<std::string> text(static_cast<std::string*>(data1));
    return text ? *text : std::string();
}

std::function<bool(const std::string&)> SdlTextHook() {
    if (g_text_event_type == 0) {
        const uint32_t t = SDL_RegisterEvents(1);
        if (t != static_cast<uint32_t>(-1)) g_text_event_type = t;
    }
    return [](const std::string& text) {
        if (g_text_event_type == 0 || text.empty()) return false;
        SDL_Event e{};
        e.type = g_text_event_type;
        e.user.data1 = new std::string(text);
        if (SDL_PushEvent(&e) < 1) { // 0 = filtered, <0 = error: the event never reaches the loop
            delete static_cast<std::string*>(e.user.data1);
            return false;
        }
        return true;
    };
}

} // namespace macky::guion
