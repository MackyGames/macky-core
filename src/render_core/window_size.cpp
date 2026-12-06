// Window size from the display: see macky/window_size.hpp.

#include "macky/window_size.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cmath>

namespace macky::present {

WindowSize FitWindowToDisplay(int display_w, int display_h, int usable_w, int usable_h, uint32_t max_width,
                              WindowSize fallback, int title_bar) {
    if (display_w <= 0 || display_h <= 0) return fallback;
    if (usable_w <= 0 || usable_h <= title_bar) {
        usable_w = display_w;
        usable_h = display_h + title_bar;
    }
    const double aspect = static_cast<double>(display_w) / display_h;
    const double w = std::min({static_cast<double>(usable_w), static_cast<double>(max_width), (usable_h - title_bar) * aspect});
    const long wi = std::max(1L, std::lround(w));
    const long hi = std::max(1L, std::lround(w / aspect));
    return {static_cast<uint32_t>(wi), static_cast<uint32_t>(hi)};
}

int DisplayForNewWindow() {
    const int n = SDL_GetNumVideoDisplays();
    int mx = 0, my = 0;
    SDL_GetGlobalMouseState(&mx, &my);
    for (int i = 0; i < n; ++i) {
        SDL_Rect r{};
        if (SDL_GetDisplayBounds(i, &r) == 0 && mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h) return i;
    }
    return 0;
}

WindowSize PickWindowSizeForDisplay(int display_index, uint32_t max_width, WindowSize fallback) {
    SDL_DisplayMode dm{};
    if (SDL_GetDesktopDisplayMode(display_index, &dm) != 0) return fallback;
    SDL_Rect usable{0, 0, 0, 0};
    if (SDL_GetDisplayUsableBounds(display_index, &usable) != 0) usable = {0, 0, 0, 0};
    return FitWindowToDisplay(dm.w, dm.h, usable.w, usable.h, max_width, fallback);
}

WindowSize PickWindowSizeForWindow(SDL_Window* window, uint32_t max_width, WindowSize fallback) {
    const int idx = window ? SDL_GetWindowDisplayIndex(window) : -1;
    return PickWindowSizeForDisplay(idx >= 0 ? idx : DisplayForNewWindow(), max_width, fallback);
}

} // namespace macky::present
