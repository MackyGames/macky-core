#include "macky/steam_bridge/steamclient_fetch.hpp"

#include "macky/ed25519.hpp"
#include "macky/game_launch.hpp"
#include "macky/pe_loader.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"

#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

extern char** environ;

namespace fs = std::filesystem;

@interface MackySteamClientDownload : NSObject <NSURLSessionDataDelegate>
@end

@implementation MackySteamClientDownload {
@public
    std::function<bool(const char*, size_t)> sink;
    bool ok;
    bool finished;
    NSInteger status_code;
    std::string error_text;
    std::mutex mu;
    std::condition_variable cv;
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)task
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completion {
    status_code = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse*)response).statusCode : 0;
    ok = (status_code == 200);
    completion(ok ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data {
    __block bool keep_going = true;
    [data enumerateByteRangesUsingBlock:^(const void* ptr, NSRange range, BOOL* stop) {
        if (keep_going && !self->sink(static_cast<const char*>(ptr), range.length)) {
            keep_going = false;
            *stop = YES;
        }
    }];
    if (!keep_going) {
        ok = false;
        [task cancel];
    }
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completion {
    NSString* scheme = request.URL.scheme.lowercaseString;
    NSString* host = request.URL.host.lowercaseString;
    const bool allow = [scheme isEqualToString:@"https"] ||
                       ([scheme isEqualToString:@"http"] &&
                        ([host isEqualToString:@"127.0.0.1"] || [host isEqualToString:@"localhost"]));
    completion(allow ? request : nil);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    std::lock_guard<std::mutex> lock(mu);
    if (error) {
        ok = false;
        error_text = error.localizedDescription.UTF8String ?: "network error";
    }
    finished = true;
    cv.notify_all();
}
@end

namespace macky::steam_bridge {
namespace {

constexpr uint64_t kMaxManifestBytes = 2ull << 20;   // 2 MiB
constexpr uint64_t kMaxPackageBytes = 128ull << 20;  // 128 MiB (bins_misc_ubuntu12 is ~29 MB)

bool IsAllowedUrl(const std::string& url) {
    if (url.rfind("https://", 0) == 0) return true;
    if (url.rfind("http://127.0.0.1:", 0) == 0 || url.rfind("http://localhost:", 0) == 0 ||
        url.rfind("http://127.0.0.1/", 0) == 0 || url.rfind("http://localhost/", 0) == 0) {
        return true;
    }
    return false;
}

std::string JoinUrl(const std::string& base, const std::string& leaf) {
    if (base.empty()) return leaf;
    if (base.back() == '/') return base + leaf;
    return base + "/" + leaf;
}

std::string LowerHex(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool IsHex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool IsSafeArchiveName(const std::string& name) {
    if (name.empty() || name.size() > 256) return false;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find("..") != std::string::npos) {
        return false;
    }
    for (char c : name) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

std::string Sha256FileHex(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    std::vector<char> buf(1 << 18);
    while (in.read(buf.data(), static_cast<std::streamsize>(buf.size())) || in.gcount() > 0) {
        CC_SHA256_Update(&ctx, buf.data(), static_cast<CC_LONG>(in.gcount()));
    }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    return ed25519::ToHex(digest, sizeof(digest));
}

bool DownloadStream(const std::string& url,
                    uint64_t max_bytes,
                    double timeout_s,
                    const std::function<bool(const char*, size_t)>& sink,
                    std::string& detail_out) {
    if (!IsAllowedUrl(url)) {
        detail_out = "disallowed URL scheme";
        return false;
    }
    @autoreleasepool {
        NSURL* nsurl = [NSURL URLWithString:@(url.c_str())];
        if (!nsurl) {
            detail_out = "invalid URL";
            return false;
        }
        MackySteamClientDownload* delegate = [MackySteamClientDownload new];
        uint64_t received = 0;
        delegate->ok = false;
        delegate->finished = false;
        delegate->status_code = 0;
        delegate->sink = [&](const char* data, size_t len) -> bool {
            received += len;
            if (received > max_bytes) return false;
            return sink(data, len);
        };

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = timeout_s;
        cfg.timeoutIntervalForResource = std::max(timeout_s, 180.0);
        cfg.HTTPShouldSetCookies = NO;
        cfg.URLCache = nil;

        NSOperationQueue* queue = [NSOperationQueue new];
        queue.maxConcurrentOperationCount = 1;
        NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:queue];

        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsurl];
        req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        [req setValue:@"MackyGames" forHTTPHeaderField:@"User-Agent"];

        NSURLSessionDataTask* task = [session dataTaskWithRequest:req];
        [task resume];

        {
            std::unique_lock<std::mutex> lock(delegate->mu);
            delegate->cv.wait(lock, [&] { return delegate->finished; });
        }
        [session finishTasksAndInvalidate];

        if (!delegate->ok) {
            if (!delegate->error_text.empty()) {
                detail_out = delegate->error_text;
            } else if (delegate->status_code != 0) {
                detail_out = "HTTP " + std::to_string(delegate->status_code);
            } else {
                detail_out = "download failed";
            }
            return false;
        }
        return true;
    }
}

int RunUnzipExtract(const std::string& zip_path,
                    const std::string& dest_dir,
                    const std::vector<std::string>& members) {
    std::vector<std::string> argv = {"/usr/bin/unzip", "-o", "-q", "-j", zip_path};
    for (const auto& m : members) argv.push_back(m);
    argv.push_back("-d");
    argv.push_back(dest_dir);

    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (auto& s : argv) args.push_back(const_cast<char*>(s.c_str()));
    args.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);

    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, args[0], &fa, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool AtomicInstallFile(const std::string& src_path, const std::string& dst_path) {
    std::error_code ec;
    const fs::path dst(dst_path);
    fs::create_directories(dst.parent_path(), ec);
    if (ec) return false;
    const fs::path tmp = dst.string() + ".tmp." + std::to_string(::getpid());
    fs::remove(tmp, ec);
    ec.clear();
    fs::copy_file(src_path, tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    const int fd = ::open(tmp.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// Tokenizes Valve VDF text into quoted strings and '{' / '}' braces.
struct VdfToken {
    enum class Kind { String, LBrace, RBrace } kind;
    std::string text;
};

std::vector<VdfToken> TokenizeVdf(const std::string& text) {
    std::vector<VdfToken> tokens;
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (std::isspace(c)) {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && text[i + 1] == '/') {
            while (i < n && text[i] != '\n') ++i;
            continue;
        }
        if (c == '{') {
            tokens.push_back({VdfToken::Kind::LBrace, "{"});
            ++i;
            continue;
        }
        if (c == '}') {
            tokens.push_back({VdfToken::Kind::RBrace, "}"});
            ++i;
            continue;
        }
        if (c == '"') {
            ++i;
            std::string s;
            while (i < n && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < n) {
                    ++i;
                    s.push_back(text[i++]);
                } else {
                    s.push_back(text[i++]);
                }
            }
            if (i < n && text[i] == '"') ++i;
            tokens.push_back({VdfToken::Kind::String, std::move(s)});
            continue;
        }
        // Unquoted bareword fallback.
        std::string s;
        while (i < n && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '{' && text[i] != '}' && text[i] != '"') {
            s.push_back(text[i++]);
        }
        if (!s.empty()) tokens.push_back({VdfToken::Kind::String, std::move(s)});
    }
    return tokens;
}

} // namespace

std::string DefaultSteamClientCacheDir() {
    if (const char* override_dir = std::getenv("MACKY_STEAM_CACHE_DIR"); override_dir && *override_dir) {
        return override_dir;
    }
    const std::string home = game::HomeDir();
    if (home.empty()) return {};
    return home + "/Library/Application Support/MackyGames/steam";
}

std::string CachedSteamClientDllPath(bool is_64bit, const std::string& cache_dir) {
    const std::string dir = cache_dir.empty() ? DefaultSteamClientCacheDir() : cache_dir;
    if (dir.empty()) return {};
    return dir + (is_64bit ? "/steamclient64.dll" : "/steamclient.dll");
}

std::vector<std::string> DefaultSteamClientCdnUrls() {
    return {
        "https://client-update.akamai.steamstatic.com",
        "https://steamcdn-a.akamaihd.net/client",
        "https://media.steampowered.com/client",
    };
}

bool ParseSteamClientManifest(const std::string& vdf_text, SteamClientPackage& out,
                              const std::string& package_name) {
    out = {};
    if (package_name.empty()) return false;
    const auto tokens = TokenizeVdf(vdf_text);
    int depth = 0;
    bool in_target = false;
    int target_depth = -1;

    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& tok = tokens[i];
        if (tok.kind == VdfToken::Kind::LBrace) {
            ++depth;
            continue;
        }
        if (tok.kind == VdfToken::Kind::RBrace) {
            if (in_target && depth == target_depth) {
                in_target = false;
                break;
            }
            --depth;
            continue;
        }
        // String token.
        if (!in_target) {
            if (tok.text == package_name && i + 1 < tokens.size() && tokens[i + 1].kind == VdfToken::Kind::LBrace) {
                in_target = true;
                target_depth = depth + 1;
            }
        } else if (depth == target_depth && i + 1 < tokens.size() && tokens[i + 1].kind == VdfToken::Kind::String) {
            const std::string& key = tok.text;
            const std::string& val = tokens[i + 1].text;
            if (key == "file") {
                out.file = val;
            } else if (key == "size") {
                try {
                    out.size = std::stoull(val);
                } catch (...) {
                    out.size = 0;
                }
            } else if (key == "sha2") {
                out.sha256 = LowerHex(val);
            }
            ++i; // consume value
        }
    }

    return IsSafeArchiveName(out.file) && out.size > 0 && out.size <= kMaxPackageBytes && IsHex64(out.sha256);
}

bool IsValidWindowsSteamClientDll(const std::string& path, bool expect_64bit) {
    if (path.empty()) return false;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    if (!expect_64bit) {
        PeImage pe;
        return pe.LoadFromFile(path) && pe.IsDll() &&
               pe.FindExport("CreateInterface") != nullptr &&
               pe.FindExport("Steam_BGetCallback") != nullptr;
    }
    Pe64Image pe64;
    constexpr uint16_t kImageFileDll = 0x2000u;
    return pe64.LoadFromFile(path) &&
           (pe64.FileCharacteristics() & kImageFileDll) != 0 &&
           pe64.FindExportByName("CreateInterface") != nullptr &&
           pe64.FindExportByName("Steam_BGetCallback") != nullptr;
}

FetchSteamClientResult FetchWindowsSteamClientDlls(const FetchSteamClientOptions& options) {
    FetchSteamClientResult res;
    const std::string cache_dir = options.cache_dir.empty() ? DefaultSteamClientCacheDir() : options.cache_dir;
    if (cache_dir.empty()) {
        res.error_code = "write_error";
        res.detail = "empty cache directory";
        return res;
    }
    const std::vector<std::string> base_urls =
        options.base_urls.empty() ? DefaultSteamClientCdnUrls() : options.base_urls;

    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    if (ec) {
        res.error_code = "write_error";
        res.detail = ec.message();
        return res;
    }

    // 1. Fetch and parse Valve's public manifest from the CDN (trying fallbacks in order).
    SteamClientPackage pkg;
    bool got_manifest = false;
    bool manifest_network_ok = false;
    std::string last_err;
    for (const auto& base : base_urls) {
        if (options.progress && !options.progress(0, 0)) {
            res.cancelled = true;
            return res;
        }
        std::string vdf;
        std::string err;
        const std::string manifest_url = JoinUrl(base, options.manifest_name);
        const bool downloaded = DownloadStream(
            manifest_url, kMaxManifestBytes, 15.0,
            [&](const char* data, size_t len) {
                if (options.progress && !options.progress(0, 0)) {
                    res.cancelled = true;
                    return false;
                }
                vdf.append(data, len);
                return true;
            },
            err);
        if (res.cancelled) return res;
        if (!downloaded) {
            last_err = err;
            continue;
        }
        manifest_network_ok = true;
        if (ParseSteamClientManifest(vdf, pkg, options.package_name)) {
            got_manifest = true;
            break;
        }
        last_err = "manifest missing valid " + options.package_name;
    }
    if (!got_manifest) {
        res.error_code = manifest_network_ok ? "bad_manifest" : "steam_client_offline";
        res.detail = last_err;
        return res;
    }

    // 2. Download the archive to a temporary file in cache_dir, reporting progress.
    const fs::path tmp_zip = fs::path(cache_dir) / (".steam_bins_misc." + std::to_string(::getpid()) + ".zip.tmp");
    const fs::path tmp_extract = fs::path(cache_dir) / (".steam_extract." + std::to_string(::getpid()));
    auto cleanup = [&] {
        std::error_code cec;
        fs::remove(tmp_zip, cec);
        fs::remove_all(tmp_extract, cec);
    };

    bool downloaded_zip = false;
    for (const auto& base : base_urls) {
        fs::remove(tmp_zip, ec);
        std::ofstream out(tmp_zip, std::ios::binary | std::ios::trunc);
        if (!out) {
            cleanup();
            res.error_code = "write_error";
            res.detail = "cannot open temp zip";
            return res;
        }
        uint64_t done = 0;
        std::string err;
        const std::string pkg_url = JoinUrl(base, pkg.file);
        const bool ok = DownloadStream(
            pkg_url, std::min<uint64_t>(pkg.size + (1ull << 20), kMaxPackageBytes), 30.0,
            [&](const char* data, size_t len) {
                out.write(data, static_cast<std::streamsize>(len));
                if (!out) return false;
                done += len;
                if (options.progress && !options.progress(done, pkg.size)) {
                    res.cancelled = true;
                    return false;
                }
                return true;
            },
            err);
        out.close();
        if (res.cancelled) {
            cleanup();
            return res;
        }
        if (ok) {
            downloaded_zip = true;
            break;
        }
        last_err = err;
    }
    if (!downloaded_zip) {
        cleanup();
        res.error_code = "steam_client_offline";
        res.detail = last_err;
        return res;
    }

    // 3. Verify SHA-256 of the downloaded archive against the manifest.
    const std::string actual_sha = Sha256FileHex(tmp_zip.string());
    if (actual_sha != pkg.sha256) {
        cleanup();
        res.error_code = "bad_sha256";
        res.detail = "expected " + pkg.sha256 + ", got " + actual_sha;
        return res;
    }

    // 4. Extract steamclient.dll (and steamclient64.dll if present).
    // In Valve's bins_misc_ubuntu12.zip, legacycompat\steamclient*.dll are symlinks to ../steamclient*.dll
    // at the archive root; try root first and fall back to legacycompat/ only if the root entry is absent.
    fs::remove_all(tmp_extract, ec);
    fs::create_directories(tmp_extract, ec);
    const auto extract_dll = [&](const char* root_name, const char* legacy_name, bool expect_64bit) -> fs::path {
        const fs::path dst = tmp_extract / root_name;
        for (const char* member : {root_name, legacy_name}) {
            std::error_code rec;
            fs::remove(dst, rec);
            const int rc = RunUnzipExtract(tmp_zip.string(), tmp_extract.string(), {member});
            if (rc == 0 && fs::is_regular_file(dst, rec) && IsValidWindowsSteamClientDll(dst.string(), expect_64bit)) {
                return dst;
            }
        }
        return {};
    };

    const fs::path extracted32 = extract_dll("steamclient.dll", "legacycompat/steamclient.dll", false);
    if (extracted32.empty()) {
        cleanup();
        res.error_code = "invalid_dll";
        res.detail = "valid steamclient.dll not found in archive";
        return res;
    }
    const fs::path extracted64 = extract_dll("steamclient64.dll", "legacycompat/steamclient64.dll", true);
    const bool valid64 = !extracted64.empty();
    if (options.require_64bit && !valid64) {
        cleanup();
        res.error_code = "invalid_dll";
        res.detail = "valid steamclient64.dll not found in archive";
        return res;
    }

    // 6. Atomically install verified DLLs into cache_dir.
    const std::string target32 = CachedSteamClientDllPath(false, cache_dir);
    if (!AtomicInstallFile(extracted32.string(), target32)) {
        cleanup();
        res.error_code = "write_error";
        res.detail = "failed to install " + target32;
        return res;
    }
    res.dll32_path = target32;

    if (valid64) {
        const std::string target64 = CachedSteamClientDllPath(true, cache_dir);
        if (AtomicInstallFile(extracted64.string(), target64)) {
            res.dll64_path = target64;
        } else if (options.require_64bit) {
            cleanup();
            res.error_code = "write_error";
            res.detail = "failed to install " + target64;
            return res;
        }
    }

    cleanup();
    res.ok = true;
    return res;
}

} // namespace macky::steam_bridge
