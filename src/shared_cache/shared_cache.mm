// AppKit / Foundation side of the shared cache and seed updates: the consent alert, the Help menu item,
// the exit hook and the two HTTP helpers (NSURLSession, ephemeral, short timeouts).
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include "macky/diag_export.hpp"
#include "macky/seed_update.hpp"
#include "macky/shared_cache.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

static std::string g_menu_state_dir;

@interface MackySharedCacheMenuTarget : NSObject
- (void)toggle:(NSMenuItem*)sender;
@end

@implementation MackySharedCacheMenuTarget
- (void)toggle:(NSMenuItem*)sender {
    using namespace macky::shared_cache;
    const bool on = ReadConsent(g_menu_state_dir) != Consent::Yes;
    WriteConsent(g_menu_state_dir, on);
    sender.state = on ? NSControlStateValueOn : NSControlStateValueOff;
}
@end

namespace macky::shared_cache {
namespace {

Options g_options;
std::atomic<bool> g_clean_exit{false};
bool g_installed = false;

NSURLSession* EphemeralSession(double timeout) {
    NSURLSessionConfiguration* c = NSURLSessionConfiguration.ephemeralSessionConfiguration; // no cookies, no cache on disk
    c.timeoutIntervalForRequest = timeout;
    c.timeoutIntervalForResource = timeout + 1.0;
    c.HTTPShouldSetCookies = NO;
    c.HTTPCookieStorage = nil;
    c.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    return [NSURLSession sessionWithConfiguration:c];
}

void ExitHook() {
    if (!g_clean_exit.load() || g_options.endpoint_url.empty()) return;
    @autoreleasepool {
        if (ReadConsent(g_options.state_dir) != Consent::Yes) return;
        const std::string sha = diag::Sha256File(g_options.exe_path);
        if (sha.empty()) return;
        const RunStats st = RunUpload(g_options, sha, HttpSender(g_options.endpoint_url));
        std::fprintf(stderr, "[cache] chunks=%u enviados=%u descartados=%u en_cola=%u pso+=%u dir+=%llu aristas+=%llu\n", st.chunks_built, st.sent,
                     st.dropped, st.still_queued, st.pso_lines, (unsigned long long)st.addrs, (unsigned long long)st.edges);
    }
}

NSMenu* HelpMenu() {
    if (NSApp.helpMenu) return NSApp.helpMenu;
    NSMenu* main = NSApp.mainMenu;
    if (!main) { main = [[NSMenu alloc] initWithTitle:@""]; NSApp.mainMenu = main; }
    NSMenu* sub = [[NSMenu alloc] initWithTitle:@"Ayuda"];
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Ayuda" action:nil keyEquivalent:@""];
    item.submenu = sub;
    [main addItem:item];
    NSApp.helpMenu = sub;
    return sub;
}

}  // namespace

Sender HttpSender(const std::string& endpoint_url) {
    std::string base = endpoint_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    const std::string url = base + "/v1/upload";
    return [url](const std::string& body, double timeout) {
        @autoreleasepool {
            NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
            if (!u) return SendResult::Drop;
            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeout];
            req.HTTPMethod = @"POST";
            [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
            [req setValue:@"macky-cache/1" forHTTPHeaderField:@"User-Agent"];
            req.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
            __block SendResult result = SendResult::Retry;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            NSURLSessionDataTask* task = [EphemeralSession(timeout) dataTaskWithRequest:req completionHandler:^(NSData*, NSURLResponse* resp, NSError* err) {
                if (!err && [resp isKindOfClass:NSHTTPURLResponse.class]) {
                    const NSInteger c = ((NSHTTPURLResponse*)resp).statusCode;
                    if (c >= 200 && c < 300) result = SendResult::Sent;
                    else if (c == 429 || c >= 500) result = SendResult::Retry;
                    else result = SendResult::Drop;
                }
                dispatch_semaphore_signal(done);
            }];
            [task resume];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout + 0.5) * NSEC_PER_SEC))) != 0) {
                [task cancel];
                return SendResult::Retry;
            }
            return result;
        }
    };
}

bool Install(const Options& options) {
    if (!NSApp || g_installed) return false;
    g_installed = true;
    g_options = options;
    if (!options.seed_base_url.empty() && !options.seed_public_key_hex.empty()) {
        seed::Config sc;
        sc.game_id = options.game_id;
        sc.state_dir = options.state_dir;
        sc.shader_cache_dir = options.shader_cache_dir;
        sc.coverage_dir = options.coverage_dir;
        sc.base_url = options.seed_base_url;
        sc.public_key_hex = options.seed_public_key_hex;
        const std::string exe = options.exe_path;
        const auto cb = options.on_seed;
        std::thread([sc, exe, cb]() mutable {
            sc.exe_sha256 = diag::Sha256File(exe);
            if (sc.exe_sha256.empty()) return;
            for (const auto& [ph, val] : {std::pair<std::string, std::string>{"{game_id}", sc.game_id}, {"{exe_sha256}", sc.exe_sha256}})
                for (size_t p; (p = sc.base_url.find(ph)) != std::string::npos;) sc.base_url.replace(p, ph.size(), val);
            if (!sc.base_url.empty() && sc.base_url.back() != '/') sc.base_url += '/';
            seed::StartBackgroundUpdate(sc, cb);
        }).detach();
    }
    if (options.endpoint_url.empty()) return true; // no endpoint yet: no prompt, no menu item
    @autoreleasepool {
        if (ReadConsent(options.state_dir) == Consent::Unknown) {
            NSAlert* a = [[NSAlert alloc] init];
            a.messageText = @"¿Compartir tu caché de compilación?";
            a.informativeText = @"Se envían identificadores de shaders y estados que tu Mac ya compiló, y direcciones del código que corre nativo, "
                                @"para que el juego cargue y corra más rápido para todos.\n\n"
                                @"No se envían archivos del juego, partidas, rutas, tu IP ni datos personales. Es anónimo, se manda al cerrar el juego "
                                @"y puedes apagarlo cuando quieras en Ayuda > Compartir caché de compilación.";
            NSButton* share = [a addButtonWithTitle:@"Compartir"];
            NSButton* decline = [a addButtonWithTitle:@"No compartir"];
            // Nothing preselected (ux/dark-patterns#preselection): no default button, Esc = "No compartir".
            share.keyEquivalent = @"";
            decline.keyEquivalent = @"\033";
            // One question only (ux/dark-patterns#nagging): a "No" is stored and never asked again.
            WriteConsent(options.state_dir, [a runModal] == NSAlertFirstButtonReturn);
        }
        static MackySharedCacheMenuTarget* target = nil;
        target = [[MackySharedCacheMenuTarget alloc] init];
        g_menu_state_dir = options.state_dir;
        // Menu item with a checkmark, toggled by the user (consent stays reversible).
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Compartir caché de compilación" action:@selector(toggle:) keyEquivalent:@""];
        item.target = target;
        item.state = ReadConsent(options.state_dir) == Consent::Yes ? NSControlStateValueOn : NSControlStateValueOff;
        NSMenu* help = HelpMenu();
        if (help.numberOfItems > 0) [help addItem:[NSMenuItem separatorItem]];
        [help addItem:item];
    }
    std::atexit(ExitHook); // registered early: runs after later statics (the coverage map is written first)
    return true;
}

void MarkCleanExit() { g_clean_exit.store(true); }

}  // namespace macky::shared_cache

namespace macky::seed {

HttpGet HttpGetter(double timeout) {
    return [timeout](const std::string& url, std::string* body) {
        @autoreleasepool {
            NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
            if (!u) return false;
            NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:u cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeout];
            [req setValue:@"macky-semilla/1" forHTTPHeaderField:@"User-Agent"];
            __block bool ok = false;
            __block NSData* data = nil;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            NSURLSessionDataTask* task = [shared_cache::EphemeralSession(timeout) dataTaskWithRequest:req completionHandler:^(NSData* d, NSURLResponse* resp, NSError* err) {
                if (!err && [resp isKindOfClass:NSHTTPURLResponse.class] && ((NSHTTPURLResponse*)resp).statusCode == 200) { ok = true; data = d; }
                dispatch_semaphore_signal(done);
            }];
            [task resume];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout + 1.0) * NSEC_PER_SEC))) != 0) { [task cancel]; return false; }
            if (!ok) return false;
            body->assign(static_cast<const char*>(data.bytes), data.length);
            return true;
        }
    };
}

void StartBackgroundUpdate(const Config& cfg, std::function<void(const Result&)> on_done) {
    const Result r = Update(cfg, HttpGetter());
    static const char* const names[] = {"aplicada", "al dia", "RECHAZADA", "sin red", "desactivada"};
    std::fprintf(stderr, "[semilla] %s v%llu: %s (pso+=%u dir+=%llu aristas+=%llu%s)\n", names[static_cast<int>(r.status)], (unsigned long long)r.version,
                 r.message.c_str(), r.pso_added, (unsigned long long)r.addrs_added, (unsigned long long)r.edges_added, r.recompile ? ", recompilar dylib" : "");
    if (on_done) on_done(r);
}

}  // namespace macky::seed
