// FindWindowMetalLayer finds the layer of the view SDL_Metal_CreateView already put on a window
// (it never makes a second one), and that layer's delegate is that SDL view (what the presenter
// needs to see the window hidden / minimized / occluded). DirectPresent's decision logic and
// mouse mapping are checked too. Needs a window server for the window part; with none (SSH,
// CI) that part says so and the test still passes.

#include "macky/direct_present.hpp"
#include "macky/present_fit.hpp"
#include "macky/window_layer.hpp"
#include "macky/x86_hybrid.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <iostream>

static void TestMapping() {
    using macky::present::MapWindowPointToGame;
    uint32_t gx = 9, gy = 9;
    // Back buffer 1552x1008 over a 1552x1008 window, client 1542x998: 1:1, clamped at the client edge.
    MapWindowPointToGame(100.5f, 200.0f, 1552, 1008, 1552, 1008, 1542, 998, gx, gy);
    assert(gx == 100 && gy == 200);
    MapWindowPointToGame(1551.0f, 1007.0f, 1552, 1008, 1552, 1008, 1542, 998, gx, gy);
    assert(gx == 1541 && gy == 997);
    // Stretched: a 2x bigger window than the frame halves the coordinate.
    MapWindowPointToGame(800.0f, 600.0f, 1600, 1200, 800, 600, 800, 600, gx, gy);
    assert(gx == 400 && gy == 300);
    MapWindowPointToGame(-5.0f, -5.0f, 1600, 1200, 800, 600, 800, 600, gx, gy);
    assert(gx == 0 && gy == 0);
    MapWindowPointToGame(5.0f, 5.0f, 0, 0, 0, 0, 0, 0, gx, gy);
    assert(gx == 0 && gy == 0);
}

// Native full screen keeps the image's proportions: the rectangle (pixels for the backend, points for
// the mouse) and the mouse mapping through it, bars included. A window keeps the old stretch.
static void TestAspectFit() {
    using macky::present::AspectFitRect;
    using macky::present::MapWindowPointToGame;
    using macky::present::PixelRect;
    using macky::present::PointRect;
    using macky::present::ShownRect;
    auto same = [](PixelRect r, int64_t x, int64_t y, int64_t w, int64_t h) { return r.x == x && r.y == y && r.w == w && r.h == h; };
    // Same shape (the window today, the drawable at 2x): the whole surface, the old path.
    assert(same(AspectFitRect(1552, 1008, 3104, 2016), 0, 0, 3104, 2016));
    assert(same(AspectFitRect(64, 48, 64, 48), 0, 0, 64, 48));
    // 16:10 image on a 16:9 screen (3456x1944 px): pillarbox, full height.
    assert(same(AspectFitRect(1600, 1000, 3456, 1944), 173, 0, 3110, 1944));
    // 4:3 image on 16:9: wider bars left and right, both the same size.
    const PixelRect p43 = AspectFitRect(800, 600, 1920, 1080);
    assert(same(p43, 240, 0, 1440, 1080) && p43.x == 1920 - p43.x - p43.w);
    // 16:9 image on a 16:10 screen (wider image): letterbox, full width.
    assert(same(AspectFitRect(1920, 1080, 2880, 1800), 0, 90, 2880, 1620));
    // Odd leftover: the extra pixel goes to the right / bottom bar.
    const PixelRect odd = AspectFitRect(10, 10, 15, 10);
    assert(same(odd, 2, 0, 10, 10));
    // Degenerate sizes: the whole surface, nothing divided by zero.
    assert(same(AspectFitRect(0, 0, 100, 50), 0, 0, 100, 50));
    assert(same(AspectFitRect(100, 50, 0, 0), 0, 0, 0, 0));

    // Points: the same rectangle as the pixels at 2x (to under a point).
    const PointRect pts = ShownRect(1728.0f, 972.0f, 1600, 1000, true);
    assert(std::fabs(pts.x - 86.0f) < 0.5f && std::fabs(pts.y) < 0.01f && std::fabs(pts.w - 1555.0f) < 0.5f && std::fabs(pts.h - 972.0f) < 0.01f);
    const PointRect off = ShownRect(1728.0f, 972.0f, 1600, 1000, false);
    assert(off.x == 0.0f && off.y == 0.0f && off.w == 1728.0f && off.h == 972.0f);

    // Mouse: 800x600 game on a 1600x900 full screen: image at x 200..1400, scale 1.5.
    uint32_t gx = 9, gy = 9;
    assert(MapWindowPointToGame(800.0f, 450.0f, 1600, 900, 800, 600, 800, 600, true, gx, gy));
    assert(gx == 400 && gy == 300);
    assert(MapWindowPointToGame(200.0f, 0.0f, 1600, 900, 800, 600, 800, 600, true, gx, gy));
    assert(gx == 0 && gy == 0);
    assert(MapWindowPointToGame(1399.0f, 899.0f, 1600, 900, 800, 600, 800, 600, true, gx, gy));
    assert(gx == 799 && gy == 599);
    // On the bars: false, clamped to the nearest edge.
    assert(!MapWindowPointToGame(100.0f, 450.0f, 1600, 900, 800, 600, 800, 600, true, gx, gy));
    assert(gx == 0 && gy == 300);
    assert(!MapWindowPointToGame(1500.0f, 10.0f, 1600, 900, 800, 600, 800, 600, true, gx, gy));
    assert(gx == 799 && gy == 6);
    // Letterbox (image wider than the screen): bars above and below.
    assert(!MapWindowPointToGame(500.0f, 10.0f, 1000, 1000, 800, 400, 800, 400, true, gx, gy));
    assert(MapWindowPointToGame(500.0f, 500.0f, 1000, 1000, 800, 400, 800, 400, true, gx, gy));
    assert(gx == 400 && gy == 200);
    // Client smaller than the frame still clamps to the client.
    assert(MapWindowPointToGame(1399.0f, 899.0f, 1600, 900, 800, 600, 790, 590, true, gx, gy));
    assert(gx == 789 && gy == 589);
    // keep_aspect false: exactly the old mapping, always "inside".
    uint32_t ox = 0, oy = 0;
    for (float x : {0.0f, 10.5f, 777.0f, 1599.0f}) {
        for (float y : {0.0f, 333.3f, 899.0f}) {
            assert(MapWindowPointToGame(x, y, 1600, 900, 800, 600, 790, 590, false, gx, gy));
            MapWindowPointToGame(x, y, 1600, 900, 800, 600, 790, 590, ox, oy);
            assert(gx == ox && gy == oy);
        }
    }
    // Same shape in full screen: the same points as the stretch.
    for (float x : {0.0f, 400.0f, 1599.0f}) {
        assert(MapWindowPointToGame(x, 600.0f, 1600, 1200, 800, 600, 800, 600, true, gx, gy));
        MapWindowPointToGame(x, 600.0f, 1600, 1200, 800, 600, 800, 600, ox, oy);
        assert(gx == ox && gy == oy);
    }
}

static void TestDecision() {
    using macky::present::DirectPresent;
    int dummy = 0;
    DirectPresent none(nullptr, true);
    assert(!none.Direct());
    macky::X86HybridExecutor exec;
    assert(!none.Attach(exec) && exec.PresentMetalLayer() == nullptr);
    assert(!none.Update(&exec) && !none.GameOnScreen());
    DirectPresent forced(&dummy, false); // MACKY_PRESENT_CPU: layer present but not allowed
    assert(!forced.Direct());
    DirectPresent dp(&dummy, true);
    assert(dp.Direct() && dp.Attach(exec));
    assert(exec.PresentMetalLayer() == &dummy && exec.PresentHoldUntilDrawn());
    assert(!dp.Update(nullptr) && !dp.GameOnScreen()); // executor not there yet: the host keeps the screen
    assert(!dp.Update(&exec)); // no Present yet
    exec.NotePresent(64, 48, false);
    assert(!dp.Update(&exec) && dp.FrameWidth() == 64 && dp.FrameHeight() == 48); // an empty frame does not hand off
    exec.NotePresent(64, 48, true);
    assert(dp.Update(&exec) && dp.GameOnScreen() && dp.DrawnPresents() == 1);
    assert(dp.Update(nullptr)); // latched
}

int main() {
    TestMapping();
    TestAspectFit();
    TestDecision();
    std::cout << "[test_window_layer] DirectPresent decision, hand-off latch, mouse mapping and full screen proportions (bars) OK.\n";
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::cout << "[test_window_layer] no video (" << SDL_GetError() << "): window part skipped\n";
        return 0;
    }
    SDL_Window* w = SDL_CreateWindow("test_window_layer", 0, 0, 64, 48, SDL_WINDOW_METAL | SDL_WINDOW_HIDDEN);
    if (!w) {
        std::cout << "[test_window_layer] no Metal window (" << SDL_GetError() << "): window part skipped\n";
        SDL_Quit();
        return 0;
    }
    assert(macky::FindWindowMetalLayer(nullptr) == nullptr);
    assert(macky::FindWindowMetalLayer(w) == nullptr); // no Metal view yet: nothing is created
    unsetenv("MACKY_PRESENT_CPU");
    assert(!macky::present::DirectPresent(w).Direct());
    SDL_MetalView view = SDL_Metal_CreateView(w);
    assert(view);
    void* layer = SDL_Metal_GetLayer(view);
    assert(layer);
    assert(macky::FindWindowMetalLayer(w) == layer);
    assert(macky::FindWindowMetalLayer(w) == layer); // idempotent
    // The SDL view is the layer's delegate and reaches the window: the hidden-window detection needs both.
    CAMetalLayer* cl = (__bridge CAMetalLayer*)layer;
    assert([cl.delegate isKindOfClass:[NSView class]]);
    assert(((NSView*)cl.delegate).window != nil);
    assert(macky::present::DirectPresent(w).Layer() == layer);
    setenv("MACKY_PRESENT_CPU", "1", 1);
    assert(!macky::present::DirectPresent(w).Direct());
    unsetenv("MACKY_PRESENT_CPU");
    // Native full screen: the window becomes eligible (FullScreenPrimary, what the green button and
    // Ctrl+Cmd+F need) and keeps its shape on resize; it is not in full screen yet.
    NSWindow* nsw = ((NSView*)cl.delegate).window;
    const NSSize before = [nsw contentRectForFrameRect:nsw.frame].size;
    assert(!macky::WindowInNativeFullscreen(w) && !macky::WindowInNativeFullscreen(nullptr));
    assert((nsw.collectionBehavior & NSWindowCollectionBehaviorFullScreenPrimary) == 0);
    macky::EnableNativeFullscreen(w);
    macky::EnableNativeFullscreen(nullptr);
    assert((nsw.collectionBehavior & NSWindowCollectionBehaviorFullScreenPrimary) != 0);
    assert((SDL_GetWindowFlags(w) & SDL_WINDOW_RESIZABLE) != 0);
    assert(nsw.contentAspectRatio.width == before.width && nsw.contentAspectRatio.height == before.height);
    const NSSize after = [nsw contentRectForFrameRect:nsw.frame].size;
    assert(after.width == before.width && after.height == before.height); // the window itself does not change
    assert(!macky::WindowInNativeFullscreen(w));
    SDL_Metal_DestroyView(view);
    assert(macky::FindWindowMetalLayer(w) == nullptr);
    SDL_DestroyWindow(w);
    SDL_Quit();
    std::cout << "[test_window_layer] FindWindowMetalLayer: existing view's layer, SDL view is its delegate, none created; EnableNativeFullscreen makes the window FullScreenPrimary with its shape locked OK.\n";
    return 0;
}
