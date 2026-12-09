// Guest clipboard text <-> the macOS general pasteboard (NSPasteboard). NSPasteboard is safe to
// use from any thread for plain string reads and writes. The one host clipboard backend of the
// runtime: x86 and x64 shims reach it through win32wnd::Clipboard.
#include "macky/win32_window.hpp"

#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#else
#import <UIKit/UIKit.h>
#endif

#include <mutex>

#if TARGET_OS_OSX

namespace macky::win32wnd {

namespace {

std::mutex g_mu;
NSPasteboard* g_private = nil; // UsePrivateHostPasteboard(true): tests never touch the user's clipboard

NSPasteboard* Board() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_private ? g_private : [NSPasteboard generalPasteboard];
}

} // namespace

bool HostPasteboardGetText(std::u16string* out) {
    @autoreleasepool {
        NSString* s = [Board() stringForType:NSPasteboardTypeString];
        if (!s) return false;
        if (out) {
            out->resize(s.length);
            if (s.length) [s getCharacters:reinterpret_cast<unichar*>(out->data()) range:NSMakeRange(0, s.length)];
        }
        return true;
    }
}

bool HostPasteboardSetText(const std::u16string& text) {
    @autoreleasepool {
        NSString* s = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(text.data()) length:text.size()];
        NSPasteboard* pb = Board();
        [pb clearContents];
        return [pb setString:s forType:NSPasteboardTypeString];
    }
}

int64_t HostPasteboardChangeCount() {
    @autoreleasepool {
        return static_cast<int64_t>([Board() changeCount]);
    }
}

void UsePrivateHostPasteboard(bool on) {
    @autoreleasepool {
        std::lock_guard<std::mutex> lock(g_mu);
        if (on && !g_private) {
            g_private = [NSPasteboard pasteboardWithUniqueName];
        } else if (!on && g_private) {
            [g_private releaseGlobally];
            g_private = nil;
        }
    }
}

} // namespace macky::win32wnd

#else  // iOS

namespace macky::win32wnd {

// iOS (spike): UIPasteboard. The general pasteboard shows the system "pasted from" banner on read;
// tests use a private named pasteboard, like the Mac side.
namespace {

std::mutex g_mu;
UIPasteboard* g_private = nil;

UIPasteboard* Board() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_private ? g_private : [UIPasteboard generalPasteboard];
}

} // namespace

bool HostPasteboardGetText(std::u16string* out) {
    @autoreleasepool {
        NSString* s = Board().string;
        if (!s) return false;
        if (out) {
            out->resize(s.length);
            if (s.length) [s getCharacters:reinterpret_cast<unichar*>(out->data()) range:NSMakeRange(0, s.length)];
        }
        return true;
    }
}

bool HostPasteboardSetText(const std::u16string& text) {
    @autoreleasepool {
        Board().string = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(text.data()) length:text.size()];
        return true;
    }
}

int64_t HostPasteboardChangeCount() {
    @autoreleasepool {
        return static_cast<int64_t>(Board().changeCount);
    }
}

void UsePrivateHostPasteboard(bool on) {
    @autoreleasepool {
        std::lock_guard<std::mutex> lock(g_mu);
        if (on && !g_private) {
            g_private = [UIPasteboard pasteboardWithUniqueName];
        } else if (!on && g_private) {
            [UIPasteboard removePasteboardWithName:g_private.name];
            g_private = nil;
        }
    }
}

} // namespace macky::win32wnd

#endif  // TARGET_OS_OSX
