#pragma once

#include "macky/dinput8_types.hpp"
#include "macky/x86_hybrid.hpp"

#include <cstdint>

namespace macky {

/**
 * dinput8.dll for guest code: DirectInput8Create (IID_IDirectInput8A) backed by guest COM objects
 * (x86_com): IDirectInput8A and IDirectInputDevice8A for the system keyboard, the system mouse and
 * one game controller.
 *
 * Input comes from `host_state` (the game runner feeds it from its SDL2 event loop; tests write it
 * directly). With host_state == nullptr the shim keeps its own state and, only if SDL2 video is
 * initialized, reads the keyboard and mouse buttons from SDL2 (mouse motion needs host_state).
 * The joystick reads host_state when joystick_connected is set, otherwise the first SDL2 game
 * controller if SDL_INIT_GAMECONTROLLER is up. Without SDL_Init nothing touches SDL2.
 *
 * host_state must outlive the executor. Call after LoadPe (LoadPe resets the trampoline space).
 */
void RegisterDInput8Shims(X86HybridExecutor& exec, DInputHostState* host_state = nullptr);

// DIK_* code for an SDL_Scancode value (0 when DirectInput has no key for it), for runners that
// feed DInputHostState::SetKey from SDL_KEYDOWN / SDL_KEYUP.
uint8_t DikFromSdlScancode(int sdl_scancode);

} // namespace macky
