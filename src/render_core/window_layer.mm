// FindWindowMetalLayer, EnableNativeFullscreen, WindowInNativeFullscreen: see macky/window_layer.hpp.

#include "macky/window_layer.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace macky {

namespace {

CAMetalLayer* FindIn(NSView* view) {
    // The loading screen covers the game's view with its own (loading_overlay.mm): never the game's layer.
    if ([view isKindOfClass:NSClassFromString(@"MackyLoadingView")]) return nil;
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

bool ResizeWindowForGame(SDL_Window* window, int pt_w, int pt_h) {
    if (!window || pt_w <= 0 || pt_h <= 0 || WindowInNativeFullscreen(window)) return false;
    SDL_SetWindowSize(window, pt_w, pt_h);
    return true;
}

void EnterNativeFullscreen(SDL_Window* window) {
    @autoreleasepool {
        NSWindow* w = CocoaWindow(window);
        if (!w) return;
        __weak NSWindow* weak_w = w;
        // After the window is on screen: toggleFullScreen on a window still being ordered in is ignored.
        dispatch_async(dispatch_get_main_queue(), ^{
            NSWindow* win = weak_w;
            if (!win || (win.styleMask & NSWindowStyleMaskFullScreen) != 0) return;
            if ((win.collectionBehavior & NSWindowCollectionBehaviorFullScreenPrimary) == 0) return;
            [win toggleFullScreen:nil];
        });
    }
}

int ParseOnOff(const std::string& value) {
    std::string v;
    for (char c : value) {
        if (!std::isspace(static_cast<unsigned char>(c))) v += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (v == "1" || v == "true" || v == "yes" || v == "on" || v == "si" || v == "s\xc3\xad") return 1;
    if (v == "0" || v == "false" || v == "no" || v == "off") return 0;
    return -1;
}

bool ResolveStartFullscreen(const char* env_value, int configured, int remembered) {
    const int env = env_value ? ParseOnOff(env_value) : -1;
    if (env >= 0) return env == 1;
    if (configured >= 0) return configured == 1;
    return remembered == 1;
}

namespace {
std::string RememberedPath(const std::string& state_dir) { return state_dir + "/pantalla_completa.cfg"; }
} // namespace

int ReadRememberedFullscreen(const std::string& state_dir) {
    if (state_dir.empty()) return -1;
    std::ifstream in(RememberedPath(state_dir));
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) { return std::isspace(c); }), key.end());
        if (key == "pantalla_completa") return ParseOnOff(line.substr(eq + 1));
    }
    return -1;
}

void RememberFullscreen(SDL_Window* window, const std::string& state_dir) {
    if (!window || state_dir.empty()) return;
    const bool on = WindowInNativeFullscreen(window);
    const std::string path = RememberedPath(state_dir);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        out << "# Full screen when the game last quit (MackyGames). Used when launch.cfg has no pantalla_completa=.\n"
            << "pantalla_completa=" << (on ? 1 : 0) << "\n";
        if (!out) return;
    }
    std::rename(tmp.c_str(), path.c_str());
}

bool StartInNativeFullscreenIfWanted(SDL_Window* window, const std::string& state_dir, int configured) {
    const bool want = ResolveStartFullscreen(std::getenv("MACKY_PANTALLA_COMPLETA"), configured, ReadRememberedFullscreen(state_dir));
    if (want) EnterNativeFullscreen(window);
    return want;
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
