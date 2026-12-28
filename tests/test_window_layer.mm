// FindWindowMetalLayer finds the layer of the view SDL_Metal_CreateView already put on a window
// (it never makes a second one), and that layer's delegate is that SDL view (what the presenter
// needs to see the window hidden / minimized / occluded). DirectPresent's decision logic and
// mouse mapping are checked too. Needs a window server for the window part; with none (SSH,
// CI) that part says so and the test still passes.

#include "../src/render_core/drawable_source.hpp"
#include "macky/direct_present.hpp"
#include "macky/present_fit.hpp"
#include "macky/window_layer.hpp"
#include "macky/x86_hybrid.hpp"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

static void TestLauncherFrame() {
    macky::LauncherFrame f;
    assert(macky::ParseLauncherFrame("-120.5 80 860 600", f) && f.x == -120.5 && f.y == 80 && f.w == 860 && f.h == 600);
    for (const char* bad : {"", "1 2 3", "1 2 860 600 5", "1 2 860 nan", "1 2 0 600", "1 2 860 -600", "a b c d"}) assert(!macky::ParseLauncherFrame(bad, f));
    assert(!macky::ParseLauncherFrame(nullptr, f) && f.w == 860); // a bad value changes nothing
}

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

// A back buffer with the full-screen area's shape up to rounding (window_size.hpp) fills the screen:
// no bars, and the mouse lands exactly where the stretch puts it. A real shape change keeps its bars.
static void TestSameShapeFills() {
    using macky::present::AspectFitRect;
    using macky::present::MapWindowPointToGame;
    using macky::present::PixelRect;
    using macky::present::PointRect;
    using macky::present::SameShape;
    using macky::present::ShownRect;
    // MacBook Pro 14" below the notch: 1800x1131 pt, 3600x2262 px; the window/back buffer 1604x1008.
    assert(SameShape(1604, 1008, 3600, 2262) && SameShape(1604, 1008, 1800, 1131));
    const PixelRect px = AspectFitRect(1604, 1008, 3600, 2262);
    assert(px.x == 0 && px.y == 0 && px.w == 3600 && px.h == 2262);
    // Same with a drawable two pixels shorter (the HUD showed 3600x2260 once).
    const PixelRect px2 = AspectFitRect(1604, 1008, 3600, 2260);
    assert(px2.x == 0 && px2.y == 0 && px2.w == 3600 && px2.h == 2260);
    const PointRect pt = ShownRect(1800.0f, 1131.0f, 1604, 1008, true);
    assert(pt.x == 0.0f && pt.y == 0.0f && pt.w == 1800.0f && pt.h == 1131.0f);
    uint32_t gx = 0, gy = 0, sx = 0, sy = 0;
    for (float x : {0.0f, 0.4f, 1.0f, 450.25f, 900.0f, 1799.0f, 1799.9f}) {
        for (float y : {0.0f, 0.6f, 565.5f, 1130.0f, 1130.99f}) {
            assert(MapWindowPointToGame(x, y, 1800.0f, 1131.0f, 1604, 1008, 1604, 1008, true, gx, gy));
            MapWindowPointToGame(x, y, 1800.0f, 1131.0f, 1604, 1008, 1604, 1008, sx, sy);
            assert(gx == sx && gy == sy);
        }
    }
    MapWindowPointToGame(1799.9f, 1130.99f, 1800.0f, 1131.0f, 1604, 1008, 1604, 1008, true, gx, gy);
    assert(gx == 1603 && gy == 1007);
    MapWindowPointToGame(900.0f, 565.5f, 1800.0f, 1131.0f, 1604, 1008, 1604, 1008, true, gx, gy);
    assert(gx == 802 && gy == 504);
    // A 16:10 mode on that screen (0.53 % off): still bars, pixels and points agree.
    assert(!SameShape(1600, 1000, 3600, 2262));
    const PixelRect lb = AspectFitRect(1600, 1000, 3600, 2262);
    assert(lb.x == 0 && lb.w == 3600 && lb.h == 2250 && lb.y == 6);
    const PointRect lp = ShownRect(1800.0f, 1131.0f, 1600, 1000, true);
    assert(std::fabs(lp.y * 2.0f - float(lb.y)) < 1.0f && std::fabs(lp.h * 2.0f - float(lb.h)) < 1.0f);
    assert(!MapWindowPointToGame(900.0f, 1.0f, 1800.0f, 1131.0f, 1600, 1000, 1600, 1000, true, gx, gy));
}

// Starting in full screen: environment > launch.cfg > remembered > window; the remembered file.
static void TestStartChoice() {
    using macky::ParseOnOff;
    using macky::ResolveStartFullscreen;
    assert(ParseOnOff("1") == 1 && ParseOnOff(" true ") == 1 && ParseOnOff("Si") == 1 && ParseOnOff("s\xc3\xad") == 1);
    assert(ParseOnOff("0") == 0 && ParseOnOff("OFF") == 0 && ParseOnOff("no") == 0);
    assert(ParseOnOff("") == -1 && ParseOnOff("2") == -1 && ParseOnOff("quizas") == -1);
    assert(!ResolveStartFullscreen(nullptr, -1, -1));         // nothing said: a window
    assert(ResolveStartFullscreen(nullptr, -1, 1));           // remembered
    assert(!ResolveStartFullscreen(nullptr, 0, 1));           // launch.cfg wins over the memory
    assert(ResolveStartFullscreen(nullptr, 1, 0));
    assert(!ResolveStartFullscreen("0", 1, 1));               // environment wins over everything
    assert(ResolveStartFullscreen("1", 0, 0));
    assert(ResolveStartFullscreen("", 1, 0));                 // empty variable: unset
    assert(!ResolveStartFullscreen("x", -1, 0));
    char tmpl[] = "/tmp/macky_fullscreen_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    assert(dir);
    const std::string d = dir;
    assert(macky::ReadRememberedFullscreen(d) == -1);
    assert(macky::ReadRememberedFullscreen("") == -1);
    {
        std::ofstream out(d + "/pantalla_completa.cfg");
        out << "# comment\n pantalla_completa = 1\n";
    }
    assert(macky::ReadRememberedFullscreen(d) == 1);
    macky::RememberFullscreen(nullptr, d); // no window: nothing written
    assert(macky::ReadRememberedFullscreen(d) == 1);
    std::remove((d + "/pantalla_completa.cfg").c_str());
    rmdir(dir);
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
    TestLauncherFrame();
    TestMapping();
    TestAspectFit();
    TestSameShapeFills();
    TestStartChoice();
    TestDecision();
    std::cout << "[test_window_layer] DirectPresent decision, hand-off latch, mouse mapping, full screen proportions (bars), same shape fills and start-in-full-screen choice OK.\n";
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
    // A loading screen over the game's view (loading_overlay.mm) is never taken for it, even when it is found first.
    Class cover = NSClassFromString(@"MackyLoadingView");
    if (!cover) objc_registerClassPair(cover = objc_allocateClassPair([NSView class], "MackyLoadingView", 0));
    NSView* wall = [[cover alloc] initWithFrame:NSMakeRect(0, 0, 64, 48)];
    wall.wantsLayer = YES;
    wall.layer = [CAMetalLayer layer];
    NSView* content = ((NSView*)((__bridge CAMetalLayer*)layer).delegate).window.contentView;
    [content addSubview:wall positioned:NSWindowBelow relativeTo:nil];
    assert(macky::FindWindowMetalLayer(w) == layer);
    [wall removeFromSuperview];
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
    // In a window the presenter leaves the layer and its ancestors alone (Direct only in full screen),
    // and the state is "unknown".
    {
        CALayer* frame_layer = nsw.contentView.superview.layer ?: nsw.contentView.layer;
        CGColorRef bg_before = frame_layer.backgroundColor;
        const CGSize drawable_before = cl.drawableSize;
        macky::present::DrawableSource ds;
        ds.SetLayer(cl); // main thread: the window is observed right away
        assert(!ds.Fullscreen() && ds.DirectState() == -1 && ds.CompositingStatus() == 0);
        assert(frame_layer.backgroundColor == bg_before);
        assert(CGSizeEqualToSize(cl.drawableSize, drawable_before));
        ds.SetLayer(nil);
        assert(ds.DirectState() == -1);
        // Remembering a window that is not in full screen writes 0.
        char tmpl[] = "/tmp/macky_fullscreen_XXXXXX";
        const char* dir = mkdtemp(tmpl);
        assert(dir);
        macky::RememberFullscreen(w, dir);
        assert(macky::ReadRememberedFullscreen(dir) == 0);
        std::remove((std::string(dir) + "/pantalla_completa.cfg").c_str());
        rmdir(dir);
        unsetenv("MACKY_PANTALLA_COMPLETA");
        assert(!macky::StartInNativeFullscreenIfWanted(w, "", -1)); // nothing asked: stays a window
    }
    // The game asks for another size: applied in a window, refused in native full screen (the style bit is faked, so
    // the test never takes over the screen). Applied there, the picture stays in a corner of the screen.
    {
        int ww = 0, wh = 0;
        assert(macky::ResizeWindowForGame(w, 128, 96));
        SDL_GetWindowSize(w, &ww, &wh);
        assert(ww == 128 && wh == 96);
        assert(!macky::ResizeWindowForGame(w, 0, 96) && !macky::ResizeWindowForGame(nullptr, 128, 96));
        Class real = object_getClass(nsw);
        Class full = objc_allocateClassPair(real, "MackyTestFullscreenWindow", 0);
        const SEL sel = @selector(styleMask);
        const NSUInteger mask = nsw.styleMask | NSWindowStyleMaskFullScreen;
        class_addMethod(full, sel, imp_implementationWithBlock(^NSUInteger(id) { return mask; }),
                        method_getTypeEncoding(class_getInstanceMethod(real, sel)));
        objc_registerClassPair(full);
        object_setClass(nsw, full);
        assert(macky::WindowInNativeFullscreen(w));
        assert(!macky::ResizeWindowForGame(w, 64, 48));
        object_setClass(nsw, real);
        SDL_GetWindowSize(w, &ww, &wh);
        assert(ww == 128 && wh == 96);
    }
    SDL_Metal_DestroyView(view);
    assert(macky::FindWindowMetalLayer(w) == nullptr);
    SDL_DestroyWindow(w);
    SDL_Quit();
    std::cout << "[test_window_layer] FindWindowMetalLayer: existing view's layer, SDL view is its delegate, none created; EnableNativeFullscreen makes the window FullScreenPrimary with its shape locked OK.\n";
    return 0;
}
