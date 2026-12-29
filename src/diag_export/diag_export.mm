// AppKit side of the diagnostic export: Help > "Enviar datos de rendimiento..." and its alerts.
// Main thread only. The zip is built synchronously (a few MB of bitmap and a short list: well
// under a second).
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>

#include "../appkit_menus.h"
#include "macky/diag_export.hpp"
#include "macky/locale.hpp"

#include <unistd.h>

#include <ctime>

namespace macky::diag {

std::string DefaultGpuName() {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    return dev ? std::string(dev.name.UTF8String) : std::string();
}

std::string BundleVersion() {
    NSString* v = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
    return v ? std::string(v.UTF8String) : std::string();
}

std::vector<std::string> PrivateNames() {
    std::vector<std::string> names;
    const auto add = [&](NSString* s) { if (s.length >= 3) names.emplace_back(s.UTF8String); };
    // The longest first, so a full name leaves one mark and not three.
    NSString* full = NSFullUserName();
    add(NSHost.currentHost.localizedName);
    char host[256] = "";
    if (::gethostname(host, sizeof host - 1) == 0) {
        NSString* h = [NSString stringWithUTF8String:host];
        add(h);
        add([h componentsSeparatedByString:@"."].firstObject);
    }
    add(full);
    for (NSString* word in [full componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet]) add(word);
    return names;
}

}  // namespace macky::diag

@interface MackyDiagExportController : NSObject
- (instancetype)initWithOptions:(const macky::diag::Options&)options;
- (void)send:(id)sender;
@end

@implementation MackyDiagExportController {
    macky::diag::Options _options;
}

- (instancetype)initWithOptions:(const macky::diag::Options&)options {
    if ((self = [super init])) _options = options;
    return self;
}

- (void)send:(id)sender {
    NSString* desktop = NSSearchPathForDirectoriesInDomains(NSDesktopDirectory, NSUserDomainMask, YES).firstObject;
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
    NSString* name = [NSString stringWithFormat:@"%s-datos-de-rendimiento-%s.zip", _options.app_name.c_str(), stamp];
    // File names without spaces: easier to attach and to pass to the importer.
    name = [name stringByReplacingOccurrencesOfString:@" " withString:@"-"];
    NSString* zip = [desktop stringByAppendingPathComponent:name];

    const macky::diag::BundleResult r = macky::diag::BuildZip(_options, zip.UTF8String);
    NSAlert* alert = [[NSAlert alloc] init];
    if (r.ok) {
        alert.messageText = MackyNS(macky::L("macky.diag.ok_title"));
        alert.informativeText = MackyNS(macky::L("macky.diag.ok_body",
            {std::string(zip.UTF8String), r.pso_keys, static_cast<unsigned long long>(r.coverage_instructions)}));
        [alert addButtonWithTitle:MackyNS(macky::L("macky.diag.show_in_finder"))];
        [alert addButtonWithTitle:MackyNS(macky::L("macky.diag.close"))];
        if ([alert runModal] == NSAlertFirstButtonReturn)
            [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:zip] ]];
    } else {
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = MackyNS(macky::L("macky.diag.fail_title"));
        alert.informativeText = MackyNS(r.error);
        [alert addButtonWithTitle:MackyNS(macky::L("macky.diag.close"))];
        [alert runModal];
    }
}

@end

namespace macky::diag {

static MackyDiagExportController* g_controller = nil;

bool Install(const Options& options) {
    if (!NSApp) return false;
    @autoreleasepool {
        g_controller = [[MackyDiagExportController alloc] initWithOptions:options];
        NSMenu* help = MackyHelpMenu();
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:MackyNS(macky::L("macky.diag.menu_item"))
                                                      action:@selector(send:)
                                               keyEquivalent:@""];
        item.target = g_controller;
        if (help.numberOfItems > 0) [help addItem:[NSMenuItem separatorItem]];
        [help addItem:item];
    }
    return true;
}

}  // namespace macky::diag
