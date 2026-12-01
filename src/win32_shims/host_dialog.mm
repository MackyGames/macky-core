// Native MessageBox: NSAlert on the main thread, the emulator thread waits. The main thread is the
// one running the SDL / AppKit loop (SDL_PollEvent), which also drains the main dispatch queue.
#include "macky/host_dialog.hpp"

#import <Cocoa/Cocoa.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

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

}  // namespace macky
