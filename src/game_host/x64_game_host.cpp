#include "macky/x64_game_host.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cmath>

namespace macky::game {

GamePoint WindowToClient(float wx, float wy, int win_w, int win_h, int client_w, int client_h) {
    GamePoint p;
    if (win_w <= 0 || win_h <= 0 || client_w <= 0 || client_h <= 0) {
        p.inside = false;
        return p;
    }
    p.inside = wx >= 0.0f && wy >= 0.0f && wx < static_cast<float>(win_w) && wy < static_cast<float>(win_h);
    const double fx = std::floor(static_cast<double>(wx) * client_w / win_w);
    const double fy = std::floor(static_cast<double>(wy) * client_h / win_h);
    p.x = static_cast<uint32_t>(std::clamp(fx, 0.0, static_cast<double>(client_w - 1)));
    p.y = static_cast<uint32_t>(std::clamp(fy, 0.0, static_cast<double>(client_h - 1)));
    return p;
}

bool ClientToWindow(int cx, int cy, int win_w, int win_h, int client_w, int client_h, float* wx, float* wy) {
    if (win_w <= 0 || win_h <= 0 || client_w <= 0 || client_h <= 0) return false;
    *wx = static_cast<float>((cx + 0.5) * win_w / client_w);
    *wy = static_cast<float>((cy + 0.5) * win_h / client_h);
    return true;
}

int PixelsToPoints(int pixels, float pixels_per_point) {
    if (!(pixels_per_point > 0.0f)) pixels_per_point = 1.0f;
    return std::max(1, static_cast<int>(std::lround(pixels / pixels_per_point)));
}

std::function<bool(int x, int y, int button)> SdlClickHook(ClientToHostFn to_host) {
    return [to_host = std::move(to_host)](int x, int y, int button) {
        uint32_t window_id = 0;
        float wx = 0.0f, wy = 0.0f;
        if (!to_host || !to_host(x, y, &window_id, &wx, &wy)) return false;
        // SDL2 mouse events carry integer points: the pixel's footprint center, rounded down.
        const int px = static_cast<int>(wx), py = static_cast<int>(wy);
        const uint8_t b = button == 1 ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
        SDL_Event e{};
        e.type = SDL_MOUSEMOTION;
        e.motion.windowID = window_id;
        e.motion.x = px;
        e.motion.y = py;
        if (SDL_PushEvent(&e) < 0) return false;
        for (int down = 1; down >= 0; --down) {
            SDL_Event be{};
            be.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
            be.button.windowID = window_id;
            be.button.button = b;
            be.button.state = down ? SDL_PRESSED : SDL_RELEASED;
            be.button.clicks = 1;
            be.button.x = px;
            be.button.y = py;
            if (SDL_PushEvent(&be) < 0) return false;
        }
        return true;
    };
}

guion::Hooks X64GuionHooks(std::function<X64HybridExecutor*()> exec_now, ClientToHostFn to_host,
                           std::function<void()> quit) {
    guion::Hooks gh;
    gh.game_seconds = [exec_now]() {
        auto* ex = exec_now();
        return ex ? static_cast<double>(ex->VirtualNow()) / 1e6 : 0.0;
    };
    gh.click = [exec_now, c = SdlClickHook(std::move(to_host))](int x, int y, int button) {
        return exec_now() && c(x, y, button);
    };
    gh.key = [exec_now, k = guion::SdlKeyHook()](const std::string& name) { return exec_now() && k(name); };
    gh.text = [exec_now, t = guion::SdlTextHook()](const std::string& text) { return exec_now() && t(text); };
    gh.state = [exec_now](const std::string& name) -> int {
        if (name == "juego") return exec_now() ? 1 : 0;
        return -1;
    };
    gh.quit = std::move(quit);
    return gh;
}

} // namespace macky::game
