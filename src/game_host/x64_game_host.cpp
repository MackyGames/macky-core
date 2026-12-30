#include "macky/x64_game_host.hpp"

#include "macky/dev_console_x64.hpp"
#include "macky/diag_export.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace macky::game {

namespace {

// Where GpuPresenter draws the game's image in the window, in points (GpuPresenter::FitRect without its pixel rounding).
struct Shown {
    double x, y, w, h;
};
Shown ShownIn(int win_w, int win_h, int client_w, int client_h) {
    const double f = std::min(double(win_w) / client_w, double(win_h) / client_h);
    const double w = client_w * f, h = client_h * f;
    return {(win_w - w) / 2.0, (win_h - h) / 2.0, w, h};
}

} // namespace

void ClientPixels(int pt_w, int pt_h, int px_w, int px_h, int screen_pt_w, int panel_px_w, int* cw, int* ch) {
    *cw = px_w;
    *ch = px_h;
    if (pt_w <= 0 || pt_h <= 0 || screen_pt_w <= 0 || panel_px_w <= 0) return;
    const double scale = static_cast<double>(panel_px_w) / screen_pt_w;
    const int w = static_cast<int>(pt_w * scale + 0.5), h = static_cast<int>(pt_h * scale + 0.5);
    if (w >= px_w || h >= px_h) return;
    *cw = w;
    *ch = h;
}

GamePoint WindowToClient(float wx, float wy, int win_w, int win_h, int client_w, int client_h) {
    GamePoint p;
    if (win_w <= 0 || win_h <= 0 || client_w <= 0 || client_h <= 0) {
        p.inside = false;
        return p;
    }
    const Shown s = ShownIn(win_w, win_h, client_w, client_h);
    constexpr double kEdge = 1e-6;   // a point on the edge between two pixels belongs to the second one, whatever the rounding
    const double fx = std::floor((wx - s.x) * client_w / s.w + kEdge);
    const double fy = std::floor((wy - s.y) * client_h / s.h + kEdge);
    p.inside = fx >= 0.0 && fy >= 0.0 && fx < client_w && fy < client_h;
    p.x = static_cast<uint32_t>(std::clamp(fx, 0.0, static_cast<double>(client_w - 1)));
    p.y = static_cast<uint32_t>(std::clamp(fy, 0.0, static_cast<double>(client_h - 1)));
    return p;
}

bool ClientToWindow(int cx, int cy, int win_w, int win_h, int client_w, int client_h, float* wx, float* wy) {
    if (win_w <= 0 || win_h <= 0 || client_w <= 0 || client_h <= 0) return false;
    const Shown s = ShownIn(win_w, win_h, client_w, client_h);
    *wx = static_cast<float>(s.x + (cx + 0.5) * s.w / client_w);
    *wy = static_cast<float>(s.y + (cy + 0.5) * s.h / client_h);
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
    // Post WM_CHAR directly: Homebrew's sdl2-compat 2.32.76 segfaults on synthetic SDL_PushEvent(SDL_TEXTINPUT).
    gh.text = [exec_now](const std::string& text) {
        auto* ex = exec_now();
        if (!ex) return false;
        X64Guest guest(*ex);
        PostText(guest, text);
        return true;
    };
    gh.state = [exec_now](const std::string& name) -> int {
        if (name == "game" || name == "juego") return exec_now() ? 1 : 0;
        return -1;
    };
    gh.quit = std::move(quit);
    return gh;
}

void InstallX64Services(const ServicesOptions& o, const X64HybridExecutor& exec, const std::atomic<bool>* running) {
    devconsole::Options dc;
    dc.app_name = o.app_name;
    dc.enabled_by_config = o.dev_console;
    dc.frame_budget_ms = o.frame_budget_ms;
    dc.probe = devconsole::MakeX64Probe(exec, running);
    devconsole::Install(dc);

    const char* coverage = std::getenv("MACKY_COVERAGE");
    diag::Options dg;
    dg.app_name = o.app_name;
    dg.exe_path = o.exe_path;
    dg.shader_cache_dir = o.shader_cache_dir;
    dg.coverage_dir = coverage && *coverage ? coverage : o.coverage_dir;
    dg.extra_info = {{"game", o.game_id}};
    diag::Install(dg);
    InstallSharedCache(o, "");   // pipelines only: the x64 guest keeps no coverage map to share
}

} // namespace macky::game
