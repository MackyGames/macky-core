#include "macky/app_update.hpp"

#include "macky/ed25519.hpp"
#include "macky/install.hpp"
#include "macky/launcher_helper.hpp"

#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>

#include <libproc.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/stdio.h>
#include <unistd.h>

namespace fs = std::filesystem;

// One request whose bytes are handed over as they come, so a cut leaves all that arrived on disk.
@interface MackyUpdateDownload : NSObject <NSURLSessionDataDelegate>
@end
@implementation MackyUpdateDownload {
@public
    std::function<void()> restarted;
    macky::update::Sink sink;
    uint64_t offset;
    bool ok, finished;
    std::mutex mu;
    std::condition_variable cv;
}
- (void)URLSession:(NSURLSession*)s dataTask:(NSURLSessionDataTask*)t didReceiveResponse:(NSURLResponse*)r completionHandler:(void (^)(NSURLSessionResponseDisposition))go {
    const NSInteger code = [r isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse*)r).statusCode : 0;
    if (code == 200 && offset > 0) restarted();
    ok = code == 200 || (code == 206 && offset > 0);
    go(ok ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession*)s dataTask:(NSURLSessionDataTask*)t didReceiveData:(NSData*)d {
    __block bool on = true;
    [d enumerateByteRangesUsingBlock:^(const void* p, NSRange r, BOOL* stop) {
        if (on && !self->sink(static_cast<const char*>(p), r.length)) on = false, *stop = YES;
    }];
    if (!on) ok = false, [t cancel];
}
- (void)URLSession:(NSURLSession*)s task:(NSURLSessionTask*)t willPerformHTTPRedirection:(NSHTTPURLResponse*)r newRequest:(NSURLRequest*)q completionHandler:(void (^)(NSURLRequest*))go {
    go([q.URL.scheme isEqualToString:@"https"] ? q : nil);
}
- (void)URLSession:(NSURLSession*)s task:(NSURLSessionTask*)t didCompleteWithError:(NSError*)e {
    std::lock_guard<std::mutex> lock(mu);
    if (e) ok = false;
    finished = true;
    cv.notify_all();
}
@end

namespace macky::update {
namespace {

constexpr uint64_t kMaxZip = 4ull << 30;

std::string Sha256File(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    std::vector<char> buf(1 << 20);
    while (in.read(buf.data(), static_cast<std::streamsize>(buf.size())) || in.gcount() > 0) CC_SHA256_Update(&c, buf.data(), static_cast<CC_LONG>(in.gcount()));
    uint8_t d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(d, &c);
    return ed25519::ToHex(d, sizeof(d));
}

NSDictionary* Info(const std::string& app) {
    return [NSDictionary dictionaryWithContentsOfFile:@((app + "/Contents/Info.plist").c_str())] ?: @{};
}
std::string InfoText(const std::string& app, NSString* key) {
    id v = Info(app)[key];
    return [v isKindOfClass:NSString.class] ? std::string([v UTF8String]) : std::string();
}
uint64_t Build(const std::string& app) { return std::strtoull(InfoText(app, @"CFBundleVersion").c_str(), nullptr, 10); }

// Whole and unchanged since it was signed. An app that is signed by a developer is only replaced by the same developer's.
bool SignedLike(const std::string& now, const std::string& before) {
    const auto code = [](const std::string& app) {
        SecStaticCodeRef c = nullptr;
        SecStaticCodeCreateWithPath((__bridge CFURLRef)[NSURL fileURLWithPath:@(app.c_str())], kSecCSDefaultFlags, &c);
        return c;
    };
    const auto team = [](SecStaticCodeRef c) {
        CFDictionaryRef info = nullptr;
        if (!c || SecCodeCopySigningInformation(c, kSecCSSigningInformation, &info) != errSecSuccess) return std::string();
        NSDictionary* d = CFBridgingRelease(info);
        NSString* t = d[(__bridge NSString*)kSecCodeInfoTeamIdentifier];
        return t ? std::string(t.UTF8String) : std::string();
    };
    SecStaticCodeRef a = code(now), b = code(before);
    const bool ok = a && SecStaticCodeCheckValidity(a, kSecCSCheckAllArchitectures | kSecCSCheckNestedCode | kSecCSStrictValidate, nullptr) == errSecSuccess &&
                    (team(b).empty() || team(a) == team(b));
    if (a) CFRelease(a);
    if (b) CFRelease(b);
    return ok;
}

// Something of the app other than its launcher is running: the game.
bool Playing(const std::string& app) {
    const std::string folder = fs::weakly_canonical(app).string() + "/Contents/MacOS/", launcher = folder + InfoText(app, @"CFBundleExecutable");
    std::vector<pid_t> pids(static_cast<size_t>(std::max(0, proc_listallpids(nullptr, 0))) + 64);
    const int n = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    for (int i = 0; i < n; ++i) {
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pids[static_cast<size_t>(i)], path, sizeof(path)) > 0 && std::string(path).rfind(folder, 0) == 0 && launcher != path) return true;
    }
    return false;
}

// The app opens on its own and says so by ending well: everything a normal start needs, without showing a window.
bool Opens(const std::string& app, const Options& o) {
    const auto t0 = std::chrono::steady_clock::now();
    const std::string exe = app + "/Contents/MacOS/" + InfoText(app, @"CFBundleExecutable");
    bool late = false;
    NSTask* task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(exe.c_str())];
    task.arguments = @[ @"--opens" ];
    task.standardOutput = task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) return false;
    while (task.running) {
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > o.start_timeout) {
            late = true;
            kill(task.processIdentifier, SIGKILL);
            break;
        }
        usleep(50'000);
    }
    [task waitUntilExit];
    return !late && task.terminationReason == NSTaskTerminationReasonExit && task.terminationStatus == 0;
}

bool GetText(const Options& o, const std::string& base_url, const std::string& name, std::string* out) {
    return o.get(base_url + name, 0, [] {}, [&](const char* p, size_t n) {
        out->append(p, n);
        return out->size() < 64 * 1024;
    });
}

Found LookFeed(const Options& o, const std::string& base_url, const ed25519::PublicKey& key, Release* out, std::string* error) {
    const auto fail = [&](const char* why) { if (error) *error = why; return Found::Failed; };
    std::string json, hex;
    if (!GetText(o, base_url, "update.json", &json) || !GetText(o, base_url, "update.json.sig", &hex)) return fail("update_network");
    while (!hex.empty() && std::isspace(static_cast<unsigned char>(hex.back()))) hex.pop_back();
    ed25519::Signature sig;
    if (!ed25519::FromHex(hex, sig.data(), sig.size()) || !ed25519::Verify(key, reinterpret_cast<const uint8_t*>(json.data()), json.size(), sig) ||
        !ParseRelease(json, out) || out->bundle_id != InfoText(o.app, @"CFBundleIdentifier")) return fail("update_signature");
    return out->build > Build(o.app) ? Found::Newer : Found::UpToDate;
}

Found LookResolved(const Options& o, Release* out, std::string* chosen_feed, std::string* error) {
    ed25519::PublicKey key;
    if (o.feed_url.empty() || !ed25519::FromHex(o.public_key_hex, key.data(), key.size())) return Found::Off;
    if (o.channel != Channel::Beta || o.beta_feed_url.empty()) {
        if (chosen_feed) *chosen_feed = o.feed_url;
        return LookFeed(o, o.feed_url, key, out, error);
    }
    Release stable_r, beta_r;
    std::string stable_err, beta_err;
    const Found sf = LookFeed(o, o.feed_url, key, &stable_r, &stable_err);
    const Found bf = LookFeed(o, o.beta_feed_url, key, &beta_r, &beta_err);
    if ((sf == Found::Failed && stable_err == "update_signature") || (bf == Found::Failed && beta_err == "update_signature")) {
        if (error) *error = "update_signature";
        return Found::Failed;
    }
    const bool s_new = sf == Found::Newer, b_new = bf == Found::Newer;
    if (s_new && b_new) {
        if (beta_r.build > stable_r.build) {
            *out = beta_r;
            if (chosen_feed) *chosen_feed = o.beta_feed_url;
        } else {
            *out = stable_r;
            if (chosen_feed) *chosen_feed = o.feed_url;
        }
        return Found::Newer;
    }
    if (b_new) { *out = beta_r; if (chosen_feed) *chosen_feed = o.beta_feed_url; return Found::Newer; }
    if (s_new) { *out = stable_r; if (chosen_feed) *chosen_feed = o.feed_url; return Found::Newer; }
    if (sf == Found::UpToDate || bf == Found::UpToDate) return Found::UpToDate;
    if (error) *error = !stable_err.empty() ? stable_err : beta_err;
    return Found::Failed;
}

}  // namespace

bool ParseRelease(const std::string& json, Release* out) {
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:json.data() length:json.size()];
        NSDictionary* d = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if (![d isKindOfClass:NSDictionary.class]) return false;
        const auto text = [&](NSString* k) { return [d[k] isKindOfClass:NSString.class] ? std::string([d[k] UTF8String]) : std::string(); };
        const auto number = [&](NSString* k) -> uint64_t { return [d[k] isKindOfClass:NSNumber.class] && [d[k] longLongValue] > 0 ? [d[k] unsignedLongLongValue] : 0; };
        Release r{text(@"bundle_id"), text(@"version"), text(@"zip"), text(@"sha256"), number(@"build"), number(@"size")};
        uint8_t hash[32];
        if (number(@"format") != 1 || r.bundle_id.empty() || r.version.empty() || r.version.size() > 32 || !r.build || !r.size || r.size > kMaxZip) return false;
        if (r.zip.empty() || r.zip[0] == '.' || r.zip.find_first_of("/\\?#%") != std::string::npos || !ed25519::FromHex(r.sha256, hash, 32)) return false;
        *out = r;
        return true;
    }
}

std::string WriteRelease(const Release& r) {
    @autoreleasepool {
        NSData* d = [NSJSONSerialization dataWithJSONObject:@{
            @"format" : @1, @"bundle_id" : @(r.bundle_id.c_str()), @"version" : @(r.version.c_str()), @"build" : @(r.build),
            @"zip" : @(r.zip.c_str()), @"size" : @(r.size), @"sha256" : @(r.sha256.c_str())
        } options:NSJSONWritingSortedKeys error:nil];
        return std::string(static_cast<const char*>(d.bytes), d.length);
    }
}

Get HttpGet() {
    return [](const std::string& url, uint64_t offset, const std::function<void()>& restarted, const Sink& sink) {
        @autoreleasepool {
            NSURL* u = [NSURL URLWithString:@(url.c_str())];
            const bool here = [u.scheme isEqualToString:@"http"] && [u.host isEqualToString:@"127.0.0.1"];
            if (!u || !([u.scheme isEqualToString:@"https"] || here)) return false;
            NSURLSessionConfiguration* c = NSURLSessionConfiguration.ephemeralSessionConfiguration;  // no cookies, no cache
            c.timeoutIntervalForRequest = 20;
            c.HTTPAdditionalHeaders = @{@"User-Agent" : @"MackyGames", @"Accept-Encoding" : @"identity"};
            MackyUpdateDownload* d = [MackyUpdateDownload new];
            d->restarted = restarted, d->sink = sink, d->offset = offset, d->ok = false, d->finished = false;
            NSURLSession* s = [NSURLSession sessionWithConfiguration:c delegate:d delegateQueue:nil];
            NSMutableURLRequest* q = [NSMutableURLRequest requestWithURL:u];
            if (offset) [q setValue:[NSString stringWithFormat:@"bytes=%llu-", offset] forHTTPHeaderField:@"Range"];
            NSURLSessionDataTask* t = [s dataTaskWithRequest:q];
            [t resume];
            std::unique_lock<std::mutex> lock(d->mu);
            while (!d->finished) {
                d->cv.wait_for(lock, std::chrono::milliseconds(200));
                if (steps::StopRequested()) [t cancel];
            }
            [s finishTasksAndInvalidate];
            return d->ok;
        }
    };
}

Channel ChannelFromText(const std::string& text) { return text == "beta" ? Channel::Beta : Channel::Stable; }
const char* ChannelName(Channel channel) { return channel == Channel::Beta ? "beta" : "stable"; }
bool IsPrerelease(const std::string& app) {
    @autoreleasepool { return InfoText(app, @"CFBundleShortVersionString").find('-') != std::string::npos; }
}
Channel DefaultChannel(const std::string& app) { return IsPrerelease(app) ? Channel::Beta : Channel::Stable; }
Channel ReadChannel(const std::string& state_dir, Channel fallback) {
    const std::string v = helper::Value(state_dir, "update_channel");
    if (v == "beta") return Channel::Beta;
    if (v == "stable") return Channel::Stable;
    return fallback;
}
bool WriteChannel(const std::string& state_dir, Channel channel) { return helper::SetValue(state_dir, "update_channel", ChannelName(channel)); }

bool Configured(const std::string& app) {
    @autoreleasepool {
        ed25519::PublicKey key;
        return !InfoText(app, @"MackyUpdateURL").empty() && ed25519::FromHex(InfoText(app, @"MackyUpdateKey"), key.data(), key.size());
    }
}

Options OptionsOf(const std::string& app, const std::string& work_dir) {
    @autoreleasepool {
        Options o;
        o.app = app;
        o.work_dir = work_dir;
        o.feed_url = InfoText(app, @"MackyUpdateURL");
        o.beta_feed_url = InfoText(app, @"MackyUpdateBetaURL");
        o.public_key_hex = InfoText(app, @"MackyUpdateKey");
        if (!work_dir.empty()) o.channel = ReadChannel(fs::path(work_dir).parent_path().string(), DefaultChannel(app));
        return o;
    }
}

Found Look(const Options& o, Release* out, std::string* error) {
    @autoreleasepool { return LookResolved(o, out, nullptr, error); }
}

steps::StepEnd Install(const Options& o, const steps::Report& report) {
    @autoreleasepool {
        using steps::StepEnd;
        Release r;
        std::string feed, error;
        const Found found = LookResolved(o, &r, &feed, &error);
        if (steps::StopRequested()) return StepEnd::Stop();
        if (found == Found::Failed) return StepEnd::Fail(error);
        if (found != Found::Newer) return StepEnd::Ok();

        std::error_code ec;
        const fs::path app = fs::path(o.app), beside = app.parent_path();
        if (::access(beside.c_str(), W_OK) != 0 || ::access(app.c_str(), W_OK) != 0) return StepEnd::Fail("not_writable", beside.string());

        // 1. Download. The name carries the hash: the pieces of another release are never glued to this one.
        fs::create_directories(o.work_dir, ec);
        const std::string zip = o.work_dir + "/" + r.sha256 + ".zip";
        for (const auto& e : fs::directory_iterator(o.work_dir, ec))
            if (e.path().extension() == ".zip" && e.path().string() != zip) fs::remove(e.path(), ec);  // of a release that is no longer the last
        uint64_t have = fs::exists(zip, ec) ? fs::file_size(zip, ec) : 0;
        if (have > r.size) fs::remove(zip, ec), have = 0;
        const std::string staging = (beside / ("." + app.stem().string() + ".update")).string();
        const auto space = install::FreeSpace(o.work_dir);
        if (space < r.size - have + r.size * 4) return StepEnd::Fail("no_space", std::to_string((r.size - have + r.size * 4 - space) / 1'000'000));
        if (have < r.size) {
            std::ofstream file(zip, std::ios::binary | std::ios::app);
            report(have, r.size, "download");
            const bool ok = o.get(feed + r.zip, have,
                [&] { file.close(); file.open(zip, std::ios::binary | std::ios::trunc); have = 0; },
                [&](const char* p, size_t n) {
                    if (have + n > r.size || !file.write(p, static_cast<std::streamsize>(n))) return false;
                    have += n;
                    report(have, r.size, "download");
                    return !steps::StopRequested();
                });
            file.close();
            if (steps::StopRequested()) return StepEnd::Stop();
            if (!ok || have < r.size) return StepEnd::Fail("update_network");
        }
        report(0, 0, "check");
        if (Sha256File(zip) != r.sha256) return fs::remove(zip, ec), StepEnd::Fail("update_damaged");

        // 2. Unpack next to the app: the swap needs the same disk. The folder is only ours.
        fs::remove_all(staging, ec);
        const int unpacked = helper::RunProgram({"/usr/bin/ditto", "-x", "-k", zip, staging}, {}, o.work_dir + "/unpack.log");
        if (steps::StopRequested()) return fs::remove_all(staging, ec), StepEnd::Stop();
        std::string fresh;
        for (const auto& e : fs::directory_iterator(staging, ec))
            if (e.path().extension() == ".app" && !fs::is_symlink(e.path())) fresh = e.path().string();
        const auto give_up = [&](const char* why) { fs::remove_all(staging, ec); return StepEnd::Fail(why); };
        if (unpacked != 0 || fresh.empty() || InfoText(fresh, @"CFBundleIdentifier") != r.bundle_id || Build(fresh) != r.build || !SignedLike(fresh, o.app))
            return fs::remove(zip, ec), give_up("update_damaged");

        // 3. It opens before it is put in place, and again there. From the swap on there is always a whole app.
        if (Playing(o.app)) return give_up("game_running");
        report(0, 0, "open");
        if (!Opens(fresh, o)) return give_up("update_does_not_open");
        if (steps::StopRequested()) return fs::remove_all(staging, ec), StepEnd::Stop();
        if (::renamex_np(fresh.c_str(), app.c_str(), RENAME_SWAP) != 0) return give_up("not_writable");
        if (!Opens(app, o)) {
            ::renamex_np(fresh.c_str(), app.c_str(), RENAME_SWAP);
            return give_up("update_does_not_open");
        }
        fs::remove_all(staging, ec);
        fs::remove(zip, ec);
        return StepEnd::Ok(r.version);
    }
}

std::string Pack(const std::string& app, const std::string& private_seed_hex, const std::string& out) {
    @autoreleasepool {
        ed25519::Seed seed;
        if (!ed25519::FromHex(private_seed_hex, seed.data(), seed.size())) return "bad private key";
        if (!SignedLike(app, app)) return "the app is not signed, or it changed after that";
        std::error_code ec;
        fs::create_directories(out, ec);
        std::string name = fs::path(app).stem().string() + ".zip";
        for (char& c : name) if (c == ' ') c = '-';  // it is part of an address
        const std::string zip = out + "/" + name;
        if (helper::RunProgram({"/usr/bin/ditto", "-c", "-k", "--keepParent", app, zip}, {}, "/dev/null") != 0) return "could not pack " + app;
        const Release r{InfoText(app, @"CFBundleIdentifier"), InfoText(app, @"CFBundleShortVersionString"), name, Sha256File(zip), Build(app), fs::file_size(zip, ec)};
        const std::string json = WriteRelease(r);
        Release again;
        if (!ParseRelease(json, &again)) return "the app has no identifier, version or build number";
        const auto sig = ed25519::Sign(seed, reinterpret_cast<const uint8_t*>(json.data()), json.size());
        std::ofstream(out + "/update.json", std::ios::binary) << json;
        std::ofstream(out + "/update.json.sig", std::ios::binary) << ed25519::ToHex(sig.data(), sig.size()) << "\n";
        return "";
    }
}

int CheckCommand(steps::Writer& out, const Options& o) {
    Release r;
    if (Look(o, &r) == Found::Newer) out.Line(steps::Object().Text("result", "update").Text("version", r.version).Number("size", r.size));
    return out.Done("update_check"), 0;  // no network is not a problem of the player's
}

int InstallCommand(steps::Writer& out, const Options& o) {
    // Both folders, before the locks: an app that never prepared anything (MackyStore) has none of them.
    const fs::path prepare = fs::path(o.work_dir).parent_path() / "prepare";
    std::error_code ec;
    fs::create_directories(o.work_dir, ec);
    fs::create_directories(prepare, ec);
    const steps::Lock lock(o.work_dir + "/update.lock");
    if (!lock.Held()) return out.Failed("update", "already_running"), 1;
    const steps::Lock preparing((prepare / "preparing.lock").string());
    if (!preparing.Held()) return out.Failed("update", "already_running"), 1;
    out.Running("update");
    const auto end = Install(o, [&](uint64_t done, uint64_t total, const std::string& detail) { out.Running("update", done, total, detail); });
    if (end.kind == steps::StepEnd::Kind::Stopped) return out.Cancelled("update"), 2;
    if (end.kind == steps::StepEnd::Kind::Failed) return out.Failed("update", end.error, end.detail), 1;
    return out.Done("update"), 0;
}

}  // namespace macky::update
