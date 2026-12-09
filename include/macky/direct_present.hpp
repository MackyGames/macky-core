#pragma once

#include <cstdint>

struct SDL_Window;

namespace macky {
class X86HybridExecutor;
}

namespace macky::present {

// Direct presentation of an x86 guest's D3D9 back buffer on the window's CAMetalLayer (GPU, no
// readback), with the hand-off from the host's own loading screen:
//
//   DirectPresent dp(window);                // after IDirect3D9::CreateDevice made the Metal view
//   // worker thread, once the executor exists:
//   if (!dp.Attach(exec)) exec.SetPresentFrameCallback(...);   // CPU readback fallback
//   // main loop, every iteration:
//   dp.Update(exec);                         // exec may be nullptr (still loading)
//   if (!dp.GameOnScreen()) DrawLoadingScreen();   // the host never presents again after the hand-off
//
// Direct mode needs a CAMetalLayer already on the window (see FindWindowMetalLayer) and
// MACKY_PRESENT_CPU unset or 0; otherwise Direct() is false and the caller keeps the CPU path.
class DirectPresent {
public:
    explicit DirectPresent(SDL_Window* window);
    // For tests and tools: the layer (or nullptr) is given.
    DirectPresent(void* ca_metal_layer, bool allow_direct);

    bool Direct() const { return layer_ != nullptr; }
    void* Layer() const { return layer_; }

    // Direct: hands the layer to `exec` (SetPresentMetalLayer) and holds the layer until the
    // first frame with draws (SetPresentHoldUntilDrawn). Returns false (does nothing) when not
    // Direct(), so the caller installs the frame callback.
    bool Attach(X86HybridExecutor& exec) const;

    // Main thread, each loop turn. Latches GameOnScreen() once the guest presented a frame with
    // draws; returns it. Never goes back to false.
    bool Update(const X86HybridExecutor* exec);
    bool GameOnScreen() const { return game_on_screen_; }
    // Presents with draws seen at the last Update (0 before / in CPU mode).
    uint64_t DrawnPresents() const { return drawn_; }
    // Guest back buffer size of the last Update (0 before the first Present).
    uint32_t FrameWidth() const { return fw_; }
    uint32_t FrameHeight() const { return fh_; }

private:
    void* layer_ = nullptr;
    bool game_on_screen_ = false;
    uint64_t drawn_ = 0;
    uint32_t fw_ = 0, fh_ = 0;
};

// Window point -> guest client coordinates when the whole back buffer (frame_w x frame_h) is
// stretched over the whole window (win_w x win_h), as the direct presentation does. The result is
// clamped to the client area (client_w x client_h <= frame): a game whose window is smaller than
// its back buffer. Sizes of 0 map to 0.
void MapWindowPointToGame(float x, float y, float win_w, float win_h, uint32_t frame_w, uint32_t frame_h,
                          uint32_t client_w, uint32_t client_h, uint32_t& gx, uint32_t& gy);

// Same, for a presentation that keeps the image's proportions (`keep_aspect`: the window is in native
// macOS full screen, WindowInNativeFullscreen; the backend then draws the image in ShownRect with black
// bars around it). The point is mapped through that rectangle. Returns false when it lies on a bar
// (gx, gy are then the nearest edge of the game): the host drops clicks and scrolls there. With
// `keep_aspect` false it is the function above and always returns true.
bool MapWindowPointToGame(float x, float y, float win_w, float win_h, uint32_t frame_w, uint32_t frame_h,
                          uint32_t client_w, uint32_t client_h, bool keep_aspect, uint32_t& gx, uint32_t& gy);

} // namespace macky::present
