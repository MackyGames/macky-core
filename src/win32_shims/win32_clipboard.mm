// Guest clipboard text <-> the macOS general pasteboard (NSPasteboard). NSPasteboard is safe to
// use from any thread for plain string reads and writes.
#include "macky/win32_window.hpp"

#import <AppKit/AppKit.h>

namespace macky::win32wnd {

bool HostPasteboardGetText(std::u16string* out) {
    @autoreleasepool {
        NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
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
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb setString:s forType:NSPasteboardTypeString];
    }
}

} // namespace macky::win32wnd
