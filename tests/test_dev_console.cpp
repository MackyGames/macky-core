// Non-UI parts of the dev console: metrics aggregation, hang detection, ring log, fd tee, frame
// pacing and its lock-free ring, counters, the pending-function parser and the log filter.
#include "macky/dev_console.hpp"
#include "macky/dev_console_x64.hpp"
#include "macky/locale.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/win32_system.hpp"

#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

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
    s.has_pc = true;
    s.last_pc = 0x6fc375;
    s.arch = Arch::kX86;
    s.rss_bytes = 512ull * 1024 * 1024;
    macky::locale::LoadTables({std::string(MACKY_CORE_SOURCE_DIR) + "/locale"}, "es", "en");
    std::string t = FormatSnapshot(s);
    CHECK(t.find("Posiblemente colgado (sin avance hace 7 s)") != std::string::npos);
    CHECK(t.find("Estado:") == 0);  // labels padded to the same column
    CHECK(t.find("Último EIP:") != std::string::npos);
    CHECK(t.find("0x006fc375") != std::string::npos);
    CHECK(t.find("512 MiB") != std::string::npos);
    macky::locale::LoadTables({std::string(MACKY_CORE_SOURCE_DIR) + "/locale"}, "en", "en");
    t = FormatSnapshot(s);
    CHECK(t.find("Possibly hung (no progress for 7 s)") != std::string::npos);
    CHECK(t.find("State:       ") == 0);  // "Frame time:" is the longest label (11)
    CHECK(t.find("no frames presented yet") != std::string::npos);
    CHECK(t.find("512 MiB") != std::string::npos);
    // State and frame time come first: they are what a developer checks before anything else.
    CHECK(t.find("Frame time:") < t.find("FPS:") && t.find("FPS:") < t.find("RAM (RSS):"));
    // x64: RIP with 16 digits, frame rows, frozen row only when there is one, draws unknown as "-".
    s.arch = Arch::kX64;
    s.last_pc = 0x140001234ull;
    s.guest_threads = 3;
    s.draws_last_frame = kDrawsUnknown;
    s.frame.frames = 120;
    s.frame.avg_ms = 17.04;
    s.frame.p99_ms = 33.3;
    s.frame.max_ms = 812.0;
    s.frame.budget_ms = 1000.0 / 60.0;
    s.frame.late = 2;
    s.frame.worst_hitch_ms = 16.6;
    s.frame.hitch_ms_per_s = 13.2;
    s.frame.frozen = 1;
    t = FormatSnapshot(s);
    CHECK(t.find("Last RIP:") != std::string::npos && t.find("0x0000000140001234") != std::string::npos);
    CHECK(t.find("Guest threads:  3") != std::string::npos);  // the longest label now
    CHECK(t.find("avg 17.0 ms · p99 33.3 ms · max 812.0 ms") != std::string::npos);
    CHECK(t.find("2 of 120 over 16.7 ms · worst +16.6 ms · 13 ms/s") != std::string::npos);
    CHECK(t.find("Frozen frames:  1 over 700 ms") != std::string::npos);
    CHECK(t.find("(draws/frame -,") != std::string::npos);
    s.frame.frozen = 0;
    CHECK(FormatSnapshot(s).find("Frozen") == std::string::npos);
    CHECK(ParseFlag("1") && ParseFlag("true") && !ParseFlag("0") && !ParseFlag(""));
    CHECK(ProcessRssBytes() > 0);
}

std::vector<uint64_t> Stamps60(size_t n, uint64_t t0 = 1'000'000'000ull) {
    std::vector<uint64_t> v;
    for (size_t i = 0; i < n; ++i) v.push_back(t0 + i * 16'666'667ull);
    return v;
}

void TestFrameStats() {
    // Steady 60 Hz against a 60 Hz budget: nothing late (vsync jitter below the tolerance either).
    std::vector<uint64_t> v = Stamps60(61);
    v[30] += 300'000;  // 0.3 ms of jitter
    FrameStats st = ComputeFrameStats(v, 0.0);
    CHECK(st.frames == 60 && st.late == 0 && st.frozen == 0);
    CHECK(std::fabs(st.budget_ms - 16.667) < 0.01);  // 0 = 60 Hz
    CHECK(std::fabs(st.avg_ms - 16.667) < 0.01);
    // 1 ms over the budget is a lost frame (Android: overrunning by 1 ms drops the frame).
    v = Stamps60(61);
    for (size_t i = 41; i < v.size(); ++i) v[i] += 1'000'000;
    st = ComputeFrameStats(v, 1000.0 / 60.0);
    CHECK(st.late == 1 && std::fabs(st.worst_hitch_ms - 1.0) < 0.01);
    // A missed vsync (33.3 ms) is a hitch of one budget; hitch = real - budget, summed per second.
    v = Stamps60(61);
    for (size_t i = 21; i < v.size(); ++i) v[i] += 16'666'667;
    st = ComputeFrameStats(v, 1000.0 / 60.0);
    CHECK(st.late == 1 && std::fabs(st.worst_hitch_ms - 16.667) < 0.01 && std::fabs(st.total_hitch_ms - 16.667) < 0.01);
    CHECK(std::fabs(st.max_ms - 33.333) < 0.01);
    CHECK(std::fabs(st.hitch_ms_per_s - 16.667 / 1.01667) < 0.05);  // 61 frames' worth of time
    // p99 nearest rank: 100 intervals, the single slow one is the 100th, so p99 is a normal frame.
    v = Stamps60(101);
    for (size_t i = 51; i < v.size(); ++i) v[i] += 20'000'000;
    st = ComputeFrameStats(v, 1000.0 / 60.0, 10.0);
    CHECK(st.frames == 100 && std::fabs(st.p99_ms - 16.667) < 0.01 && std::fabs(st.max_ms - 36.667) < 0.01);
    // A 120 Hz budget turns every 60 Hz frame into a hitch: why the panel lets the budget be pinned.
    st = ComputeFrameStats(Stamps60(61), 1000.0 / 120.0);
    CHECK(st.late == 60);
    // Frozen (> 700 ms): counted apart, out of late and the hitch sums, still in max / avg.
    v = Stamps60(31);
    for (size_t i = 16; i < v.size(); ++i) v[i] += 900'000'000;
    st = ComputeFrameStats(v, 1000.0 / 60.0, 5.0);
    CHECK(st.frozen == 1 && st.late == 0 && st.total_hitch_ms == 0.0 && st.max_ms > 900.0);
    // Window: only the last window_s seconds before the newest stamp count.
    v = Stamps60(600);  // 10 s
    st = ComputeFrameStats(v, 0.0, 2.0);
    CHECK(st.frames >= 119 && st.frames <= 121);
    // A stamp out of order (clock step / torn read) never becomes a negative or absurd interval.
    v = Stamps60(10);
    v[5] = v[4] - 1;
    st = ComputeFrameStats(v, 0.0);
    CHECK(st.max_ms < 40.0 && st.avg_ms > 0.0);
    CHECK(ComputeFrameStats({}, 0.0).frames == 0 && ComputeFrameStats({5}, 0.0).frames == 0);
}

void TestFrameRing() {
    using namespace detail;
    // Wrapped ring, no concurrent writer: the oldest slot (the next to be written) is left out.
    auto* m = new FrameMetrics;
    for (uint64_t i = 0; i < kFrameRing * 2 + 7; ++i) RecordFrame(*m, i, 1000 + i * 10);
    std::vector<uint64_t> out = RecentFrameStamps(*m);
    CHECK(out.size() == kFrameRing - 1);
    CHECK(out.back() == 1000 + (kFrameRing * 2 + 6) * 10);
    for (size_t i = 1; i < out.size(); ++i) CHECK(out[i] - out[i - 1] == 10);
    CHECK(m->last_draws.load() == kFrameRing * 2 + 6);
    // Short ring: everything.
    auto* s = new FrameMetrics;
    for (uint64_t i = 0; i < 5; ++i) RecordFrame(*s, 0, 100 + i);
    CHECK((RecentFrameStamps(*s) == std::vector<uint64_t>{100, 101, 102, 103, 104}));
    // Concurrent writer as fast as it can go (many laps per read): every read must be one run of
    // consecutive frames. Frame n's stamp is n * 7 + 1, so a slot from another lap breaks the step.
    auto* c = new FrameMetrics;
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (uint64_t n = 0; !stop.load(std::memory_order_relaxed); ++n) RecordFrame(*c, 0, n * 7 + 1);
    });
    size_t reads = 0, nonempty = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        const std::vector<uint64_t> r = RecentFrameStamps(*c);
        ++reads;
        if (!r.empty()) ++nonempty;
        for (size_t i = 1; i < r.size(); ++i)
            if (r[i] != r[i - 1] + 7) {
                std::fprintf(stderr, "lap mix at %zu: %llu then %llu\n", i, (unsigned long long)r[i - 1],
                             (unsigned long long)r[i]);
                CHECK(false);
            }
    }
    stop = true;
    writer.join();
    CHECK(reads > 100 && nonempty > 0);
    delete m;
    delete s;
    delete c;
}

void TestCounters() {
    // Off: nothing is created and publishing is a no-op.
    CHECK(!CountersEnabled());
    PublishCounter("gpu.mem.used_mib", 1.0);
    std::chrono::steady_clock::time_point last{};
    CHECK(!CountersDue(last) && last.time_since_epoch().count() == 0);   // off: not due, nothing stored
    PublishGpuMemory(1 << 20, 1 << 20, 1 << 20);
    {
        detail::CounterTable on;
        detail::g_counters.store(&on, std::memory_order_release);
        CHECK(CountersDue(last));    // first call is due
        CHECK(!CountersDue(last));   // under a second later: not due
        PublishGpuMemory(5ull << 20, 7ull << 20, 9ull << 20);
        std::vector<CounterValue> g = on.Snapshot();
        CHECK(g.size() == 3 && g[0].name == "gpu.mem.budget_mib" && g[0].value == 7 && g[1].name == "gpu.mem.dedicated_mib" &&
              g[1].value == 9 && g[2].name == "gpu.mem.used_mib" && g[2].value == 5);
        detail::g_counters.store(nullptr, std::memory_order_release);
    }
    detail::CounterTable t;
    t.Set("gpu.mem.used_mib", 512);
    t.Set("gpu.mem.budget_mib", 9000);
    t.Set("pipeline.cache.hits", 10);
    t.Set("gpu.mem.used_mib", 600);  // replaces
    // Same buffer, different text: two counters (the name is compared, not the pointer).
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s", "cpu.exceptions");
    t.Set(buf, 3);
    std::snprintf(buf, sizeof(buf), "%s", "cpu.other");
    t.Set(buf, 4);
    t.Set("", 1);
    t.Set(nullptr, 1);
    std::vector<CounterValue> v = t.Snapshot();
    CHECK(v.size() == 5);
    CHECK(v[0].name == "cpu.exceptions" && v[0].value == 3 && v[1].name == "cpu.other" && v[1].value == 4);
    CHECK(v[3].name == "gpu.mem.used_mib" && v[3].value == 600);
    const std::string f = FormatCounters(v);
    CHECK(f.find("cpu\n  exceptions  3\n  other       4\ngpu.mem\n  budget_mib  9000\n  used_mib    600") == 0);
    CHECK(f.find("pipeline.cache\n  hits        10") != std::string::npos);
    CHECK(FormatCounters({}).empty());
    CHECK(FormatCounters({{"x", 1.5}}) == "x  1.50");
    // Full table: extra names are dropped and counted; known names keep updating.
    detail::CounterTable full;
    for (int i = 0; i < 70; ++i) {
        std::snprintf(buf, sizeof(buf), "c.n%02d", i);
        full.Set(buf, i);
    }
    CHECK(full.Snapshot().size() == detail::CounterTable::kMaxCounters && full.Dropped() == 6);
    full.Set("c.n00", 99);
    CHECK(full.Snapshot()[0].value == 99);
}

void TestPending() {
    std::string k;
    // "pending (once):" (d3d12_device.cpp)
    CHECK(ParsePendingLine("[d3d12] pending (once): CreateSampler: minimum/maximum reduction filters not implemented (plain filtering)", &k));
    CHECK(k == "[d3d12] CreateSampler: minimum/maximum reduction filters not implemented (plain filtering)");
    // "pending:" with the HRESULT cut (x64_d3d12_bridge.cpp)
    CHECK(ParsePendingLine("[x64 d3d12] pending: ID3D12Device::CreateQueryHeap -> 0x80004001", &k));
    CHECK(k == "[x64 d3d12] ID3D12Device::CreateQueryHeap");
    // "[x64 user32] pending" (x64_shims_user32_windows.cpp LogOnce): a short code is kept apart.
    CHECK(ParsePendingLine("[x64 user32] pending: SystemParametersInfoW action 0x2001", &k));
    CHECK(k == "[x64 user32] SystemParametersInfoW action 0x2001");
    CHECK(ParsePendingLine("[x64 user32] pending: LoadIconW from module resources", &k) &&
          k == "[x64 user32] LoadIconW from module resources");
    // "[dxil] pending:" with a variable byte count (dxil_translator.cpp)
    CHECK(ParsePendingLine("[dxil] pending: hull shader (5312 bytes) not translated: no HS", &k) &&
          k == "[dxil] hull shader (# bytes) not translated: no HS");
    // "Foo(0x1c): pending," (x86_dinput8.cpp): the function, not its handle.
    CHECK(ParsePendingLine("[dinput8] SetEventNotification(0x1c): pending, the event is never signalled", &k) &&
          k == "[dinput8] SetEventNotification");
    // "[registro] missing" (win32_registry.cpp)
    CHECK(ParsePendingLine("[registro] missing key HKLM\\SOFTWARE\\Microsoft\\DirectX", &k) &&
          k == "[registro] missing key HKLM\\SOFTWARE\\Microsoft\\DirectX");
    // The Spanish forms of older builds still parse the same way.
    CHECK(ParsePendingLine("[d3d12] pendiente (una vez): X", &k) && k == "[d3d12] X");
    CHECK(ParsePendingLine("[x64 d3d12] pendiente: Y -> 0x80004001", &k) && k == "[x64 d3d12] Y");
    CHECK(ParsePendingLine("[dinput8] Foo(0x1c): pendiente, x", &k) && k == "[dinput8] Foo");
    CHECK(ParsePendingLine("[registro] falta clave HKLM\\X", &k) && k == "[registro] falta clave HKLM\\X");
    CHECK(!ParsePendingLine("[x64 d3d12] pendientes: 40 calls to 3 pending entries", &k));
    // Absences a clean Windows also has (Win32Registry::ExpectAbsent) are not pending.
    CHECK(!ParsePendingLine("[registro] absent as on Windows: value HKLM\\SOFTWARE\\Microsoft\\Direct3D [D3DXDoNotMute]", &k));
    // UnsupportedImport (x64: X64StopReasonName + result.error), any framing; x86 wrapped imports.
    CHECK(ParsePendingLine("stop UnsupportedImport: unsupported import KERNEL32.dll!GetNumaNodeProcessorMaskEx (KERNEL32.dll!GetNumaNodeProcessorMaskEx)", &k) &&
          k == "UnsupportedImport KERNEL32.dll!GetNumaNodeProcessorMaskEx");
    CHECK(ParsePendingLine("[x64_hybrid] AoMRT_s.exe: stop=UnsupportedImport steps=81234567 rip=0x7ffe0000a010 (x) unsupported import USER32.dll!Foo", &k) &&
          k == "UnsupportedImport USER32.dll!Foo");
    CHECK(ParsePendingLine("[x86] Unsupported wrapped import: WINMM.dll!timeGetDevCaps", &k) &&
          k == "UnsupportedImport WINMM.dll!timeGetDevCaps");
    CHECK(ParsePendingLine("stop=UnsupportedImport", &k) && k == "stop=UnsupportedImport");
    // "not implemented" / "no implementado": addresses normalised.
    CHECK(ParsePendingLine("[x64] syscall 0x1c (NtQuerySystemInformationEx) not implemented, at 0x7ffe0001234", &k) &&
          k == "[x64] syscall 0x1c (NtQuerySystemInformationEx) not implemented");
    CHECK(ParsePendingLine("[dinput8] DirectInput8Create: IID_IDirectInput8W no implementado", &k));
    // Not pending: summaries, plain lines.
    CHECK(!ParsePendingLine("[x64 d3d12] pending summary: 40 calls to 3 pending entries (top: CreateSampler: x not implemented x 3)", &k));
    CHECK(!ParsePendingLine("[gpu] Apple M4 Max: recommendedMaxWorkingSetSize 98304 MiB", &k));
    CHECK(!ParsePendingLine("[x64 d3d12] pending: ", &k));
    // Normalisation: addresses and long numbers vary per call; identifiers and short codes do not.
    CHECK(NormalizePendingText("Foo at 0x7ffe00012345 (0x30) x64 D3D12 step 81234 of 9") ==
          "Foo at 0x\xE2\x80\xA6 (0x30) x64 D3D12 step # of 9");
    // Deduplicated, counted, most frequent first; ties keep first appearance.
    PendingList list;
    CHECK(list.Feed("[x64 d3d12] pending: A -> 0x80004001"));
    CHECK(list.Feed("[x64 d3d12] pending: B -> 0x80004001"));
    CHECK(list.Feed("[x64 d3d12] pending: B -> 0x80070057"));
    CHECK(list.Feed("[x64] syscall 0x1c (NtX) not implemented, at 0x140001000"));
    CHECK(list.Feed("[x64] syscall 0x1c (NtX) not implemented, at 0x140002000"));
    CHECK(list.Feed("[x64] syscall 0x1c (NtX) not implemented, at 0x140003000"));
    CHECK(!list.Feed("hello"));
    const std::vector<PendingEntry> sorted = list.Sorted();
    CHECK(sorted.size() == 3 && list.Unique() == 3 && list.Total() == 6);
    CHECK(sorted[0].count == 3 && sorted[0].text == "[x64] syscall 0x1c (NtX) not implemented");
    CHECK(sorted[1].count == 2 && sorted[1].text == "[x64 d3d12] B");
    CHECK(sorted[2].text == "[x64 d3d12] A");
    CHECK(list.FormatForCopy() == "3\t[x64] syscall 0x1c (NtX) not implemented\n2\t[x64 d3d12] B\n1\t[x64 d3d12] A\n");
    // LogRing keeps counting lines it already evicted.
    LogRing ring(1);
    const std::string in = "[d3d12] pending (once): X\nnothing\n[d3d12] pending (once): X\n";
    ring.Append(in.data(), in.size());
    CHECK(ring.Pending().size() == 1 && ring.Pending()[0].count == 2);
    CHECK(ring.PendingForCopy() == "2\t[d3d12] X\n");
}

void TestLogFilter() {
    CHECK(LineMatchesFilter("[gpu] Pipeline OK", "", false));
    CHECK(LineMatchesFilter("[gpu] Pipeline OK", "pipeline", false));  // case-insensitive
    CHECK(!LineMatchesFilter("[gpu] Pipeline OK", "dxil", false));
    CHECK(!LineMatchesFilter("[gpu] Pipeline OK", "", true));
    CHECK(LineMatchesFilter("[gpu] GetPipeline failed: x", "", true));
    CHECK(LineMatchesFilter("[x64 user32] pending: X", "user32", true));
    CHECK(!LineMatchesFilter("[x64 user32] pending: X", "d3d12", true));
    CHECK(IsPendingOrError("FATAL: something") && IsPendingOrError("Excepción no manejada") && !IsPendingOrError("ready"));
}

void TestX64Probe() {
    X64LiveState st;
    st.running = true;
    st.steps = 42;
    st.rip = 0x140001000;
    st.guest_threads = 4;
    ProbeSample p = ProbeFromX64State(st);
    CHECK(p.active && p.steps == 42 && p.has_pc && p.last_pc == 0x140001000 && p.arch == Arch::kX64 &&
          p.guest_threads == 4 && p.native_calls == 0);
    st.rip = 0;
    CHECK(!ProbeFromX64State(st).has_pc);
    // The aggregator carries the probe through to the snapshot.
    Aggregator a;
    Sample s;
    s.probe = ProbeFromX64State(X64LiveState{true, 1, 0x7ff600001000ull, 2});
    a.Feed(s);
    CHECK(a.Latest().arch == Arch::kX64 && a.Latest().last_pc == 0x7ff600001000ull && a.Latest().guest_threads == 2);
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


// Accumulated time counters: off reads no clock and adds nothing; on accumulates; nested timers of the same
// kind count once; a real site (the VFS ReadFile) reports file.read.mib; the publisher names them.
uint64_t TimeNs(Timer k) { return detail::g_time[static_cast<size_t>(k)].ns.load(); }
uint64_t TimeBytes(Timer k) { return detail::g_time[static_cast<size_t>(k)].bytes.load(); }
double CounterValueOf(const detail::CounterTable& t, const char* name) {
    for (const CounterValue& v : t.Snapshot()) if (v.name == name) return v.value;
    return -1.0;
}

void TestTimeCounters() {
    using std::chrono::milliseconds;
    CHECK(!CountersEnabled());
    {   // Off: inactive (no clock read, no thread_local touched), nothing accumulates, bytes ignored.
        const uint64_t ns0 = TimeNs(Timer::kFileMap), b0 = TimeBytes(Timer::kFileMap);
        {
            ScopedTimer t(Timer::kFileMap, 1 << 20);
            CHECK(!t.Active());
            std::this_thread::sleep_for(milliseconds(3));
            t.AddBytes(5);
        }
        AddTime(Timer::kFileMap, 123456789);
        CHECK(TimeNs(Timer::kFileMap) == ns0 && TimeBytes(Timer::kFileMap) == b0);
    }
    detail::CounterTable on;
    detail::g_counters.store(&on, std::memory_order_release);
    {   // On: time and bytes accumulate.
        const uint64_t ns0 = TimeNs(Timer::kUploadTexture);
        {
            ScopedTimer t(Timer::kUploadTexture);
            CHECK(t.Active());
            std::this_thread::sleep_for(milliseconds(5));
        }
        CHECK(TimeNs(Timer::kUploadTexture) - ns0 >= 4'000'000);
        const uint64_t a0 = TimeNs(Timer::kPipelineCompileAsync);
        AddTime(Timer::kPipelineCompileAsync, 7'000'000);
        CHECK(TimeNs(Timer::kPipelineCompileAsync) - a0 == 7'000'000);
    }
    {   // Nested, same kind: the inner one adds no time (one outer span), the bytes of both add up.
        const uint64_t ns0 = TimeNs(Timer::kFileRead), b0 = TimeBytes(Timer::kFileRead);
        {
            ScopedTimer outer(Timer::kFileRead);
            std::this_thread::sleep_for(milliseconds(5));
            {
                ScopedTimer inner(Timer::kFileRead, 100);
                std::this_thread::sleep_for(milliseconds(5));
            }
        }
        const uint64_t dt = TimeNs(Timer::kFileRead) - ns0;
        CHECK(dt >= 9'000'000 && dt < 40'000'000);     // ~10 ms once; counted twice it would be ~15 ms+
        CHECK(TimeBytes(Timer::kFileRead) - b0 == 100);
        // The depth went back to zero: a later timer of the kind counts again.
        const uint64_t n1 = TimeNs(Timer::kFileRead);
        { ScopedTimer t(Timer::kFileRead); std::this_thread::sleep_for(milliseconds(2)); }
        CHECK(TimeNs(Timer::kFileRead) > n1);
    }
    {   // A real site: the VFS ReadFile with the console on reports file.read.mib and file.read.ms.
        const std::filesystem::path root = std::filesystem::temp_directory_path() / ("macky_dc_time_" + std::to_string(getpid()));
        std::filesystem::create_directories(root);
        {
            std::ofstream out(root / "datos.bin", std::ios::binary);
            const std::string block(1 << 20, 'x');
            out.write(block.data(), static_cast<std::streamsize>(block.size()));
            out.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
        macky::Win32Vfs::Instance().SetGameRoot(root.string());
        macky::HANDLE h = macky::CreateFileA("C:\\datos.bin", macky::GENERIC_READ, macky::FILE_SHARE_READ, nullptr,
                                             macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != macky::INVALID_HANDLE_VALUE);
        std::vector<char> buf(2 << 20);
        macky::DWORD got = 0;
        const uint64_t b0 = TimeBytes(Timer::kFileRead);
        CHECK(macky::ReadFile(h, buf.data(), static_cast<macky::DWORD>(buf.size()), &got, nullptr) == macky::WIN32_TRUE);
        CHECK(got == (2u << 20));
        CHECK(TimeBytes(Timer::kFileRead) - b0 == (2u << 20));
        macky::CloseHandle(h);
        std::filesystem::remove_all(root);
        PublishTimeCounters();
        CHECK(CounterValueOf(on, "file.read.mib") >= 2.0);
        CHECK(CounterValueOf(on, "file.read.ms") > 0.0);
    }
    {   // Publisher: compile.ms is sync + wait, wait.ms the wait alone; every name is there.
        const double c0 = [&] { PublishTimeCounters(); return CounterValueOf(on, "pipeline.compile.ms"); }();
        const double w0 = CounterValueOf(on, "pipeline.compile.wait.ms");
        AddTime(Timer::kPipelineCompileSync, 3'000'000);
        AddTime(Timer::kPipelineCompileWait, 2'000'000);
        PublishTimeCounters();
        CHECK(std::fabs(CounterValueOf(on, "pipeline.compile.ms") - c0 - 5.0) < 1e-6);
        CHECK(std::fabs(CounterValueOf(on, "pipeline.compile.wait.ms") - w0 - 2.0) < 1e-6);
        for (const char* n : {"file.map.ms", "file.map.mib", "pipeline.compile.async.ms", "upload.texture.ms"})
            CHECK(CounterValueOf(on, n) >= 0.0);
    }
    detail::g_counters.store(nullptr, std::memory_order_release);
    PublishTimeCounters();   // off again: harmless
}

}  // namespace

int main() {
    TestRates();
    TestHangDetection();
    TestRingBuffer();
    TestFormat();
    TestTee();
    TestFrameStats();
    TestFrameRing();
    TestCounters();
    TestTimeCounters();
    TestPending();
    TestLogFilter();
    TestX64Probe();
    CHECK(!IsInstalled());
    unsetenv("MACKY_DEV_CONSOLE");
    CHECK(!Install(Options{}) && !IsInstalled());  // no flag: nothing is created
    PublishFrame(10);                            // off: harmless
    PublishFrame();
    CHECK(!CountersEnabled());
    std::cout << "[test_dev_console] All tests passed.\n";
    return 0;
}
