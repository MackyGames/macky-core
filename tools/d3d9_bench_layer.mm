// d3d9_bench --layer: a CAMetalLayer for the bridge's direct presentation (PresentToLayer), so
// us_present includes acquiring the drawable. Two simulations of what a real window does:
//   --slow-drawable MS  every -[CAMetalLayer nextDrawable] takes MS more (a display that hands
//                       drawables back late: vsync, compositor busy).
//   --hidden            the layer lives in a window that is never shown (isVisible NO, as a
//                       minimized or occluded window) and nextDrawable behaves as macOS does
//                       there: it blocks (MS of --slow-drawable, 250 by default) and returns nil.
// The swizzle is on the class: it applies to whoever calls nextDrawable, the game thread or not.

#include "d3d9_bench_layer.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <objc/runtime.h>

#include <atomic>
#include <chrono>
#include <thread>

// Layer-backed view whose backing layer is the CAMetalLayer, as SDL2's SDL_cocoametalview: the
// view is the layer's delegate.
@interface MackyBenchMetalView : NSView
@property(nonatomic, strong) CAMetalLayer* metalLayer;
@end
@implementation MackyBenchMetalView
- (CALayer*)makeBackingLayer { return self.metalLayer; }
@end

namespace {

std::atomic<uint32_t> g_delay_ms{0};
std::atomic<bool> g_no_drawable{false};
IMP g_original = nullptr;

id SlowNextDrawable(id self, SEL sel) {
    const uint32_t ms = g_delay_ms.load();
    if (ms) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    if (g_no_drawable.load()) return nil;
    return reinterpret_cast<id (*)(id, SEL)>(g_original)(self, sel);
}

} // namespace

void* BenchCreateLayer(uint32_t width, uint32_t height, const BenchLayerOptions& o) {
    @autoreleasepool {
        CAMetalLayer* layer = [CAMetalLayer layer];
        layer.drawableSize = CGSizeMake(width, height);
        if (o.slow_ms || o.hidden) {
            g_delay_ms = o.slow_ms ? o.slow_ms : (o.hidden ? 250u : 0u);
            g_no_drawable = o.hidden;
            Method m = class_getInstanceMethod([CAMetalLayer class], @selector(nextDrawable));
            if (m && !g_original) g_original = method_setImplementation(m, reinterpret_cast<IMP>(SlowNextDrawable));
        }
        if (o.hidden) {
            [NSApplication sharedApplication];
            NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, height)
                                                      styleMask:NSWindowStyleMaskTitled
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
            w.releasedWhenClosed = NO;
            MackyBenchMetalView* v = [[MackyBenchMetalView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
            v.metalLayer = layer;
            v.wantsLayer = YES; // layer-backed: makeBackingLayer, the view is the delegate
            w.contentView = v;
            // Never ordered front: isVisible NO. Kept alive for the whole run.
            static NSWindow* keep = nil;
            keep = w;
        }
        return (__bridge_retained void*)layer;
    }
}
