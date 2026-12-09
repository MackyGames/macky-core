// DrawableSource: see drawable_source.hpp.

#include "drawable_source.hpp"

#import <AppKit/AppKit.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace macky::present {

namespace {

// The NSView that hosts or backs `layer` (its delegate, or the nearest superlayer's), on the
// main thread only.
NSView* ViewOf(CALayer* layer) {
    for (CALayer* l = layer; l; l = l.superlayer) {
        id d = l.delegate;
        if ([d isKindOfClass:[NSView class]]) return (NSView*)d;
    }
    return nil;
}

// Main thread only. Shown = on screen, not minimized and at least partly visible.
bool WindowShown(NSWindow* w) {
    return w.isVisible && !w.isMiniaturized && (w.occlusionState & NSWindowOcclusionStateVisible) != 0;
}

// Main thread only. In native full screen or on its way in or out (the style bit is set for the
// whole transition).
bool WindowFullscreen(NSWindow* w) { return (w.styleMask & NSWindowStyleMaskFullScreen) != 0; }

bool SizeMatches(id<CAMetalDrawable> d, CAMetalLayer* layer) {
    const CGSize s = layer.drawableSize;
    return d.texture.width == static_cast<NSUInteger>(s.width) && d.texture.height == static_cast<NSUInteger>(s.height);
}

} // namespace

struct DrawableSource::State {
    // Presenting thread only.
    CAMetalLayer* layer = nil;
    uint32_t interval = 1;
    bool sync_applied = false;
    // Shared with the prefetch queue (under mu).
    std::mutex mu;
    std::condition_variable cv;
    uint64_t gen = 0;                 // bumped by SetLayer: a fetch of an older layer is ignored
    id<CAMetalDrawable> ready = nil;  // prefetched, not yet handed out
    bool pending = false;             // a nextDrawable is running on `queue`
    dispatch_queue_t queue = nil;
    // Window state.
    std::atomic<int> override_hidden{-1};
    std::atomic<bool> appkit_hidden{false};   // off the main thread: kept by the observers
    std::atomic<bool> appkit_fullscreen{false};
    NSMutableArray* observers = nil;          // main thread only
    // Stats.
    std::atomic<uint64_t> acquired{0}, skipped_hidden{0}, skipped_busy{0}, waited{0};
};

DrawableSource::DrawableSource() : s_(std::make_shared<State>()) {
    s_->queue = dispatch_queue_create("macky.present.drawable", DISPATCH_QUEUE_SERIAL);
}

DrawableSource::~DrawableSource() { SetLayer(nil); }

namespace {

// Main thread: observes the window of `layer` and keeps appkit_hidden in step. Replaces the
// observers of a previous layer.
void ObserveWindow(const std::shared_ptr<DrawableSource::State>& s, CAMetalLayer* layer, uint64_t gen);

} // namespace

void DrawableSource::SetLayer(CAMetalLayer* layer) {
    State& s = *s_;
    if (s.layer == layer) return;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        gen = ++s.gen;
        s.ready = nil;
        s.pending = false;
    }
    s.cv.notify_all();
    s.layer = layer;
    s.sync_applied = false;
    s.appkit_hidden = false;
    s.appkit_fullscreen = false;
    // Window observers live on the main thread. When it is busy elsewhere (tests, a tool) the
    // block waits; until it runs the window counts as visible, as before.
    std::shared_ptr<State> keep = s_;
    if ([NSThread isMainThread]) {
        ObserveWindow(keep, layer, gen);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{ ObserveWindow(keep, layer, gen); });
    }
}

namespace {

void ObserveWindow(const std::shared_ptr<DrawableSource::State>& sp, CAMetalLayer* layer, uint64_t gen) {
    DrawableSource::State& s = *sp;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.gen != gen) return; // superseded before the main thread got here
    }
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    for (id token in s.observers) [nc removeObserver:token];
    s.observers = nil;
    NSWindow* w = layer ? ViewOf(layer).window : nil;
    if (!w) return;
    s.observers = [NSMutableArray array];
    std::weak_ptr<DrawableSource::State> weak = sp;
    __weak NSWindow* weak_w = w;
    void (^update)(NSNotification*) = ^(NSNotification*) {
        std::shared_ptr<DrawableSource::State> st = weak.lock();
        NSWindow* win = weak_w;
        if (st && win) st->appkit_hidden = !WindowShown(win);
    };
    for (NSNotificationName name : @[NSWindowDidChangeOcclusionStateNotification, NSWindowDidMiniaturizeNotification,
                                     NSWindowDidDeminiaturizeNotification]) {
        [s.observers addObject:[nc addObserverForName:name object:w queue:nil usingBlock:update]];
    }
    // Full screen: on from the moment the window starts going in until it is fully back out.
    void (^fullscreen)(NSNotification*) = ^(NSNotification* n) {
        std::shared_ptr<DrawableSource::State> st = weak.lock();
        NSWindow* win = weak_w;
        if (!st || !win) return;
        if ([n.name isEqualToString:NSWindowWillEnterFullScreenNotification]) st->appkit_fullscreen = true;
        else if ([n.name isEqualToString:NSWindowDidExitFullScreenNotification]) st->appkit_fullscreen = false;
        else st->appkit_fullscreen = WindowFullscreen(win) || [n.name isEqualToString:NSWindowWillExitFullScreenNotification];
    };
    for (NSNotificationName name : @[NSWindowWillEnterFullScreenNotification, NSWindowDidEnterFullScreenNotification,
                                     NSWindowWillExitFullScreenNotification, NSWindowDidExitFullScreenNotification,
                                     NSWindowDidResizeNotification]) { // a failed entry has no notification of its own: the resize back reads the style bit
        [s.observers addObject:[nc addObserverForName:name object:w queue:nil usingBlock:fullscreen]];
    }
    s.appkit_hidden = !WindowShown(w);
    s.appkit_fullscreen = WindowFullscreen(w);
}

} // namespace

CAMetalLayer* DrawableSource::Layer() const { return s_->layer; }

void DrawableSource::SetInterval(uint32_t interval) {
    State& s = *s_;
    const bool changed = (interval != 0) != (s.interval != 0);
    s.interval = interval > 4u ? 4u : interval;
    if (s.layer && (changed || !s.sync_applied)) {
        s.layer.displaySyncEnabled = s.interval != 0;
        s.sync_applied = true;
    }
}

uint32_t DrawableSource::Interval() const { return s_->interval; }

double DrawableSource::MinPresentDuration() const {
    return s_->interval >= 2u ? s_->interval * kRefreshSeconds : 0.0;
}

void DrawableSource::SetHiddenOverride(int hidden) { s_->override_hidden = hidden < 0 ? -1 : (hidden ? 1 : 0); }

bool DrawableSource::Visible() const {
    const State& s = *s_;
    const int o = s.override_hidden.load();
    if (o >= 0) return o == 0;
    if (!s.layer) return true;
    if ([NSThread isMainThread]) {
        NSWindow* w = ViewOf(s.layer).window;
        return !w || WindowShown(w);
    }
    return !s.appkit_hidden.load();
}

bool DrawableSource::Fullscreen() const {
    const State& s = *s_;
    if (!s.layer) return false;
    if ([NSThread isMainThread]) {
        NSWindow* w = ViewOf(s.layer).window;
        return w && WindowFullscreen(w);
    }
    return s.appkit_fullscreen.load();
}

namespace {

// Starts a nextDrawable on the queue. `lock` holds s.mu.
void Kick(const std::shared_ptr<DrawableSource::State>& sp, std::unique_lock<std::mutex>&) {
    DrawableSource::State& s = *sp;
    s.pending = true;
    const uint64_t gen = s.gen;
    CAMetalLayer* layer = s.layer;
    std::shared_ptr<DrawableSource::State> keep = sp;
    dispatch_async(s.queue, ^{
        @autoreleasepool {
            id<CAMetalDrawable> d = [layer nextDrawable];
            {
                std::lock_guard<std::mutex> l(keep->mu);
                if (keep->gen != gen) return;
                keep->ready = d;
                keep->pending = false;
            }
            keep->cv.notify_all();
        }
    });
}

} // namespace

id<CAMetalDrawable> DrawableSource::Acquire() {
    State& s = *s_;
    if (!s.layer) return nil;
    if (!Visible()) {
        ++s.skipped_hidden;
        return nil;
    }
    std::unique_lock<std::mutex> lock(s.mu);
    if (s.ready && !SizeMatches(s.ready, s.layer)) s.ready = nil; // resized since the prefetch
    if (!s.ready) {
        // The prefetch has not returned yet (it may be blocked: every drawable in use). Waiting
        // here is the backpressure Windows applies too (Present blocks at the render-ahead
        // limit), but bounded: never the 1 s of nextDrawable.
        if (s.pending) ++s.waited;
        else Kick(s_, lock);
        const uint64_t gen = s.gen;
        s.cv.wait_for(lock, std::chrono::duration<double>(kWaitCapSeconds),
                      [&] { return s.ready != nil || !s.pending || s.gen != gen; });
        if (!s.ready) {
            ++s.skipped_busy;
            return nil;
        }
    }
    id<CAMetalDrawable> d = s.ready;
    s.ready = nil;
    ++s.acquired;
    return d;
}

void DrawableSource::Prefetch() {
    State& s = *s_;
    if (!s.layer || !Visible()) return;
    std::unique_lock<std::mutex> lock(s.mu);
    if (s.ready || s.pending) return;
    Kick(s_, lock);
}

void DrawableSource::Discard() {
    State& s = *s_;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        ++s.gen; // a fetch still running is ignored
        s.ready = nil;
        s.pending = false;
    }
    s.cv.notify_all();
}

DrawableSource::Stats DrawableSource::GetStats() const {
    Stats st;
    st.acquired = s_->acquired.load();
    st.skipped_hidden = s_->skipped_hidden.load();
    st.skipped_busy = s_->skipped_busy.load();
    st.waited = s_->waited.load();
    return st;
}

} // namespace macky::present
