#pragma once

#include <cstdint>

struct SDL_Window;

namespace macky::present {

struct WindowSize {
    uint32_t w = 0, h = 0;
};

// Pure rule (no SDL): the largest window with the display's aspect ratio that fits the usable area
// (below the menu bar, beside the Dock) minus the title bar, at most `max_width` wide. The window
// keeps the screen's shape, so a back buffer of this size can be stretched over it without bars.
// Sizes are in points. A display or usable area with a non-positive size gives `fallback`.
// `usable_h` not taller than the title bar means the usable area is unknown: the display size
// (plus the title bar, which the display height does not include) stands in for it.
WindowSize FitWindowToDisplay(int display_w, int display_h, int usable_w, int usable_h, uint32_t max_width,
                              WindowSize fallback, int title_bar = 32);

// Display a window about to be created opens on: the one under the mouse, else the primary (0).
// Needs SDL video initialized.
int DisplayForNewWindow();

// FitWindowToDisplay for an SDL display (desktop mode + usable bounds).
WindowSize PickWindowSizeForDisplay(int display_index, uint32_t max_width, WindowSize fallback);

// Same for the display an existing window is on (SDL_GetWindowDisplayIndex).
WindowSize PickWindowSizeForWindow(SDL_Window* window, uint32_t max_width, WindowSize fallback);

} // namespace macky::present
