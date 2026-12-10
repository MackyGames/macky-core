// Window size from the display: see macky/window_size.hpp.

#include "macky/window_size.hpp"

#import <AppKit/AppKit.h>

#include <SDL2/SDL.h>

#include <algorithm>
#include <cmath>

namespace macky::present {

WindowSize FullscreenArea(int display_w, int display_h, ScreenInsets insets) {
    const int w = display_w - std::max(0, insets.left) - std::max(0, insets.right);
    const int h = display_h - std::max(0, insets.top) - std::max(0, insets.bottom);
    if (w <= 0 || h <= 0) return {0, 0};
    return {static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
}

WindowSize FitWindowToDisplay(int full_w, int full_h, int usable_w, int usable_h, uint32_t max_width,
                              WindowSize fallback, int title_bar) {
    if (full_w <= 0 || full_h <= 0) return fallback;
    if (usable_w <= 0 || usable_h <= title_bar) {
        usable_w = full_w;
        usable_h = full_h + title_bar;
    }
    const double aspect = static_cast<double>(full_w) / full_h;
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

bool DisplayInsets(int display_index, ScreenInsets& insets) {
    insets = {};
    SDL_Rect b{};
    if (SDL_GetDisplayBounds(display_index, &b) != 0) return false;
    @autoreleasepool {
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (screens.count == 0) return false;
        // SDL bounds are top-left based on the primary screen (the first NSScreen, bottom-left based).
        const CGFloat primary_h = screens[0].frame.size.height;
        for (NSScreen* s in screens) {
            const NSRect f = s.frame;
            const CGFloat top = primary_h - (f.origin.y + f.size.height);
            if (std::fabs(f.origin.x - b.x) > 1.0 || std::fabs(top - b.y) > 1.0 || std::fabs(f.size.width - b.w) > 1.0 ||
                std::fabs(f.size.height - b.h) > 1.0) {
                continue;
            }
            const NSEdgeInsets in = s.safeAreaInsets;
            insets.top = static_cast<int>(std::lround(in.top));
            insets.left = static_cast<int>(std::lround(in.left));
            insets.bottom = static_cast<int>(std::lround(in.bottom));
            insets.right = static_cast<int>(std::lround(in.right));
            return true;
        }
    }
    return false;
}

WindowSize PickWindowSizeForDisplay(int display_index, uint32_t max_width, WindowSize fallback) {
    SDL_DisplayMode dm{};
    if (SDL_GetDesktopDisplayMode(display_index, &dm) != 0) return fallback;
    SDL_Rect usable{0, 0, 0, 0};
    if (SDL_GetDisplayUsableBounds(display_index, &usable) != 0) usable = {0, 0, 0, 0};
    int full_w = dm.w, full_h = dm.h;
    ScreenInsets insets;
    SDL_Rect bounds{};
    if (DisplayInsets(display_index, insets) && (insets.top | insets.left | insets.bottom | insets.right) != 0 &&
        SDL_GetDisplayBounds(display_index, &bounds) == 0) {
        // A notch: full screen is the area below it, not the whole panel (points, like usable).
        const WindowSize area = FullscreenArea(bounds.w, bounds.h, insets);
        if (area.w > 0 && area.h > 0) {
            full_w = static_cast<int>(area.w);
            full_h = static_cast<int>(area.h);
        }
    }
    return FitWindowToDisplay(full_w, full_h, usable.w, usable.h, max_width, fallback);
}

WindowSize PickWindowSizeForWindow(SDL_Window* window, uint32_t max_width, WindowSize fallback) {
    const int idx = window ? SDL_GetWindowDisplayIndex(window) : -1;
    return PickWindowSizeForDisplay(idx >= 0 ? idx : DisplayForNewWindow(), max_width, fallback);
}

} // namespace macky::present
