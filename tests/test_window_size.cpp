// FitWindowToDisplay: the window keeps the screen's aspect ratio inside the usable area.

#include "macky/window_size.hpp"

#include <SDL2/SDL.h>

#include <cassert>
#include <cmath>
#include <iostream>

using macky::present::FitWindowToDisplay;
using macky::present::WindowSize;

int main() {
    const WindowSize fb{1280, 720};
    // MacBook 16:10 (1728x1117 points, menu bar 38 + Dock): height-limited, aspect kept.
    WindowSize s = FitWindowToDisplay(1728, 1117, 1728, 1050, 1920, fb);
    assert(s.w == 1575 && s.h == 1018); // (1050-32) * 1728/1117
    // 4K-looking external monitor at 2560x1440 points: the width cap wins, 16:9 kept.
    s = FitWindowToDisplay(2560, 1440, 2560, 1400, 1920, fb);
    assert(s.w == 1920 && s.h == 1080);
    // Cap of the game is a parameter.
    s = FitWindowToDisplay(2560, 1440, 2560, 1400, 1600, fb);
    assert(s.w == 1600 && s.h == 900);
    // Small display: the usable area limits, never the cap.
    s = FitWindowToDisplay(1280, 800, 1280, 770, 1920, fb);
    assert(s.w == 1181 && s.h == 738);
    // Unknown usable area: the display size stands in for it.
    s = FitWindowToDisplay(1440, 900, 0, 0, 1920, fb);
    assert(s.w == 1440 && s.h == 900);
    // No display: the fallback.
    s = FitWindowToDisplay(0, 0, 0, 0, 1920, fb);
    assert(s.w == 1280 && s.h == 720);
    // Shape check: the aspect of the window matches the screen's within rounding.
    s = FitWindowToDisplay(1512, 982, 1512, 944, 1920, fb);
    assert(std::abs(static_cast<double>(s.w) / s.h - 1512.0 / 982.0) < 0.002);
    if (SDL_Init(SDL_INIT_VIDEO) == 0) {
        const int d = macky::present::DisplayForNewWindow();
        assert(d >= 0 && d < SDL_GetNumVideoDisplays());
        const WindowSize w = macky::present::PickWindowSizeForDisplay(d, 1920, fb);
        assert(w.w > 0 && w.h > 0 && w.w <= 1920);
        SDL_Quit();
    }
    std::cout << "[test_window_size] FitWindowToDisplay: aspect, usable area, cap and fallback OK.\n";
    return 0;
}
