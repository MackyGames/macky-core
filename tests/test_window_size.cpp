// FitWindowToDisplay: the window keeps the shape of the area native full screen uses (the whole
// screen, or the part below the notch) inside the usable area.

#include "macky/present_fit.hpp"
#include "macky/window_size.hpp"

#include <SDL2/SDL.h>

#include <cassert>
#include <cmath>
#include <iostream>

using macky::present::FitWindowToDisplay;
using macky::present::FullscreenArea;
using macky::present::ScreenInsets;
using macky::present::WindowSize;

// MacBook Pro 14" measured on 2026-12-09: 1800x1169 points at 2x, notch 38 pt, usable area below
// the menu bar and beside the Dock 1800x1040. Native full screen is 1800x1131 (3600x2262 px).
static void TestNotch() {
    const WindowSize fb{1280, 720};
    const WindowSize area = FullscreenArea(1800, 1169, ScreenInsets{38, 0, 0, 0});
    assert(area.w == 1800 && area.h == 1131);
    const WindowSize s = FitWindowToDisplay(static_cast<int>(area.w), static_cast<int>(area.h), 1800, 1040, 1920, fb);
    assert(s.w == 1604 && s.h == 1008); // (1040-32) * 1800/1131, the shape of the area below the notch
    assert(s.w <= 1800 && s.h + 32 <= 1040); // the window still fits the usable area
    // The back buffer made at that size fills the full-screen drawable: no bars, the mouse rectangle is
    // the whole window.
    const macky::present::PixelRect r = macky::present::AspectFitRect(s.w, s.h, 3600, 2262);
    assert(r.x == 0 && r.y == 0 && r.w == 3600 && r.h == 2262);
    const macky::present::PointRect p = macky::present::ShownRect(1800.0f, 1131.0f, s.w, s.h, true);
    assert(p.x == 0.0f && p.y == 0.0f && p.w == 1800.0f && p.h == 1131.0f);
    // What the window was before (the whole panel's shape, 1552x1008): pillarbox in full screen.
    const WindowSize old = FitWindowToDisplay(1800, 1169, 1800, 1040, 1920, fb);
    assert(old.w == 1552 && old.h == 1008);
    const macky::present::PixelRect bars = macky::present::AspectFitRect(old.w, old.h, 3600, 2262);
    assert(bars.x > 0 && bars.w < 3600 && bars.h == 2262);
    // Notch on a 16": 1728x1117 points, 38 pt notch -> 1728x1079.
    const WindowSize a16 = FullscreenArea(1728, 1117, ScreenInsets{38, 0, 0, 0});
    assert(a16.w == 1728 && a16.h == 1079);
    const WindowSize s16 = FitWindowToDisplay(1728, 1079, 1728, 1050, 1920, fb);
    assert(std::abs(static_cast<double>(s16.w) / s16.h - 1728.0 / 1079.0) < 0.002);
    assert(macky::present::SameShape(s16.w, s16.h, 3456, 2158));
}

// A display without a notch: the full-screen area is the screen and the size is exactly the old one.
static void TestNoNotch() {
    const WindowSize fb{1280, 720};
    const WindowSize area = FullscreenArea(1440, 900, ScreenInsets{});
    assert(area.w == 1440 && area.h == 900);
    const WindowSize s = FitWindowToDisplay(1440, 900, 1440, 875, 1920, fb);
    const WindowSize same = FitWindowToDisplay(static_cast<int>(area.w), static_cast<int>(area.h), 1440, 875, 1920, fb);
    assert(s.w == same.w && s.h == same.h && s.w == 1349 && s.h == 843);
    assert(macky::present::SameShape(s.w, s.h, 2880, 1800));
    // External 16:9 monitor: no insets, 16:9 window.
    const WindowSize ext = FitWindowToDisplay(2560, 1440, 2560, 1415, 1920, fb);
    assert(ext.w == 1920 && ext.h == 1080);
    // Insets that eat the screen: no area, and the size falls back.
    const WindowSize none = FullscreenArea(100, 50, ScreenInsets{60, 0, 0, 0});
    assert(none.w == 0 && none.h == 0);
    const WindowSize f = FitWindowToDisplay(static_cast<int>(none.w), static_cast<int>(none.h), 100, 50, 1920, fb);
    assert(f.w == fb.w && f.h == fb.h);
    // Negative insets are ignored.
    const WindowSize neg = FullscreenArea(1440, 900, ScreenInsets{-5, -5, 0, 0});
    assert(neg.w == 1440 && neg.h == 900);
}

int main() {
    TestNotch();
    TestNoNotch();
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
        ScreenInsets in;
        if (macky::present::DisplayInsets(d, in)) {
            assert(in.top >= 0 && in.left >= 0 && in.bottom >= 0 && in.right >= 0);
            SDL_Rect b{};
            SDL_GetDisplayBounds(d, &b);
            const WindowSize area = FullscreenArea(b.w, b.h, in);
            // The window has the full-screen area's shape (the notch, if any, taken out).
            assert(macky::present::SameShape(w.w, w.h, area.w, area.h));
            std::cout << "[test_window_size] display " << d << ": " << b.w << "x" << b.h << " pt, notch " << in.top
                      << " pt -> full screen " << area.w << "x" << area.h << ", window " << w.w << "x" << w.h << "\n";
        }
        SDL_Quit();
    }
    std::cout << "[test_window_size] FitWindowToDisplay: aspect, usable area, cap and fallback; notch (area below it, no bars) and no notch OK.\n";
    return 0;
}
