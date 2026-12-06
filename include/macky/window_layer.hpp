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

} // namespace macky
