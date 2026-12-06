// FindWindowMetalLayer: see macky/window_layer.hpp.

#include "macky/window_layer.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

namespace macky {

namespace {

CAMetalLayer* FindIn(NSView* view) {
    if ([view.layer isKindOfClass:[CAMetalLayer class]]) return (CAMetalLayer*)view.layer;
    for (NSView* sub in view.subviews) {
        if (CAMetalLayer* l = FindIn(sub)) return l;
    }
    return nil;
}

} // namespace

void* FindWindowMetalLayer(SDL_Window* window) {
    if (!window) return nullptr;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA) return nullptr;
    @autoreleasepool {
        NSWindow* w = info.info.cocoa.window;
        NSView* content = w.contentView;
        CAMetalLayer* layer = content ? FindIn(content) : nil;
        return (__bridge void*)layer;
    }
}

} // namespace macky
