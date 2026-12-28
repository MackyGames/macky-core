#pragma once

#include <string>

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
// back buffer and, in full screen, shows it with its proportions (black bars only when the shapes
// differ, present_fit.hpp). A game whose back buffer has the shape of the full-screen area
// (window_size.hpp) fills the screen, and the presenter brings the layer into the state macOS
// presents directly ("Direct" in the Metal HUD, DrawableSource::DirectState). Leaving full screen
// brings back the window as it was. Call it once, from the main thread, after SDL_CreateWindow.
// Without AppKit (no Cocoa window) it does nothing.
void EnableNativeFullscreen(SDL_Window* window);

// True while the window is in native full screen, transitions included (NSWindowStyleMaskFullScreen,
// what the Metal backend reads to keep the image's proportions). Main thread.
bool WindowInNativeFullscreen(SDL_Window* window);

// A size the game asks for its own window (SetWindowPos), in points. Not applied in native full screen, where it
// would shrink the Metal view inside the screen-sized window and leave the picture in a corner. Returns whether
// the size was applied. Main thread.
bool ResizeWindowForGame(SDL_Window* window, int pt_w, int pt_h);

// Takes the window to native full screen as the green button does (its own Space, Game Mode). Runs at
// the next turn of the main run loop (the window must be on screen first); does nothing when the
// window is already there or EnableNativeFullscreen was not called. Main thread.
void EnterNativeFullscreen(SDL_Window* window);

// Starting in native full screen. The choice, first match wins:
//   1. MACKY_PANTALLA_COMPLETA=1|0 (environment);
//   2. pantalla_completa=1|0 in the game's launch.cfg (the game reads it and passes it as `configured`);
//   3. the state the game was in at its last normal exit (RememberFullscreen);
//   4. a window.
// Values: 1/true/yes/on/si and 0/false/no/off; anything else counts as unset. -1 = unset.
int ParseOnOff(const std::string& value);
bool ResolveStartFullscreen(const char* env_value, int configured, int remembered);

// The remembered state: <state_dir>/pantalla_completa.cfg, one line "pantalla_completa=0|1". -1 when
// there is none. RememberFullscreen writes it from the window's state now (WindowInNativeFullscreen):
// call it at the normal exit, before the window is destroyed. A crash keeps the previous value.
int ReadRememberedFullscreen(const std::string& state_dir);
bool WriteRememberedFullscreen(const std::string& state_dir, bool on); // a launcher's setting
void RememberFullscreen(SDL_Window* window, const std::string& state_dir);

// All of it for a game: resolves the choice (MACKY_PANTALLA_COMPLETA, `configured`, the remembered
// state) and, when it is full screen, calls EnterNativeFullscreen. Call after EnableNativeFullscreen.
// Returns the choice.
bool StartInNativeFullscreenIfWanted(SDL_Window* window, const std::string& state_dir, int configured);

// One window for the player, though the launcher and the game are two programs (macOS cannot share a window
// between them). The launcher (launcher/LauncherHelper.swift, GameWindow) starts the game with
// MACKY_LAUNCHER_WINDOW="x y w h", its frame in AppKit screen points, and stays on screen meanwhile:
//   1. HideUntilTakeOver, right after SDL_CreateWindow(... SDL_WINDOW_HIDDEN): on screen but transparent, so the
//      Metal layer draws as usual;
//   2. TakeOverLauncherWindow, after the first picture is presented: shows it exactly over the launcher, tells the
//      launcher to hide, and grows to its own frame (at once with Reduce Motion). Full screen comes after this;
//   3. ReturnToLauncherWindow, before SDL_DestroyWindow: the launcher shows its window again underneath.
// Main thread. Without the variable, 1 only shows the window and 2 and 3 do nothing.
struct LauncherFrame { double x = 0, y = 0, w = 0, h = 0; };
bool ParseLauncherFrame(const char* text, LauncherFrame& out);
void HideUntilTakeOver(SDL_Window* window);
void TakeOverLauncherWindow(SDL_Window* window);
void ReturnToLauncherWindow(SDL_Window* window);

} // namespace macky
