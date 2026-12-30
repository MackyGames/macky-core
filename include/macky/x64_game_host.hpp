#pragma once

// Host glue between SDL and a 64-bit game on X64HybridExecutor (AoM Retold first), the x64 counterpart of
// x86_game_host.hpp:
//   - Retina: the guest works in screen pixels (DXGI outputs, GetSystemMetrics, GetClientRect), the SDL window in
//     points. A guest window of W x H pixels is a host window of W / s x H / s points (s = pixels per point), as a
//     DPI-aware Windows game on that panel would get; a host point maps back to guest client pixels through the
//     real sizes of both, so a window macOS resized or clamped still lands where the pointer is.
//   - SdlClickHook: a synthetic click pushed into SDL's queue at the window point of a guest client pixel, so it
//     takes exactly the physical mouse's path (SDL -> GuestInput -> HostInput -> WM_* in the game's queue).
//   - InstallX64Services: the app's menus (development console, export of performance data).
//   - X64GuionHooks: the in-game test script's hooks (guion.hpp) over the 64-bit executor.

#include "macky/game_input.hpp"
#include "macky/guion.hpp"
#include "macky/x86_game_host.hpp"   // ServicesOptions

#include <atomic>
#include <cstdint>
#include <functional>

namespace macky {
class X64HybridExecutor;
} // namespace macky

namespace macky::game {

// Client size, in guest pixels, for a window the player resized to pt_w x pt_h points with a px_w x px_h drawable.
// With a scaled desktop ("More Space") the drawable has more pixels than the panel shows (3600 over 3024); DXGI
// reports the panel's native mode, so the client gets the pixels the panel gives that window, never more.
// screen_pt_w: width of the window's screen in points; panel_px_w: its native width (0 = unknown: the drawable's size).
void ClientPixels(int pt_w, int pt_h, int px_w, int px_h, int screen_pt_w, int panel_px_w, int* cw, int* ch);

// Window point (SDL points, origin at the client's top left) -> guest client pixel. The window is win_w x win_h
// points, the guest client client_w x client_h pixels. In a window of another shape the image is centered with black bars
// (GpuPresenter), and the point is measured on the image. inside = false on the bars and outside (motion still clamped).
GamePoint WindowToClient(float wx, float wy, int win_w, int win_h, int client_w, int client_h);
// Guest client pixel -> window point (the center of the pixel's footprint). False for empty sizes.
bool ClientToWindow(int cx, int cy, int win_w, int win_h, int client_w, int client_h, float* wx, float* wy);
// Guest pixels -> host points for a window size (at least 1).
int PixelsToPoints(int pixels, float pixels_per_point);

// Where a guest client pixel is on the host: the SDL window id and the window point. False when there is no
// window yet (the script retries).
using ClientToHostFn = std::function<bool(int cx, int cy, uint32_t* window_id, float* wx, float* wy)>;

// Pushes SDL_MOUSEMOTION + SDL_MOUSEBUTTONDOWN + SDL_MOUSEBUTTONUP at the window point of guest client pixel
// (x, y); button 0 = left, 1 = right. Needs SDL's event queue (SDL_INIT_EVENTS).
std::function<bool(int x, int y, int button)> SdlClickHook(ClientToHostFn to_host);

// Hooks for macky::guion over the 64-bit executor (exec_now() is null until the game runs): virtual game clock,
// click through SdlClickHook, keys through SDL's queue, text directly as WM_CHAR (avoiding sdl2-compat's synthetic
// SDL_TEXTINPUT crash), the state "game" (alias "juego") and `quit`. No drawn-frame
// counter or frame capture on the D3D12 path yet: scripts wait with wait_log on the "[dxgi] present dump #N"
// or "[x64 d3d12] Present #N" lines and take pictures with MACKY_DUMP_PRESENT_*.
guion::Hooks X64GuionHooks(std::function<X64HybridExecutor*()> exec_now, ClientToHostFn to_host,
                           std::function<void()> quit);

// InstallX86Services for a 64-bit game: View > development console (probing `exec` while `running`) and Help > export
// of performance data. The shared cache stays out: its seeds are x86 modules. Main thread, after SDL_Init, before the game runs;
// `exec` and `running` must outlive the app.
void InstallX64Services(const ServicesOptions& o, const X64HybridExecutor& exec, const std::atomic<bool>* running);

} // namespace macky::game
