// macOS pasteboard behind macky::HostClipboard (see macky/win32_ui_system.hpp).
#include "macky/win32_ui_system.hpp"

#import <AppKit/AppKit.h>

#include <mutex>

namespace macky {
namespace {

class PasteboardClipboard final : public HostClipboard {
public:
    PasteboardClipboard(NSPasteboard* pb, bool release_on_exit) : pb_(pb), release_(release_on_exit) {}
    ~PasteboardClipboard() override {
        if (release_) [pb_ releaseGlobally];
    }
    bool GetText(std::string& utf8) override {
        @autoreleasepool {
            NSString* s = [pb_ stringForType:NSPasteboardTypeString];
            if (!s) return false;
            utf8 = [s UTF8String] ? [s UTF8String] : "";
            return true;
        }
    }
    void SetText(const std::string& utf8) override {
        @autoreleasepool {
            NSString* s = [[NSString alloc] initWithBytes:utf8.data() length:utf8.size() encoding:NSUTF8StringEncoding];
            if (!s) s = @"";
            [pb_ clearContents];
            [pb_ setString:s forType:NSPasteboardTypeString];
        }
    }
    void Clear() override { [pb_ clearContents]; }
    int64_t ChangeCount() override { return static_cast<int64_t>([pb_ changeCount]); }

private:
    NSPasteboard* pb_;
    bool release_;
};

std::mutex g_mu;
std::shared_ptr<HostClipboard> g_clipboard;

} // namespace

std::shared_ptr<HostClipboard> MakeGeneralClipboard() {
    return std::make_shared<PasteboardClipboard>([NSPasteboard generalPasteboard], false);
}

std::shared_ptr<HostClipboard> MakePrivateClipboard() {
    return std::make_shared<PasteboardClipboard>([NSPasteboard pasteboardWithUniqueName], true);
}

void SetHostClipboard(std::shared_ptr<HostClipboard> clipboard) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_clipboard = std::move(clipboard);
}

std::shared_ptr<HostClipboard> GetHostClipboard() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_clipboard) g_clipboard = MakeGeneralClipboard();
    return g_clipboard;
}

} // namespace macky
