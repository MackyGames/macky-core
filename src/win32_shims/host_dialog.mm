// Native MessageBox: NSAlert on the main thread, the emulator thread waits. The main thread is the
// one running the SDL / AppKit loop (SDL_PollEvent), which also drains the main dispatch queue.
#include "macky/host_dialog.hpp"

#include <TargetConditionals.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#if TARGET_OS_OSX
#import <Cocoa/Cocoa.h>

@interface MackyAlertTarget : NSObject
@property(nonatomic) int result;
@property(nonatomic) std::vector<int>* ids;
- (void)clicked:(NSButton*)sender;
@end
@implementation MackyAlertTarget
- (void)clicked:(NSButton*)sender {
    const NSInteger idx = sender.tag;
    if (idx >= 0 && idx < static_cast<NSInteger>(self.ids->size())) self.result = (*self.ids)[static_cast<size_t>(idx)];
    [NSApp stopModalWithCode:1000 + idx];
}
@end

namespace macky {

static int RunAlertOnMain(NSString* text, NSString* caption, const MsgBoxSpec& spec) {
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = caption;
    alert.informativeText = text;
    switch (spec.icon) {
        case MsgBoxIcon::Error: alert.alertStyle = NSAlertStyleCritical; break;
        case MsgBoxIcon::Warning: alert.alertStyle = NSAlertStyleWarning; break;
        default: alert.alertStyle = NSAlertStyleInformational; break;
    }
    // NSAlert puts the first button on the right and makes it the default: add the default first,
    // then the rest in Windows order.
    std::vector<int> ids;
    auto add = [&](size_t i) {
        NSButton* b = [alert addButtonWithTitle:[NSString stringWithUTF8String:spec.buttons[i].label]];
        b.keyEquivalent = (i == spec.default_index) ? @"\r" : @"";
        if (spec.buttons[i].destructive) b.hasDestructiveAction = YES;
        if (spec.buttons[i].id == spec.escape_id && i != spec.default_index) b.keyEquivalent = @"\033";
        ids.push_back(spec.buttons[i].id);
    };
    add(spec.default_index);
    for (size_t i = 0; i < spec.buttons.size(); ++i)
        if (i != spec.default_index) add(i);
    [NSApp activateIgnoringOtherApps:YES];
    const NSModalResponse r = [alert runModal];
    const long idx = static_cast<long>(r) - static_cast<long>(NSAlertFirstButtonReturn);
    if (idx >= 0 && idx < static_cast<long>(ids.size())) return ids[static_cast<size_t>(idx)];
    return spec.escape_id ? spec.escape_id : ids.front();
}

int ShowNativeAlert(const std::string& text, const std::string& caption, const MsgBoxSpec& spec) {
    @autoreleasepool {
        NSString* t = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        NSString* c = [NSString stringWithUTF8String:caption.c_str()] ?: @"";
        if (NSApp == nil) {  // no AppKit app running (headless tool): behave like the default button
            return spec.buttons.empty() ? kIdOk : spec.buttons[spec.default_index].id;
        }
        if (pthread_main_np()) return RunAlertOnMain(t, c, spec);
        __block int result = 0;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            @autoreleasepool { result = RunAlertOnMain(t, c, spec); }
            dispatch_semaphore_signal(done);
        });
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        return result;
    }
}

// ---- non-blocking alert: an NSModalSession the host pumps from its own loop ----

struct NativeAlertSession::Impl {
    NSAlert* alert = nil;
    MackyAlertTarget* target = nil;
    NSModalSession session = nullptr;
    id key_monitor = nil;
    std::vector<int> ids;
    int result = 0;
    bool open = false;

    void End() {
        if (key_monitor) { [NSEvent removeMonitor:key_monitor]; key_monitor = nil; }
        if (session) { [NSApp endModalSession:session]; session = nullptr; }
        if (alert) [alert.window orderOut:nil];
        open = false;
    }
};

NativeAlertSession::NativeAlertSession(const std::string& text, const std::string& caption, const MsgBoxSpec& spec)
    : impl_(new Impl) {
    @autoreleasepool {
        if (NSApp == nil || spec.buttons.empty() || !pthread_main_np()) {  // headless: the default button
            impl_->result = spec.buttons.empty() ? kIdOk : spec.buttons[spec.default_index].id;
            return;
        }
        Impl& d = *impl_;
        d.alert = [[NSAlert alloc] init];
        d.alert.messageText = [NSString stringWithUTF8String:caption.c_str()] ?: @"";
        d.alert.informativeText = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        d.alert.alertStyle = spec.icon == MsgBoxIcon::Error ? NSAlertStyleCritical
                             : spec.icon == MsgBoxIcon::Warning ? NSAlertStyleWarning : NSAlertStyleInformational;
        d.target = [[MackyAlertTarget alloc] init];
        d.target.ids = &d.ids;
        auto add = [&](size_t i) {
            NSButton* b = [d.alert addButtonWithTitle:[NSString stringWithUTF8String:spec.buttons[i].label]];
            b.keyEquivalent = (i == spec.default_index) ? @"\r" : @"";
            if (spec.buttons[i].destructive) b.hasDestructiveAction = YES;
            b.tag = static_cast<NSInteger>(d.ids.size());
            b.target = d.target;
            b.action = @selector(clicked:);
            d.ids.push_back(spec.buttons[i].id);
        };
        add(spec.default_index);
        for (size_t i = 0; i < spec.buttons.size(); ++i)
            if (i != spec.default_index) add(i);
        // Esc: a button holds one key equivalent and the default button already has Return, so Esc is a
        // local key monitor that answers `escape_id`.
        if (spec.escape_id != 0) {
            const int esc_id = spec.escape_id;
            Impl* self = &d;
            d.key_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                                  handler:^NSEvent*(NSEvent* e) {
                if (e.keyCode == 53 && self->session) {
                    self->target.result = esc_id;
                    [NSApp stopModalWithCode:999];
                    return nil;
                }
                return e;
            }];
        }
        [NSApp activateIgnoringOtherApps:YES];
        [d.alert layout];
        d.session = [NSApp beginModalSessionForWindow:d.alert.window];
        d.open = true;
    }
}

NativeAlertSession::~NativeAlertSession() { Close(); }

int NativeAlertSession::Poll() {
    Impl& d = *impl_;
    if (!d.open) return d.result;
    @autoreleasepool {
        if ([NSApp runModalSession:d.session] != NSModalResponseContinue) {
            d.result = d.target.result != 0 ? d.target.result : d.ids.front();
            d.End();
        }
    }
    return d.result;
}

void NativeAlertSession::Close() {
    if (impl_ && impl_->open) { @autoreleasepool { impl_->End(); } impl_->result = 0; }
}

}  // namespace macky

#else  // iOS (spike): UIAlertController on the key window's root view controller.

#import <UIKit/UIKit.h>

#include <atomic>
#include <memory>

namespace macky {

namespace {

UIViewController* TopController() {
    UIWindow* key = nil;
    for (UIScene* scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:UIWindowScene.class]) continue;
        for (UIWindow* w in ((UIWindowScene*)scene).windows)
            if (w.isKeyWindow) { key = w; break; }
        if (key) break;
    }
    UIViewController* vc = key.rootViewController;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    return vc;
}

int DefaultId(const MsgBoxSpec& spec) { return spec.buttons.empty() ? kIdOk : spec.buttons[spec.default_index].id; }

// Presents the alert (main thread only) and calls `done` with the chosen ID. Nil if there is nothing
// to present it on (no scene yet).
UIAlertController* PresentAlert(NSString* text, NSString* caption, const MsgBoxSpec& spec, void (^done)(int)) {
    UIViewController* top = TopController();
    if (!top || spec.buttons.empty()) return nil;
    UIAlertController* a = [UIAlertController alertControllerWithTitle:caption
                                                               message:text
                                                        preferredStyle:UIAlertControllerStyleAlert];
    for (size_t i = 0; i < spec.buttons.size(); ++i) {
        const int id = spec.buttons[i].id;
        const UIAlertActionStyle style = spec.buttons[i].destructive ? UIAlertActionStyleDestructive
                                         : (id == spec.escape_id && i != spec.default_index) ? UIAlertActionStyleCancel
                                                                                               : UIAlertActionStyleDefault;
        UIAlertAction* act = [UIAlertAction actionWithTitle:[NSString stringWithUTF8String:spec.buttons[i].label]
                                                      style:style
                                                    handler:^(UIAlertAction*) { done(id); }];
        [a addAction:act];
        if (i == spec.default_index) a.preferredAction = act;
    }
    [top presentViewController:a animated:YES completion:nil];
    return a;
}

}  // namespace

int ShowNativeAlert(const std::string& text, const std::string& caption, const MsgBoxSpec& spec) {
    @autoreleasepool {
        NSString* t = [NSString stringWithUTF8String:text.c_str()] ?: @"";
        NSString* c = [NSString stringWithUTF8String:caption.c_str()] ?: @"";
        // UIKit cannot run a nested modal loop: on the main thread answer with the default button.
        if (pthread_main_np()) return DefaultId(spec);
        __block int result = 0;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!PresentAlert(t, c, spec, ^(int id) { result = id; dispatch_semaphore_signal(done); })) {
                result = DefaultId(spec);
                dispatch_semaphore_signal(done);
            }
        });
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        return result;
    }
}

struct NativeAlertSession::Impl {
    std::shared_ptr<std::atomic<int>> answer = std::make_shared<std::atomic<int>>(0);
    UIAlertController* alert = nil;
    int result = 0;
    bool open = false;
};

NativeAlertSession::NativeAlertSession(const std::string& text, const std::string& caption, const MsgBoxSpec& spec)
    : impl_(new Impl) {
    @autoreleasepool {
        Impl& d = *impl_;
        auto answer = d.answer;
        if (pthread_main_np())
            d.alert = PresentAlert([NSString stringWithUTF8String:text.c_str()] ?: @"",
                                                [NSString stringWithUTF8String:caption.c_str()] ?: @"", spec,
                                   ^(int id) { answer->store(id); });
        if (!d.alert) {
            d.result = DefaultId(spec);
            return;
        }
        d.open = true;
    }
}

NativeAlertSession::~NativeAlertSession() { Close(); }

int NativeAlertSession::Poll() {
    Impl& d = *impl_;
    if (!d.open) return d.result;
    if (const int id = d.answer->load()) {
        d.result = id;
        d.open = false;
        d.alert = nil;
    }
    return d.result;
}

void NativeAlertSession::Close() {
    if (impl_ && impl_->open) {
        @autoreleasepool {
            [impl_->alert dismissViewControllerAnimated:NO completion:nil];
        }
        impl_->open = false;
        impl_->alert = nil;
        impl_->result = 0;
    }
}

}  // namespace macky

#endif  // TARGET_OS_OSX
