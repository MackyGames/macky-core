// Shared by the AppKit files (dev console, diagnostic export, shared cache, language): the app's Help and
// View menus, found or created with their title in the current language. Objective-C++ only.
#pragma once
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#else
#import <Foundation/Foundation.h>
#endif

#include "macky/locale.hpp"

static inline NSString* MackyNS(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

#if TARGET_OS_OSX
static inline NSMenu* MackyMainMenu() {
    NSMenu* main = NSApp.mainMenu;
    if (!main) {
        main = [[NSMenu alloc] initWithTitle:@""];
        NSApp.mainMenu = main;
    }
    return main;
}

// "Help": NSApp.helpMenu, else a menu titled Help or the localized title, else a new one at the end.
static inline NSMenu* MackyHelpMenu() {
    if (NSApp.helpMenu) return NSApp.helpMenu;
    NSMenu* main = MackyMainMenu();
    NSString* title = MackyNS(macky::L("macky.menu.help"));
    for (NSInteger i = 0; i < main.numberOfItems; ++i) {
        NSMenu* sub = [main itemAtIndex:i].submenu;
        if ([sub.title isEqualToString:@"Help"] || [sub.title isEqualToString:title]) {
            NSApp.helpMenu = sub;
            return sub;
        }
    }
    NSMenu* sub = [[NSMenu alloc] initWithTitle:title];
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    item.submenu = sub;
    [main addItem:item];
    NSApp.helpMenu = sub;
    return sub;
}

// "View": the one SDL/AppKit already made (any menu titled View or the localized title), else a new one
// right before "Window".
static inline NSMenu* MackyViewMenu() {
    NSMenu* main = MackyMainMenu();
    NSString* title = MackyNS(macky::L("macky.menu.view"));
    NSMenu* windowsMenu = NSApp.windowsMenu;
    NSInteger windowIdx = -1;
    for (NSInteger i = 0; i < main.numberOfItems; ++i) {
        NSMenuItem* it = [main itemAtIndex:i];
        if ([it.submenu.title isEqualToString:@"View"] || [it.submenu.title isEqualToString:title]) return it.submenu;
        if (windowIdx < 0 && ((windowsMenu && it.submenu == windowsMenu) || [it.submenu.title isEqualToString:@"Window"])) windowIdx = i;
    }
    NSMenu* sub = [[NSMenu alloc] initWithTitle:title];
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    item.submenu = sub;
    if (windowIdx >= 0) [main insertItem:item atIndex:windowIdx];
    else [main addItem:item];
    return sub;
}
#endif  // TARGET_OS_OSX
