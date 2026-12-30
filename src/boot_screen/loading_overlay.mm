#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include "macky/loading_overlay.hpp"

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>

#include <cmath>

// Covers the game's layer without taking its events.
@interface MackyLoadingView : NSView
@end
@implementation MackyLoadingView
- (CALayer*)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
- (NSView*)hitTest:(NSPoint)point { return nil; }
@end

namespace macky::boot_screen {
namespace {

NSWindow* CocoaWindow(SDL_Window* window) {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!window || !SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA) return nil;
    return info.info.cocoa.window;
}

} // namespace

void DescribeLoading(SDL_Window* window, const State& state) {
    @autoreleasepool {
        NSView* v = CocoaWindow(window).contentView;
        if (!v) return;
        const auto percent = static_cast<int>(std::floor(state.progress * 100));
        const std::string spoken = state.detail_is_notice ? state.status + ". " + state.detail : state.status;
        NSString* status = @(spoken.c_str());
        const bool new_status = ![v.accessibilityLabel isEqualToString:status ? status : @""];
        if (!new_status && [v.accessibilityValue isEqual:@(percent)]) return;
        v.accessibilityElement = YES;
        v.accessibilityRole = NSAccessibilityProgressIndicatorRole;
        v.accessibilityMinValue = @0;
        v.accessibilityMaxValue = @100;
        v.accessibilityValue = @(percent);
        if (!new_status || !status.length) return;
        v.accessibilityLabel = status;
        NSAccessibilityPostNotificationWithUserInfo(NSApp.mainWindow ?: v.window, NSAccessibilityAnnouncementRequestedNotification,
                                                    @{NSAccessibilityAnnouncementKey : status, NSAccessibilityPriorityKey : @(NSAccessibilityPriorityMedium)});
    }
}

void StopDescribingLoading(SDL_Window* window) {
    @autoreleasepool {
        NSView* v = CocoaWindow(window).contentView;
        v.accessibilityElement = NO;
        v.accessibilityRole = NSAccessibilityGroupRole;
        v.accessibilityLabel = nil;
        v.accessibilityValue = nil;
        v.accessibilityMinValue = v.accessibilityMaxValue = nil;
    }
}

struct LoadingOverlay::Impl {
    SDL_Window* window = nullptr;
    MackyLoadingView* view = nil;
    std::unique_ptr<StoneScreen> screen;
    progress::Plan* plan = nullptr;
    Texts texts;
    State state;
    CFTimeInterval start = 0, last = -1;
    bool gone = false;
};

LoadingOverlay::LoadingOverlay(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LoadingOverlay::~LoadingOverlay() {
    if (impl_->gone) return;
    StopDescribingLoading(impl_->window);
    [impl_->view removeFromSuperview];
}

std::unique_ptr<LoadingOverlay> LoadingOverlay::Create(SDL_Window* window, const std::string& hero_image, progress::Plan* plan,
                                                       Texts texts, std::string* error) {
    @autoreleasepool {
        NSView* root = CocoaWindow(window).contentView;
        if (!root || !plan) {
            if (error) *error = "no window for the loading screen";
            return nullptr;
        }
        auto impl = std::make_unique<Impl>();
        impl->screen = StoneScreen::Create({hero_image, true, 7}, error);
        if (!impl->screen) return nullptr;
        impl->window = window;
        impl->plan = plan;
        impl->texts = std::move(texts);
        impl->state.reduce_motion = ReduceMotionEnabled();
        impl->start = CACurrentMediaTime();
        impl->view = [[MackyLoadingView alloc] initWithFrame:root.bounds];
        impl->view.wantsLayer = YES;
        impl->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:impl->view positioned:NSWindowAbove relativeTo:nil];
        return std::unique_ptr<LoadingOverlay>(new LoadingOverlay(std::move(impl)));
    }
}

void LoadingOverlay::Tick() {
    Impl& d = *impl_;
    if (d.gone) return;
    const CFTimeInterval now = CACurrentMediaTime();
    if (now - d.last < 1.0 / 62) return;
    d.last = now;
    @autoreleasepool {
        const progress::Snapshot snap = d.plan->Take();
        ApplySnapshot(snap, d.state);
        if (d.texts && !snap.finished) d.texts(snap, d.state);
        d.state.time_s = now - d.start;
        d.state.pulse = d.state.reduce_motion ? 0.5f : 0.5f + 0.5f * static_cast<float>(std::sin(d.state.time_s * 1.7));
        // The game adds its own Metal view when it creates its window: stay above it.
        NSView* root = d.view.superview;
        if (root && root.subviews.lastObject != d.view) [root addSubview:d.view positioned:NSWindowAbove relativeTo:nil];
        const CGFloat s = d.view.window.backingScaleFactor;
        const NSSize size = d.view.bounds.size;
        d.view.layer.contentsScale = s;
        DescribeLoading(d.window, d.state);
        d.screen->Draw((__bridge void*)d.view.layer, d.state, static_cast<uint32_t>(size.width * s), static_cast<uint32_t>(size.height * s), static_cast<float>(s));
        if (!d.screen->Opened()) return;
        StopDescribingLoading(d.window);
        [d.view removeFromSuperview];
        d.gone = true;
    }
}

void LoadingOverlay::Reveal() { impl_->screen->Open(); }
bool LoadingOverlay::Gone() const { return impl_->gone; }

} // namespace macky::boot_screen
