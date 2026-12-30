// The app's own update with real bundles made here (this program is their executable) and a pretend network.
#include "macky/app_update.hpp"
#include "macky/ed25519.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;
using namespace macky;

static std::string Self() {
    char p[4096]; uint32_t n = sizeof(p);
    assert(_NSGetExecutablePath(p, &n) == 0);
    return fs::canonical(p).string();
}
static std::string Read(const fs::path& p) { std::ifstream in(p, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
static void Write(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static void Sh(const std::string& c) { if (std::system(c.c_str()) != 0) { std::fprintf(stderr, "failed: %s\n", c.c_str()); std::abort(); } }
static std::string Hash(const std::string& s) { uint8_t d[32]; CC_SHA256(s.data(), static_cast<CC_LONG>(s.size()), d); return ed25519::ToHex(d, 32); }

// `mode`: how this version behaves when it is asked to open.
static void MakeApp(const fs::path& app, int build, const std::string& mode, const std::string& id = "test.game") {
    fs::remove_all(app);
    Write(app / "Contents/Info.plist", "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>" + id +
          "</string><key>CFBundleExecutable</key><string>App</string><key>CFBundlePackageType</key><string>APPL</string><key>CFBundleVersion</key><string>" + std::to_string(build) + "</string></dict></plist>");
    Write(app / "Contents/Resources/mode", mode);
    fs::create_directories(app / "Contents/MacOS");
    fs::copy_file(Self(), app / "Contents/MacOS/App");
    Sh("/usr/bin/codesign --force --deep --sign - '" + app.string() + "' 2>/dev/null");
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--opens") {
        const std::string self = Self(), mode = Read(fs::path(self).parent_path().parent_path() / "Resources/mode");
        if (mode == "hangs") sleep(30);
        if (mode == "only_staged") return self.find(".update/") == std::string::npos;
        return mode == "good" ? 0 : 1;
    }
    const fs::path t = fs::canonical(fs::temp_directory_path()) / ("app_update_" + std::to_string(getpid()));
    fs::remove_all(t);
    const fs::path app = t / "Apps/The Game.app";
    std::map<std::string, std::string> web;
    ed25519::Seed seed{};
    seed[3] = 9;
    const auto pub = ed25519::PublicKeyFromSeed(seed);

    size_t cut = 0;              // the network ends after these bytes (0 = never)
    bool ignores_range = false;
    uint64_t served = 0, last_offset = 0;
    update::Options o;
    o.app = app, o.feed_url = "https://x/", o.public_key_hex = ed25519::ToHex(pub.data(), 32), o.work_dir = (t / "state/update").string();
    o.get = [&](const std::string& url, uint64_t offset, const std::function<void()>& restarted, const update::Sink& sink) {
        const auto it = web.find(url.substr(10));
        if (it == web.end()) return false;
        if (ignores_range && offset) restarted(), offset = 0;
        const bool zip = url.back() == 'p';
        if (zip) last_offset = offset;
        for (size_t i = offset, sent = 0; i < it->second.size(); i += 4096, sent += 4096) {
            if (zip && cut && sent >= cut) return false;
            const size_t n = std::min<size_t>(4096, it->second.size() - i);
            if (zip) served += n;
            if (!sink(it->second.data() + i, n)) return false;
        }
        return true;
    };
    const auto publish = [&](int build, const std::string& mode, const std::string& id = "test.game") {
        MakeApp(t / "new/The Game.app", build, mode, id);
        Sh("/usr/bin/ditto -c -k --keepParent '" + (t / "new/The Game.app").string() + "' '" + (t / "new.zip").string() + "'");
        const std::string zip = Read(t / "new.zip");
        const std::string json = update::WriteRelease({"test.game", "0." + std::to_string(build), "Game.zip", Hash(zip), static_cast<uint64_t>(build), zip.size()});
        const auto sig = ed25519::Sign(seed, reinterpret_cast<const uint8_t*>(json.data()), json.size());
        web = {{"update.json", json}, {"update.json.sig", ed25519::ToHex(sig.data(), 64) + "\n"}, {"Game.zip", zip}};
        cut = 0, served = 0, last_offset = 0, ignores_range = false;
    };
    const auto build = [&] { const auto s = Read(app / "Contents/Info.plist"); const auto i = s.find("CFBundleVersion</key><string>") + 29; return std::atoi(s.c_str() + i); };
    const auto install = [&] { return update::Install(o, [](uint64_t, uint64_t, const std::string&) {}); };
    const auto fails = [&](const char* why, int stays) {
        const auto e = install();
        if (e.error != why) std::fprintf(stderr, "expected %s, got '%s'\n", why, e.error.c_str());
        assert(e.kind == steps::StepEnd::Kind::Failed && e.error == why && build() == stays);
        assert(!fs::exists(t / "Apps/.The Game.update"));
    };
    update::Release r;

    // The helper's command in an app that never prepared anything: its folders are not there yet. While the game is
    // being prepared it waits for another moment.
    MakeApp(app, 1, "good");
    publish(2, "good");
    {
        std::FILE* quiet = std::fopen("/dev/null", "w");
        steps::Writer out(quiet);
        assert(!fs::exists(t / "state") && update::InstallCommand(out, o) == 0 && build() == 2);
        publish(3, "good");
        {
            const steps::Lock preparing((t / "state/prepare/preparing.lock").string());
            assert(preparing.Held() && update::InstallCommand(out, o) == 1 && build() == 2);
        }
        std::fclose(quiet);
    }

    // A normal update, and nothing to do the second time.
    MakeApp(app, 1, "good");
    publish(2, "good");
    assert(update::Look(o, &r) == update::Found::Newer && r.version == "0.2");
    assert(install().kind == steps::StepEnd::Kind::Done && build() == 2);
    assert(!fs::exists(t / "Apps/.The Game.update") && fs::is_empty(o.work_dir) == false);
    assert(update::Look(o, &r) == update::Found::UpToDate && install().kind == steps::StepEnd::Kind::Done);

    // The network goes down half way: the next time only the rest is asked for.
    publish(3, "good");
    cut = 40 * 1024;
    fails("update_network", 2);
    cut = 0;
    assert(install().kind == steps::StepEnd::Kind::Done && build() == 3 && last_offset == 40 * 1024 && served == web["Game.zip"].size());
    // And with a server that always sends the whole file.
    publish(4, "good");
    cut = 40 * 1024;
    fails("update_network", 3);
    cut = 0, ignores_range = true;
    assert(install().kind == steps::StepEnd::Kind::Done && build() == 4);

    // It does not open: before the swap, after it, or it never ends. The previous one is there.
    o.start_timeout = 20;
    publish(5, "bad");
    fails("update_does_not_open", 4);
    publish(5, "only_staged");
    fails("update_does_not_open", 4);
    o.start_timeout = 1;
    publish(5, "hangs");
    fails("update_does_not_open", 4);
    o.start_timeout = 20;

    // What is not ours or did not arrive whole.
    publish(5, "good");
    web["update.json"][20] ^= 1;
    fails("update_signature", 4);
    publish(5, "good");
    web["Game.zip"][web["Game.zip"].size() / 2] ^= 1;
    fails("update_damaged", 4);
    publish(5, "good", "test.other");
    fails("update_damaged", 4);
    web.clear();
    fails("update_network", 4);
    o.feed_url.clear();
    assert(update::Look(o, &r) == update::Found::Off && install().kind == steps::StepEnd::Kind::Done && build() == 4);

    for (const char* bad : {"", "[]", "{\"format\":1}", "{\"format\":1,\"bundle_id\":\"a\",\"version\":\"1\",\"build\":2,\"zip\":\"../x\",\"size\":3,\"sha256\":\"00\"}"}) assert(!update::ParseRelease(bad, &r));
    fs::remove_all(t);
    std::puts("app_update: ok");
}
