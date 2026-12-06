// FindWindowMetalLayer finds the layer of the view SDL_Metal_CreateView already put on a window
// (it never makes a second one), and that layer's delegate is that SDL view (what the presenter
// needs to see the window hidden / minimized / occluded). DirectPresent's decision logic and
// mouse mapping are checked too. Needs a window server for the window part; with none (SSH,
// CI) that part says so and the test still passes.

#include "macky/direct_present.hpp"
#include "macky/window_layer.hpp"
#include "macky/x86_hybrid.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>

#include <cassert>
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
    TestDecision();
    std::cout << "[test_window_layer] DirectPresent decision, hand-off latch and mouse mapping OK.\n";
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
    SDL_Metal_DestroyView(view);
    assert(macky::FindWindowMetalLayer(w) == nullptr);
    SDL_DestroyWindow(w);
    SDL_Quit();
    std::cout << "[test_window_layer] FindWindowMetalLayer: existing view's layer, SDL view is its delegate, none created OK.\n";
    return 0;
}
