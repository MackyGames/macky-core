// AppKit side of macky/locale.hpp: macOS preferred languages, the native language picker and Help > "Language…".
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#else
#endif
#import <Foundation/Foundation.h>

#include "../appkit_menus.h"
#include "macky/locale.hpp"

namespace macky::locale {

std::vector<std::string> SystemPreferredLanguages() {
    std::vector<std::string> out;
    @autoreleasepool {
        for (NSString* l in NSLocale.preferredLanguages) out.push_back(l.UTF8String);
    }
    return out;
}

std::string BundleLocaleDir() {
    @autoreleasepool {
        NSString* r = NSBundle.mainBundle.resourcePath;
        if (!r || ![NSBundle.mainBundle.bundlePath hasSuffix:@".app"]) return {};
        return std::string(r.UTF8String) + "/locale";
    }
}

#if TARGET_OS_OSX
std::string PickLanguageNative(const std::vector<std::string>& supported, const std::string& selected, bool allow_cancel) {
    if (supported.empty()) return {};
    if (!NSApp) return selected;
    @autoreleasepool {
        NSAlert* a = [[NSAlert alloc] init];
        a.messageText = MackyNS(macky::L("macky.locale.picker_title"));
        a.informativeText = MackyNS(macky::L("macky.locale.picker_body",
                                             {macky::L("macky.menu.help"), macky::L("macky.locale.menu_item")}));
        NSPopUpButton* pop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 280, 26) pullsDown:NO];
        NSInteger sel = 0;
        for (size_t i = 0; i < supported.size(); ++i) {
            [pop addItemWithTitle:MackyNS(NativeName(supported[i]))];
            if (supported[i] == selected) sel = static_cast<NSInteger>(i);
        }
        [pop selectItemAtIndex:sel];
        a.accessoryView = pop;
        [a addButtonWithTitle:MackyNS(macky::L("macky.locale.continue"))];
        if (allow_cancel) [a addButtonWithTitle:MackyNS(macky::L("macky.locale.cancel"))];
        [NSApp activateIgnoringOtherApps:YES];
        const NSModalResponse r = [a runModal];
        if (allow_cancel && r != NSAlertFirstButtonReturn) return {};
        const NSInteger idx = pop.indexOfSelectedItem;
        return idx >= 0 && idx < static_cast<NSInteger>(supported.size()) ? supported[static_cast<size_t>(idx)] : selected;
    }
}

#else
// iOS (spike): no modal picker yet (it would be a UIAlertController on the root view controller).
std::string PickLanguageNative(const std::vector<std::string>& supported, const std::string& selected, bool) {
    return supported.empty() ? std::string() : selected;
}
#endif  // TARGET_OS_OSX

}  // namespace macky::locale

#if TARGET_OS_OSX
@interface MackyLocaleMenuTarget : NSObject
- (void)change:(id)sender;
@end

@implementation MackyLocaleMenuTarget
- (void)change:(id)sender {
    using namespace macky::locale;
    const std::string chosen = PickLanguageNative(Supported(), Current(), true);
    if (chosen.empty()) return;
    const bool changed = chosen != Current();
    WriteSavedLanguage(StateDir(), chosen);
    if (!changed) return;
    NSAlert* a = [[NSAlert alloc] init];
    a.messageText = MackyNS(macky::L("macky.locale.restart_title"));
    a.informativeText = MackyNS(macky::L("macky.locale.restart_body", {NativeName(chosen)}));
    [a addButtonWithTitle:MackyNS(macky::L("macky.locale.ok"))];
    [a runModal];
}
@end

namespace macky::locale {

bool InstallMenu() {
    if (!NSApp || Supported().size() < 2) return false;
    @autoreleasepool {
        static MackyLocaleMenuTarget* target = nil;
        target = [[MackyLocaleMenuTarget alloc] init];
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:MackyNS(macky::L("macky.locale.menu_item"))
                                                      action:@selector(change:)
                                               keyEquivalent:@""];
        item.target = target;
        NSMenu* help = MackyHelpMenu();
        if (help.numberOfItems > 0) [help addItem:[NSMenuItem separatorItem]];
        [help addItem:item];
    }
    return true;
}

}  // namespace macky::locale

#else  // iOS: no menu bar

namespace macky::locale {
bool InstallMenu() { return false; }
}  // namespace macky::locale

#endif  // TARGET_OS_OSX
