// AppKit side of the diagnostic export: Help > "Enviar datos de rendimiento..." and its alerts.
// Main thread only. The zip is built synchronously (a few MB of bitmap and a short list: well
// under a second).
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>

#include "macky/diag_export.hpp"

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
        alert.messageText = @"Datos de rendimiento listos";
        alert.informativeText = [NSString stringWithFormat:
            @"Se creó el archivo en el Escritorio:\n%@\n\n"
            @"Tiene %u pipelines, %llu direcciones de código recorridas, la versión de tu Mac y un log recortado sin rutas personales. "
            @"No sale nada de tu Mac: mándanos el .zip tú mismo.",
            zip, r.pso_keys, static_cast<unsigned long long>(r.coverage_instructions)];
        [alert addButtonWithTitle:@"Mostrar en Finder"];
        [alert addButtonWithTitle:@"Cerrar"];
        if ([alert runModal] == NSAlertFirstButtonReturn)
            [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:zip] ]];
    } else {
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = @"No se pudo armar el archivo";
        alert.informativeText = [NSString stringWithUTF8String:r.error.c_str()] ?: @"";
        [alert addButtonWithTitle:@"Cerrar"];
        [alert runModal];
    }
}

@end

namespace macky::diag {

static MackyDiagExportController* g_controller = nil;

// "Help" menu: reuse NSApp.helpMenu / one titled Help or Ayuda, else create it at the end.
static NSMenu* FindOrCreateHelpMenu() {
    NSMenu* main = NSApp.mainMenu;
    if (!main) {
        main = [[NSMenu alloc] initWithTitle:@""];
        NSApp.mainMenu = main;
    }
    if (NSApp.helpMenu) return NSApp.helpMenu;
    for (NSInteger i = 0; i < main.numberOfItems; ++i) {
        NSMenu* sub = [main itemAtIndex:i].submenu;
        if ([sub.title isEqualToString:@"Help"] || [sub.title isEqualToString:@"Ayuda"]) {
            NSApp.helpMenu = sub;
            return sub;
        }
    }
    NSMenu* sub = [[NSMenu alloc] initWithTitle:@"Ayuda"];
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Ayuda" action:nil keyEquivalent:@""];
    item.submenu = sub;
    [main addItem:item];
    NSApp.helpMenu = sub;
    return sub;
}

bool Install(const Options& options) {
    if (!NSApp) return false;
    @autoreleasepool {
        g_controller = [[MackyDiagExportController alloc] initWithOptions:options];
        NSMenu* help = FindOrCreateHelpMenu();
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Enviar datos de rendimiento…"
                                                      action:@selector(send:)
                                               keyEquivalent:@""];
        item.target = g_controller;
        if (help.numberOfItems > 0) [help addItem:[NSMenuItem separatorItem]];
        [help addItem:item];
    }
    return true;
}

}  // namespace macky::diag
