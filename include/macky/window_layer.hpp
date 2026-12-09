#pragma once

struct SDL_Window;

namespace macky {

// The CAMetalLayer of the Metal view already attached to `window` (made by SDL_Metal_CreateView,
// e.g. inside IDirect3D9::CreateDevice), as a void* so this header stays C++. nullptr when the
// window has no such view. Never creates a view or a layer, so a host that wants the guest to
// present straight to its window does not end up with two layers on it. The view is an SDL
// view, hence the layer's delegate: the presenter finds the window through it to skip frames
// while the window is hidden, minimized or occluded.
//
// Call it from the main thread. The layer is owned by the host device's view: it stays valid
// until that device is released, and the pointer is not retained.
void* FindWindowMetalLayer(SDL_Window* window);

// Native macOS full screen for a game window: the green button, Window > Toggle Full Screen
// (Ctrl+Cmd+F, the menu SDL creates) and the system shortcut take it to its own Space, where macOS
// turns Game Mode on (with LSSupportsGameMode in the Info.plist, macky_game_info_plist in CMake).
// SDL only allows that for resizable windows, so the window becomes resizable; its content keeps
// the shape it has now (contentAspectRatio) and at least half its size, so a resize never
// distorts the image. The game's resolution does not change: the direct presentation keeps the
// back buffer and, in full screen, shows it with its proportions and black bars (present_fit.hpp).
// Leaving full screen brings back the window as it was. Call it once, from the main thread, after
// SDL_CreateWindow. Without AppKit (no Cocoa window) it does nothing.
void EnableNativeFullscreen(SDL_Window* window);

// True while the window is in native full screen, transitions included (NSWindowStyleMaskFullScreen,
// what the Metal backend reads to keep the image's proportions). Main thread.
bool WindowInNativeFullscreen(SDL_Window* window);

} // namespace macky
