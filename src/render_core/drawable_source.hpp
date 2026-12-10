#pragma once

// Objective-C++ only (metal_backend.mm, gpu_metal4.mm). Drawables of a CAMetalLayer without
// blocking the thread that presents (the game thread):
//
// - nextDrawable runs on a serial dispatch queue, ahead of time: after each present the next
//   drawable is requested there (Prefetch), so the next Present usually finds it ready. The
//   blit into the drawable is still recorded by the presenting thread at Present time, on the
//   same queue as the frame's draws, so the order with the recorded commands does not change.
//   DXMT does the equivalent with its encoder thread: the game thread only records the present
//   and nextDrawable runs later (referentes/dxmt/src/d3d11/d3d11_swapchain.cpp:802-809,
//   src/dxmt/dxmt_context.cpp:1087-1105, src/dxmt/dxmt_presenter.cpp:159).
// - Hidden window (minimized, ordered out or fully occluded): no drawable is requested and the
//   frame is skipped. macOS stops returning drawables there and nextDrawable blocks up to 1 s
//   per call (allowsNextDrawableTimeout). DXMT skips the present of a minimized window too
//   (d3d11_swapchain.cpp:745-766). The state comes from the layer's NSView window: read
//   directly on the main thread, otherwise kept by AppKit notifications. Native full screen
//   (Fullscreen) is followed the same way.
// - Interval (D3DPRESENT_INTERVAL / DXGI SyncInterval): 0 turns displaySyncEnabled off, as
//   MoltenVK does for VK_PRESENT_MODE_IMMEDIATE_KHR (referentes/MoltenVK/MoltenVK/MoltenVK/
//   GPUObjects/MVKSwapchain.mm:506, MVKImage.mm:1666); 2..4 also present after a minimum of
//   n refreshes (presentAfterMinimumDuration, as DXMT d3d11_swapchain.cpp:768-772 and
//   dxmt_context.cpp:1101-1104).
// - When the prefetch has not returned yet (every drawable in use: the display or the GPU is
//   behind), Acquire waits for it, as Present blocks on Windows at the render-ahead limit, but
//   at most kWaitCapSeconds, never the 1 s of nextDrawable; past that the frame is skipped.
// The caller counts the Present whether or not it reached the screen.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cstdint>
#include <memory>

namespace macky::present {

class DrawableSource {
public:
    static constexpr double kWaitCapSeconds = 0.1;
    static constexpr double kRefreshSeconds = 1.0 / 60.0; // the D3D9 bridge's virtual refresh too

    DrawableSource();
    ~DrawableSource();
    DrawableSource(const DrawableSource&) = delete;
    DrawableSource& operator=(const DrawableSource&) = delete;

    // nil detaches. Drops a prefetched drawable of the previous layer.
    void SetLayer(CAMetalLayer* layer);
    CAMetalLayer* Layer() const;

    // 0 = immediate, 1..4 = refreshes. Changes displaySyncEnabled only when it changes.
    void SetInterval(uint32_t interval);
    uint32_t Interval() const;
    // Minimum time on screen of the previous frame (presentAfterMinimumDuration), 0 = plain present.
    double MinPresentDuration() const;

    // Host or test override of the window state: -1 automatic (default), 0 visible, 1 hidden.
    void SetHiddenOverride(int hidden);
    bool Visible() const;

    // The layer's window is in native macOS full screen (NSWindowStyleMaskFullScreen, transitions
    // included): the presenter keeps the image's proportions there. Read directly on the main
    // thread, otherwise kept by the AppKit full screen notifications. False without a window.
    bool Fullscreen() const;

    // Presentation straight to the display while in native full screen. On entering full screen and
    // every half second while there, the main thread brings the layer into the state macOS needs to
    // scan it out without the compositor ("Direct" in the Metal HUD instead of "Composited"):
    // opaque, no transform, contentsScale of the screen and drawableSize equal to the layer's pixels
    // (the presenter scales the game's image into it on the GPU), and no ancestor layer painting
    // anything: AppKit fills the window frame's layer with the window background when SDL's content
    // view is not opaque, which alone keeps the window composited (WoWSilicon issue #25, mtld3d
    // issues #1123 / PR #1150). The ancestors get their background back when the window leaves full
    // screen. A window is untouched.
    //
    // What macOS answers, read from the layer (a private CAMetalLayer property, read only when it
    // exists, for diagnostics): 1 Direct, 0 Composited, -1 unknown (not in full screen, or no such
    // property). Changes are logged once to stderr ("[present] pantalla completa: ...").
    int DirectState() const;
    // Raw value behind DirectState (0 = direct), 0 when unknown.
    uint64_t CompositingStatus() const;

    // The drawable for this Present, or nil: frame skipped (hidden, or none in time).
    id<CAMetalDrawable> Acquire();
    // Requests the next drawable in the background. Call after the present was committed.
    void Prefetch();
    // Drops a prefetched drawable: the layer's drawable properties changed (framebufferOnly,
    // pixelFormat) and the next one must be made with them.
    void Discard();

    struct Stats {
        uint64_t acquired = 0;
        uint64_t skipped_hidden = 0;
        uint64_t skipped_busy = 0;   // no drawable within kWaitCapSeconds
        uint64_t waited = 0;         // Presents that found the prefetch still running
    };
    Stats GetStats() const;

    struct State; // implementation (drawable_source.mm), shared with the prefetch queue

private:
    std::shared_ptr<State> s_;
};

} // namespace macky::present
