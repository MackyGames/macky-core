#pragma once

#include <cstdint>

struct SDL_Window;

namespace macky::present {

struct WindowSize {
    uint32_t w = 0, h = 0;
};

// Space a display keeps out of native full screen (points): the safe area insets of NSScreen. On a
// MacBook Pro with a camera housing the top one is the notch strip (38 pt on a 14"/16"); macOS puts
// a full-screen window below it. All zero on a display without a notch.
struct ScreenInsets {
    int top = 0, left = 0, bottom = 0, right = 0;
};

// Pure rule: the area native full screen really uses on a display of display_w x display_h points,
// the whole screen minus `insets`. A non-positive result gives {0, 0}.
WindowSize FullscreenArea(int display_w, int display_h, ScreenInsets insets);

// Pure rule (no SDL): the largest window with the shape of full_w x full_h (the area native full screen
// uses, FullscreenArea) that fits the usable area (below the menu bar, beside the Dock) minus the
// title bar, at most `max_width` wide. The window, and the game's back buffer made at its size, has
// the shape of the full-screen area, so in full screen the image fills it with no bars, and in a
// window it is stretched over the window without bars either. Sizes are in points. An area or usable
// area with a non-positive size gives `fallback`. `usable_h` not taller than the title bar means the
// usable area is unknown: the full-screen area (plus the title bar) stands in for it.
WindowSize FitWindowToDisplay(int full_w, int full_h, int usable_w, int usable_h, uint32_t max_width,
                              WindowSize fallback, int title_bar = 32);

// Display a window about to be created opens on: the one under the mouse, else the primary (0).
// Needs SDL video initialized.
int DisplayForNewWindow();

// Safe area insets of an SDL display (its NSScreen, matched by bounds). False (insets all zero) when
// no NSScreen matches. Main thread, SDL video initialized.
bool DisplayInsets(int display_index, ScreenInsets& insets);

// FitWindowToDisplay for an SDL display: its full-screen area (bounds minus DisplayInsets) and usable
// bounds. A display without insets keeps the desktop mode's shape, exactly as before.
WindowSize PickWindowSizeForDisplay(int display_index, uint32_t max_width, WindowSize fallback);

// Same for the display an existing window is on (SDL_GetWindowDisplayIndex).
WindowSize PickWindowSizeForWindow(SDL_Window* window, uint32_t max_width, WindowSize fallback);

} // namespace macky::present
