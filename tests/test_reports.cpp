// Failure reports (macky/reports.hpp): nothing leaves without the player's yes, what leaves is clean, and the queue.
// With MACKY_REPORTS_URL (a local Worker) it also sends one for real: tests/e2e_reports.sh.
#include "macky/diag_export.hpp"
#include "macky/reports.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;
using namespace macky;
using shared_cache::SendResult;

static std::string Read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
}
static bool Has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

int main() {
    const std::string dir = (fs::temp_directory_path() / ("macky_reports_" + std::to_string(::getpid()))).string();
    fs::remove_all(dir), fs::create_directories(dir);
    std::ofstream(dir + "/game.log") <<
        "loading /Users/maria.perez/Library/x\nhello María Pérez, or Maria, from maria@example.com\nmariachi plays, analysis ok\n"
        "Mac-de-Maria.local at 192.168.1.20 and fe80::1c2b:3aff:fe4d:5e6f, router a4:83:e7:01:02:03\n"
        "open https://login.example.com/a?code=SECRET\nsteam 76561198012345678 [U:1:52079950]\n"
        "tmp /private/var/folders/ab/c1d2e3/T/x\nlocal 127.0.0.1:8080, 12:34:56, macky::gpu::Device, Windows 10.0.19041.1\n"
        "[x64] access violation in thread 0x4 at 0x140001000: read 0x0\n[x64] access violation in thread 0x4 at 0x1400abcde: read 0x8\n";
    std::ofstream(dir + "/exe") << "abc";

    reports::Options o;
    o.game_id = "sims2-mac", o.app_version = "1.2.3 (beta)", o.exe_path = dir + "/exe", o.state_dir = dir + "/state";
    o.endpoint_url = "https://t.example";
    o.home_dir = "/Users/maria.perez", o.user_name = "maria.perez", o.names = {"Maria", "María Pérez", "Mac-de-Maria.local"};
    const reports::Failure crash{"crash", "play", "signal_11", dir + "/game.log", ""};

    int calls = 0;
    std::string body;
    SendResult answer = SendResult::Sent;
    const shared_cache::Sender sender = [&](const std::string& b, double) { ++calls; body = b; return answer; };
    const auto queued = [&] { int n = 0; std::error_code ec; for (const auto& e : fs::directory_iterator(dir + "/state/reports/queue", ec)) n += e.path().extension() == ".json"; return n; };
    std::FILE* sink = std::fopen("/dev/null", "w");
    steps::Writer out(sink);
    const auto fail = [&] { return reports::Command(out, o, {"failure", crash.kind, crash.where, crash.code, crash.log}, sender); };

    // Off by default, and off means nothing is even written down.
    assert(!reports::Enabled(o.state_dir) && fail() == 0 && calls == 0 && queued() == 0);

    // On: one report, clean.
    assert(reports::SetEnabled(o.state_dir, true) && reports::Enabled(o.state_dir));
    assert(fail() == 0 && calls == 1 && queued() == 0);
    for (const char* secret : {"maria.perez", "María", " Maria", "maria@", "192.168", "fe80", "a4:83", "SECRET", "7656119", "52079950", "c1d2e3", "/Users/", "Mac-de"})
        if (Has(body, secret)) { std::printf("not clean: %s\n%s\n", secret, body.c_str()); return 1; }
    for (const char* kept : {"mariachi plays, analysis ok", "127.0.0.1:8080, 12:34:56, macky::gpu::Device, Windows 10.0.19041.1", "\"code\":\"signal_11\"", "\"at\":\"1400abcde\"",
                             "\"app_version\":\"1.2.3beta\"", "\"exe_sha256\":\"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\""})
        if (!Has(body, kept)) { std::printf("missing: %s\n%s\n", kept, body.c_str()); return 1; }
    // The player can read what was sent.
    assert(Has(Read(reports::LastSent(o.state_dir)), "code: signal_11\n") && Has(Read(reports::LastSent(o.state_dir)), "mariachi"));

    // Without a network it waits, never more than a few, and goes out later. A refusal is not repeated.
    answer = SendResult::Retry;
    for (int i = 0; i < 8; ++i) fail();
    assert(queued() == static_cast<int>(reports::kMaxQueued));
    answer = SendResult::Sent, calls = 0;
    assert(reports::Command(out, o, {"send_reports"}, sender) == 0 && calls == static_cast<int>(reports::kMaxQueued) && queued() == 0);
    answer = SendResult::Drop, calls = 0;
    fail(), reports::Command(out, o, {"send_reports"}, sender);
    assert(calls == 1 && queued() == 0);

    // What is too old is forgotten without sending it.
    std::ofstream(dir + "/state/reports/queue/00000001700000000000.json") << "{}";
    calls = 0, reports::Flush(o, sender);
    assert(calls == 0 && queued() == 0);

    // A no takes back what was waiting, and the next yes is another Mac.
    const std::string before = Read(dir + "/state/reports/reports.cfg");
    answer = SendResult::Retry, fail();
    assert(queued() == 1 && reports::SetEnabled(o.state_dir, false) && queued() == 0 && !reports::Enabled(o.state_dir));
    calls = 0, fail(), reports::Command(out, o, {"send_reports"}, sender);
    assert(calls == 0 && reports::SetEnabled(o.state_dir, true) && Read(dir + "/state/reports/reports.cfg") != before);

    // A very long log keeps its end and fits.
    { std::ofstream big(dir + "/big.log"); for (int i = 0; i < 5000; ++i) big << std::string(900, 'x') << i << "\n"; }
    const std::string long_body = reports::Build(o, {"step", "translate", "build_failed", dir + "/big.log", ""}, std::string(32, 'a'));
    assert(long_body.size() <= reports::kMaxBodyBytes && Has(long_body, "x4999") && !Has(long_body, "x4000\\u") && Has(long_body, "\"at\":\"\""));
    // No log at all is fine: the player may have it off.
    assert(Has(reports::Build(o, {"crash", "play", "exit_3", "", ""}, std::string(32, 'a')), "\"log\":\"\""));
    // A step: its own log and its detail, clean too.
    fs::create_directories(dir + "/state/prepare");
    std::ofstream(dir + "/state/prepare/translate.log") << "clang said no\n";
    answer = SendResult::Sent;
    reports::Command(out, o, {"failure", "step", "translate", "build_failed", "", "in /Users/maria.perez/x"}, sender);
    assert(Has(body, "clang said no") && Has(body, "in ~/x") && Has(body, "\"kind\":\"step\""));
    // Without a Worker the game does not have this.
    o.endpoint_url.clear();
    assert(!reports::Queue(o, crash));

    if (const char* url = std::getenv("MACKY_REPORTS_URL")) {
        o.endpoint_url = url;
        assert(reports::Queue(o, crash));
        const auto r = reports::Flush(o, shared_cache::HttpSender(url, "/v1/report"));
        std::printf("local Worker: sent %u refused %u waiting %u\n", r.sent, r.refused, r.waiting);
        assert(r.sent == 1);
        assert(reports::SetEnabled(o.state_dir, false) && !reports::Queue(o, crash));
    }
    fs::remove_all(dir);
    std::fclose(sink);
    std::printf("reports: ok\n");
}
