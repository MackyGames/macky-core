// Non-UI parts of the dev console: metrics aggregation, hang detection, ring log, fd tee.
#include "macky/dev_console.hpp"
#include "macky/locale.hpp"

#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

using namespace macky::devconsole;

namespace {

Sample Make(double t, bool active, uint64_t steps, uint64_t frames, uint64_t native = 0) {
    Sample s;
    s.t = t;
    s.probe.active = active;
    s.probe.steps = steps;
    s.probe.native_calls = native;
    s.frames = frames;
    return s;
}

void TestRates() {
    Aggregator a(5.0, 2.0);
    a.Feed(Make(0.0, true, 0, 0));
    a.Feed(Make(1.0, true, 2000000, 60, 500));
    const Snapshot& s = a.Latest();
    CHECK(s.state == RunState::kRunning);
    CHECK(std::fabs(s.steps_per_sec - 2000000.0) < 1.0);
    CHECK(std::fabs(s.fps - 60.0) < 0.01);
    CHECK(s.native_active && std::fabs(s.native_calls_per_sec - 500.0) < 0.01);
    // The window slides: after 10 s at half the speed the old burst no longer counts.
    for (int i = 2; i <= 10; ++i) a.Feed(Make(i, true, 2000000ull + 1000000ull * (i - 1), 60 + 30 * (i - 1), 500));
    CHECK(std::fabs(a.Latest().steps_per_sec - 1000000.0) < 1.0);
    CHECK(std::fabs(a.Latest().fps - 30.0) < 0.01);
    CHECK(!a.Latest().native_active);  // native_calls stopped growing
}

void TestHangDetection() {
    Aggregator a(5.0);
    a.Feed(Make(0.0, true, 100, 1));
    a.Feed(Make(3.0, true, 100, 1));
    CHECK(a.Latest().state == RunState::kRunning);  // 3 s without progress < 5 s
    a.Feed(Make(5.5, true, 100, 1));
    CHECK(a.Latest().state == RunState::kPossiblyHung);
    CHECK(a.Latest().seconds_without_progress >= 5.4);
    a.Feed(Make(6.0, true, 101, 1));  // one step is progress
    CHECK(a.Latest().state == RunState::kRunning);
    // Frames alone count as progress (everything running natively keeps presenting).
    a.Feed(Make(12.0, true, 101, 2));
    CHECK(a.Latest().state == RunState::kRunning);
    // An emulator that ended is stopped, not hung, however long ago it moved.
    a.Feed(Make(30.0, false, 101, 2));
    CHECK(a.Latest().state == RunState::kStopped);
    CHECK(a.Latest().steps_per_sec == 0.0);
    // And a restart starts the hang clock again from its first sample.
    a.Feed(Make(40.0, true, 0, 2));
    CHECK(a.Latest().state == RunState::kRunning);
}

void TestRingBuffer() {
    LogRing r(3);
    r.Append("uno\ndos\r\nt", 10);
    CHECK((r.Lines() == std::vector<std::string>{"uno", "dos", "t"}));  // partial line shown
    r.Append("res\ncuatro\ncinco\n", 17);
    CHECK((r.Lines() == std::vector<std::string>{"tres", "cuatro", "cinco"}));  // capacity 3, oldest evicted
    CHECK(r.TotalLines() == 5);
    uint64_t total = 0;
    auto fresh = r.LinesSince(3, &total);
    CHECK(total == 5 && (fresh == std::vector<std::string>{"cuatro", "cinco"}));
    fresh = r.LinesSince(0, &total);  // asked for 5 but only 3 are still there
    CHECK(fresh.size() == 3 && fresh.front() == "tres");
    CHECK(r.LinesSince(5, &total).empty());
    r.Append("x", 1);
    CHECK(r.TotalLines() == 5 && r.Lines().back() == "x");
}

void TestFormat() {
    Snapshot s;
    s.state = RunState::kPossiblyHung;
    s.seconds_without_progress = 7.0;
    s.has_eip = true;
    s.last_eip = 0x6fc375;
    s.rss_bytes = 512ull * 1024 * 1024;
    macky::locale::LoadTables({std::string(MACKY_CORE_SOURCE_DIR) + "/locale"}, "es", "en");
    std::string t = FormatSnapshot(s);
    CHECK(t.find("Posiblemente colgado (sin avance hace 7 s)") != std::string::npos);
    CHECK(t.find("Estado:") == 0);  // labels padded to the same column
    CHECK(t.find("Último EIP:") != std::string::npos);
    CHECK(t.find("0x006fc375") != std::string::npos);
    CHECK(t.find("512 MB") != std::string::npos);
    macky::locale::LoadTables({std::string(MACKY_CORE_SOURCE_DIR) + "/locale"}, "en", "en");
    t = FormatSnapshot(s);
    CHECK(t.find("Possibly hung (no progress for 7 s)") != std::string::npos);
    CHECK(t.find("State:      ") == 0);  // "RAM (RSS):" is the longest label (10)
    CHECK(ParseFlag("1") && ParseFlag("true") && !ParseFlag("0") && !ParseFlag(""));
    CHECK(ProcessRssBytes() > 0);
}

void TestTee() {
    // A pipe stands in for stdout: p[1] is the "fd", p[0] reads what was forwarded to its old target.
    int p[2];
    CHECK(pipe(p) == 0);
    LogRing ring(10);
    auto* tee = new LogTee;  // lives for the process, like in Install()
    CHECK(tee->Attach(p[1], &ring));
    const char msg[] = "hola\nmundo\n";
    CHECK(write(p[1], msg, sizeof(msg) - 1) == static_cast<ssize_t>(sizeof(msg) - 1));
    char buf[64]{};
    size_t got = 0;
    while (got < sizeof(msg) - 1) {
        const ssize_t n = read(p[0], buf + got, sizeof(buf) - got - 1);
        CHECK(n > 0);
        got += static_cast<size_t>(n);
    }
    CHECK(std::string(buf) == "hola\nmundo\n");  // still forwarded
    for (int i = 0; i < 200 && ring.TotalLines() < 2; ++i) usleep(10000);
    CHECK((ring.Lines() == std::vector<std::string>{"hola", "mundo"}));  // and captured
}

}  // namespace

int main() {
    TestRates();
    TestHangDetection();
    TestRingBuffer();
    TestFormat();
    TestTee();
    CHECK(!IsInstalled());
    unsetenv("MACKY_DEV_CONSOLE");
    CHECK(!Install(Options{}) && !IsInstalled());  // no flag: nothing is created
    PublishFrame(10);                            // off: harmless
    std::cout << "[test_dev_console] All tests passed.\n";
    return 0;
}
