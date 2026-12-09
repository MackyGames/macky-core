// FindWindowMetalLayer, EnableNativeFullscreen, WindowInNativeFullscreen: see macky/window_layer.hpp.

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

NSWindow* CocoaWindow(SDL_Window* window) {
    if (!window) return nil;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA) return nil;
    return info.info.cocoa.window;
}

} // namespace

void EnableNativeFullscreen(SDL_Window* window) {
    if (!window) return;
    @autoreleasepool {
        NSWindow* w = CocoaWindow(window);
        if (!w) return;
        const NSSize content = [w contentRectForFrameRect:w.frame].size;
        // SDL (SDL3 under sdl2-compat) gives FullScreenPrimary only to resizable windows and puts it
        // back after every exit from full screen; a non-resizable window gets FullScreenNone.
        SDL_SetWindowResizable(window, SDL_TRUE);
        if (content.width > 0 && content.height > 0) {
            w.contentAspectRatio = content;
            w.contentMinSize = NSMakeSize(content.width * 0.5, content.height * 0.5);
        }
    }
}

bool WindowInNativeFullscreen(SDL_Window* window) {
    @autoreleasepool {
        NSWindow* w = CocoaWindow(window);
        return w && (w.styleMask & NSWindowStyleMaskFullScreen) != 0;
    }
}

void* FindWindowMetalLayer(SDL_Window* window) {
    @autoreleasepool {
        NSWindow* w = CocoaWindow(window);
        if (!w) return nullptr;
        NSView* content = w.contentView;
        CAMetalLayer* layer = content ? FindIn(content) : nil;
        return (__bridge void*)layer;
    }
}

} // namespace macky
