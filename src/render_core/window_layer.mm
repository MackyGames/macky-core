// FindWindowMetalLayer, EnableNativeFullscreen, WindowInNativeFullscreen: see macky/window_layer.hpp.

#include "macky/window_layer.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>

#include <unistd.h>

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

bool WriteRememberedFullscreen(const std::string& state_dir, bool on) {
    const std::string path = RememberedPath(state_dir);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << "# Full screen when the game last quit (MackyGames). Used when launch.cfg has no pantalla_completa=.\n"
            << "pantalla_completa=" << (on ? 1 : 0) << "\n";
        out.flush();
        if (!out) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

void RememberFullscreen(SDL_Window* window, const std::string& state_dir) {
    if (!window || state_dir.empty()) return;
    WriteRememberedFullscreen(state_dir, WindowInNativeFullscreen(window));
}

bool StartInNativeFullscreenIfWanted(SDL_Window* window, const std::string& state_dir, int configured) {
    const bool want = ResolveStartFullscreen(std::getenv("MACKY_PANTALLA_COMPLETA"), configured, ReadRememberedFullscreen(state_dir));
    if (want) EnterNativeFullscreen(window);
    return want;
}

bool ParseLauncherFrame(const char* text, LauncherFrame& out) {
    LauncherFrame f;
    char rest = 0;
    if (!text || std::sscanf(text, "%lf %lf %lf %lf %c", &f.x, &f.y, &f.w, &f.h, &rest) != 4) return false;
    if (!(std::fabs(f.x) < 1e6 && std::fabs(f.y) < 1e6 && f.w >= 100 && f.w < 1e5 && f.h >= 100 && f.h < 1e5)) return false;
    out = f;
    return true;
}

namespace {
bool LauncherFrameFromEnv(LauncherFrame& f) { return ParseLauncherFrame(std::getenv("MACKY_LAUNCHER_WINDOW"), f); }

void TellLauncher(NSString* what) {
    [NSDistributedNotificationCenter.defaultCenter postNotificationName:what
                                                                 object:[NSString stringWithFormat:@"%d", getpid()]
                                                               userInfo:nil
                                                     deliverImmediately:YES];
}
} // namespace

void HideUntilTakeOver(SDL_Window* window) {
    @autoreleasepool {
        LauncherFrame f;
        NSWindow* w = CocoaWindow(window);
        if (w && LauncherFrameFromEnv(f)) w.alphaValue = 0;
        SDL_ShowWindow(window);
    }
}

void TakeOverLauncherWindow(SDL_Window* window) {
    @autoreleasepool {
        LauncherFrame f;
        NSWindow* w = CocoaWindow(window);
        if (!w || !LauncherFrameFromEnv(f)) return;
        const NSRect own = w.frame, launcher = NSMakeRect(f.x, f.y, f.w, f.h);
        const bool grows = !NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
        if (grows) [w setFrame:launcher display:YES];
        // The picture just presented reaches the screen before the window is seen.
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        w.alphaValue = 1;
        TellLauncher(@"com.mackygames.game-window-shown");
        if (grows) [w setFrame:own display:YES animate:YES];
    }
}

void ReturnToLauncherWindow(SDL_Window* window) {
    @autoreleasepool {
        LauncherFrame f;
        if (!CocoaWindow(window) || !LauncherFrameFromEnv(f)) return;
        TellLauncher(@"com.mackygames.game-window-closing");
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]]; // the launcher comes back underneath first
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
