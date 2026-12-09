// FindWindowMetalLayer: see macky/window_layer.hpp.

#include "macky/window_layer.hpp"

#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#else
#import <UIKit/UIKit.h>
#endif
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

namespace macky {

namespace {

#if TARGET_OS_OSX
using HostView = NSView;
#else
using HostView = UIView;
#endif

CAMetalLayer* FindIn(HostView* view) {
    if ([view.layer isKindOfClass:[CAMetalLayer class]]) return (CAMetalLayer*)view.layer;
    for (HostView* sub in view.subviews) {
        if (CAMetalLayer* l = FindIn(sub)) return l;
    }
    return nil;
}

} // namespace

void* FindWindowMetalLayer(SDL_Window* window) {
    if (!window) return nullptr;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
#if TARGET_OS_OSX
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA) return nullptr;
    @autoreleasepool {
        NSWindow* w = info.info.cocoa.window;
        NSView* content = w.contentView;
        CAMetalLayer* layer = content ? FindIn(content) : nil;
        return (__bridge void*)layer;
    }
#else
    // iOS: SDL's UIKit window; the CAMetalLayer is the one SDL_Metal_CreateView put in its view tree.
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_UIKIT) return nullptr;
    @autoreleasepool {
        UIWindow* w = info.info.uikit.window;
        CAMetalLayer* layer = w ? FindIn(w) : nil;
        return (__bridge void*)layer;
    }
#endif
}

} // namespace macky
