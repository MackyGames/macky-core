// Dev console: floating AppKit panel (View > "Consola de desarrollo") with the live state of the
// emulator. Development only: it exists when MACKY_DEV_CONSOLE=1 is in the environment or the
// game's config file turned it on (Options::enabled_by_config). Otherwise Install() returns
// false, creates nothing (no menu item, no thread, no pipe) and the only cost left is one relaxed
// pointer load per published frame.
//
// Nothing in here knows about a particular game. The game passes a probe (what is the emulator
// doing right now) and the bridges publish frames; everything else is aggregated here.
//
// The non-UI parts (LogRing, Aggregator, LogTee, FormatSnapshot, frame statistics, counters, the
// pending-function parser) are plain C++ and unit tested.
//
// What the panel shows, besides the emulator state and the log:
//  * frame time (average, p99) and hitches: frames that arrived later than the budget (default =
//    display refresh, 60 Hz when unknown); the hitch duration is real frame time minus budget;
//  * counters that any bridge publishes by name (PublishCounter), grouped by prefix;
//  * a deduplicated list of "pending" functions found in the log, most frequent first.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace macky::devconsole {

// ---- Raw numbers the game's probe returns (read from another thread, so lock-free reads) ----
enum class Arch : uint8_t { kUnknown, kX86, kX64 };

struct ProbeSample {
    bool active = false;        // the emulation loop exists and has not ended
    uint64_t steps = 0;         // guest instructions executed so far (any monotonic progress counter)
    uint64_t last_pc = 0;       // last interpreted instruction address (EIP for x86, RIP for x64)
    bool has_pc = false;
    Arch arch = Arch::kUnknown; // decides the label (EIP / RIP) and the width of the address
    uint32_t guest_threads = 0; // live guest threads (0 = unknown or a single one)
    uint64_t native_calls = 0;  // calls into lifted ARM64 code so far (0 when there is no module)
};

// Frame pacing over a window (see ComputeFrameStats). Terms as in Apple's "Understanding hitches"
// and Android vitals (KB mobile/performance#frame-budgets-hitches-and-slow-frames):
//  * budget: the display's refresh interval; overrunning it even by 1 ms loses the whole frame;
//  * late frame: time > budget + jitter tolerance; its hitch = time - budget;
//  * frozen frame: time > 700 ms (loading, shader compile, a hang). Counted apart and left out of
//    `late` and the hitch sums, so one loading screen does not drown the pacing numbers; it still
//    counts in avg / p99 / max, which describe every frame.
constexpr double kFrozenFrameMs = 700.0;
constexpr double kFrameJitterMs = 0.5;  // vsync / timer jitter: below 1 ms, the smallest real miss

struct FrameStats {
    size_t frames = 0;           // intervals measured (presented frames minus one)
    double avg_ms = 0.0;
    double p99_ms = 0.0;         // 99th percentile of the frame time (nearest rank)
    double max_ms = 0.0;
    double budget_ms = 0.0;      // what "on time" means
    size_t late = 0;             // budget + tolerance < time <= kFrozenFrameMs
    size_t frozen = 0;           // time > kFrozenFrameMs
    double worst_hitch_ms = 0.0; // largest (time - budget) among the late ones
    double total_hitch_ms = 0.0; // sum of (time - budget) over the late ones
    double hitch_ms_per_s = 0.0; // total_hitch_ms / measured seconds (Apple's hitch rate: <= 10 good)
};

// Counter published by a bridge (PublishCounter).
struct CounterValue {
    std::string name;
    double value = 0.0;
};

enum class RunState { kStopped, kRunning, kPossiblyHung };

struct Snapshot {
    RunState state = RunState::kStopped;
    double seconds_without_progress = 0.0;
    double steps_per_sec = 0.0;
    double fps = 0.0;
    uint64_t draws_last_frame = 0;
    uint64_t frames_total = 0;
    uint64_t steps_total = 0;
    uint64_t rss_bytes = 0;
    bool has_pc = false;
    uint64_t last_pc = 0;
    Arch arch = Arch::kUnknown;
    uint32_t guest_threads = 0;
    FrameStats frame;
    std::vector<CounterValue> counters;  // sorted by name
    double native_calls_per_sec = 0.0;
    bool native_active = false;  // lifted ARM64 code was entered during the last window
};

// One sample of everything, taken by the UI timer (2-4 times per second).
struct Sample {
    double t = 0.0;  // seconds, any monotonic origin
    ProbeSample probe;
    uint64_t frames = 0;
    uint64_t last_frame_draws = 0;
    uint64_t rss_bytes = 0;
    std::vector<uint64_t> frame_stamps_ns;  // recent present timestamps, ascending (steady clock, ns)
    double frame_budget_ms = 0.0;           // 0 = 60 Hz
    std::vector<CounterValue> counters;
};

// Frame time statistics from present timestamps (ascending, ns). Only the last `window_s` seconds
// before the newest stamp count. budget_ms <= 0 means 60 Hz. A non-increasing pair (a clock step or
// a torn read) is skipped, never turned into a frame.
FrameStats ComputeFrameStats(const std::vector<uint64_t>& stamps_ns, double budget_ms, double window_s = 2.0,
                             double tolerance_ms = kFrameJitterMs);

// ---- Functions the emulation does not implement yet, found in the log ----
// The forms the sources print today (grep of src/, 2026-12):
//   "[d3d12] pending (once): X"                      d3d12_device.cpp
//   "[x64 d3d12] pending: X -> 0x80004001"           x64_d3d12_bridge.cpp (HRESULT cut)
//   "[x64 user32] pending: X"                        x64_shims_user32_windows.cpp
//   "[dxil] pending: vertex shader (123 bytes) not translated: why"   dxil_translator.cpp
//   "[dinput8] Foo(0x1c): pending, ..."              x86_dinput8.cpp (key = the function name)
//   "[registro] missing key|value X"                 win32_registry.cpp
//   "... UnsupportedImport ... unsupported import DLL!Func" (X64StopReasonName + result.error;
//      key = "UnsupportedImport DLL!Func"), "Unsupported wrapped import: X" (x86)
//   "... not implemented" / "no implementado"       d3d12_device.cpp, x64 syscalls, dinput8
// The Spanish forms older builds printed ("pendiente", "falta", "no implementado") are still read.
// The tag in brackets is kept (it says who is missing what) and the variable parts are normalised
// (NormalizePendingText), so the same gap reported at another address counts once. Returns true and
// the key when the line is one of them.
bool ParsePendingLine(const std::string& line, std::string* key);
// Addresses (hex of 5+ digits) become "0x…", decimal numbers of 2+ digits that stand alone become
// "#". Short hex (codes like 0x30, a single digit) are kept: they tell gaps apart.
std::string NormalizePendingText(const std::string& text);
// True for pending lines and for lines that look like errors (error, fail, fatal, exception...).
bool IsPendingOrError(const std::string& line);
// Log view filter: case-insensitive substring `text` (empty = everything) and, when
// pending_or_errors_only, only IsPendingOrError lines.
bool LineMatchesFilter(const std::string& line, const std::string& text, bool pending_or_errors_only);

struct PendingEntry {
    std::string text;
    uint64_t count = 0;
};

// Unique pending entries with their counts. Not thread safe (LogRing guards its own instance).
class PendingList {
public:
    explicit PendingList(size_t max_unique = 500) : max_unique_(max_unique) {}
    bool Feed(const std::string& line);  // true when the line was a pending one
    // Most frequent first; ties keep the order of first appearance.
    std::vector<PendingEntry> Sorted() const;
    // "count<TAB>text" per line, ready to paste in a ticket.
    std::string FormatForCopy() const;
    size_t Unique() const { return entries_.size(); }
    uint64_t Total() const { return total_; }

private:
    size_t max_unique_;
    std::vector<PendingEntry> entries_;
    uint64_t total_ = 0;
};

// "gpu.mem" header, then "  used_mib  1234" per counter (grouped by the prefix before the last
// dot), groups one after another. Input sorted by name; returns "" for no counters.
std::string FormatCounters(const std::vector<CounterValue>& counters);

// Turns samples into rates and decides running / stopped / possibly hung. Not thread safe: one
// owner (the UI timer). "Hung" = the emulator is active but steps and frames have not moved for
// hang_after_s seconds.
class Aggregator {
public:
    explicit Aggregator(double hang_after_s = 5.0, double rate_window_s = 2.0)
        : hang_after_s_(hang_after_s), window_s_(rate_window_s) {}
    void Feed(const Sample& s);
    const Snapshot& Latest() const { return latest_; }

private:
    struct Point {
        double t;
        uint64_t steps, frames, native;
    };
    double hang_after_s_, window_s_;
    std::deque<Point> window_;
    bool have_progress_ = false;
    double last_progress_t_ = 0.0;
    uint64_t prev_steps_ = 0, prev_frames_ = 0;
    Snapshot latest_;
};

// Fixed-capacity ring of the last N log lines. Append() takes raw bytes as they come out of a
// pipe (any chunking, partial lines allowed); thread safe, written by the tee thread and read by
// the UI.
class LogRing {
public:
    explicit LogRing(size_t max_lines = 200);
    void Append(const char* data, size_t len);
    // Pending-function list built from every completed line, including those already evicted.
    std::vector<PendingEntry> Pending() const;
    std::string PendingForCopy() const;
    // Complete lines plus the pending partial one (if any), oldest first.
    std::vector<std::string> Lines() const;
    // Total lines ever completed: the UI appends only what is new since its last read.
    uint64_t TotalLines() const;
    // Lines completed after `since_total`, oldest first (those already evicted are skipped);
    // *new_total receives TotalLines() as of this call.
    std::vector<std::string> LinesSince(uint64_t since_total, uint64_t* new_total) const;

private:
    mutable std::mutex mu_;
    size_t cap_;
    std::deque<std::string> lines_;
    std::string partial_;
    uint64_t total_ = 0;
    PendingList pending_;
};

// Copies everything written to `fd` (stdout=1 / stderr=2) into a LogRing while still forwarding it
// to wherever fd pointed before (terminal, `> file`). Uses a pipe and one reader thread: the
// emulation thread only pays the kernel write it already paid.
class LogTee {
public:
    LogTee() = default;
    ~LogTee();
    LogTee(const LogTee&) = delete;
    LogTee& operator=(const LogTee&) = delete;
    bool Attach(int fd, LogRing* ring);  // false if the pipe could not be set up (fd untouched)

private:
    void Run();
    int orig_fd_ = -1, read_fd_ = -1;
    LogRing* ring_ = nullptr;
    std::thread th_;
};

// Human-readable text of a snapshot (the panel's status block).
std::string FormatSnapshot(const Snapshot& s);
const char* StateLabel(RunState s);

// Resident set size of this process in bytes (0 if unavailable).
uint64_t ProcessRssBytes();

// ---- Public API ----
struct Options {
    std::string app_name = "macky";
    bool enabled_by_config = false;     // the game's config file asked for it (launch.cfg: dev_console=1)
    double hang_after_s = 5.0;
    size_t log_lines = 200;
    bool capture_log = true;            // tee stdout/stderr into the panel
    double frame_budget_ms = 0.0;       // 0 = display refresh (60 Hz when unknown); see SetFrameBudgetMs
    std::function<ProbeSample()> probe; // called on the main thread by the refresh timer
};

// MACKY_DEV_CONSOLE=1 (also "true"/"on"/"yes").
bool EnvEnabled();
// Parses a config value ("1", "true", "on", "yes").
bool ParseFlag(const std::string& value);

// Call once on the main thread after the NSApplication exists (after SDL_Init(VIDEO) in SDL
// games). Returns true when the console is installed.
bool Install(const Options& options);
bool IsInstalled();

namespace detail {
constexpr size_t kFrameRing = 1024;  // ~4 s at 240 Hz: more than the 2 s window needs
struct FrameMetrics {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> last_draws{0};
    std::atomic<uint64_t> stamps[kFrameRing]{};  // present time of frame n at [n % kFrameRing], ns
};
extern std::atomic<FrameMetrics*> g_frame_metrics;  // null while the console is off

inline uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
// One writer (the presenting thread); readers never block it.
//  * frames.store(n + 1, release) after the stamp: a reader that sees count n sees stamps < n.
//  * stamp store is release too: frames == n (the previous call) happens-before stamp n, so a reader
//    that loads (acquire) the new stamp of slot n % ring and then reloads the count sees >= n, and
//    RecentFrameStamps drops that slot as overwritten. Without it a lap-mixed slot could pass as
//    valid and yield a negative or ~4 s interval. On ARM64 both are a plain STLR, no barrier.
inline void RecordFrame(FrameMetrics& m, uint64_t draws_in_frame, uint64_t now_ns) {
    const uint64_t n = m.frames.load(std::memory_order_relaxed);
    m.stamps[n % kFrameRing].store(now_ns, std::memory_order_release);
    m.last_draws.store(draws_in_frame, std::memory_order_relaxed);
    m.frames.store(n + 1, std::memory_order_release);
}
// Most recent stamps that are certainly from the current lap, ascending (reader side; allocates,
// UI thread only). Copies the slots, rereads the count and drops every slot the writer may have
// reused meanwhile, including the one it is writing now.
std::vector<uint64_t> RecentFrameStamps(const FrameMetrics& m);

// Named counters: a small fixed table, no locks on update of a known name (a strcmp scan of at most
// 64 short names: counters are published at low frequency, never per draw). A new name takes a slot
// under a mutex (first publish only). 64 names of up to 47 bytes; longer names are cut, extra names
// are dropped and counted.
class CounterTable {
public:
    static constexpr size_t kMaxCounters = 64;
    static constexpr size_t kMaxName = 48;  // including the NUL
    void Set(const char* name, double value);
    std::vector<CounterValue> Snapshot() const;  // sorted by name
    size_t Dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    struct Slot {
        char name[kMaxName]{};  // immutable once `used_` covers the slot
        std::atomic<double> value{0.0};
    };
    Slot slots_[kMaxCounters];
    std::atomic<size_t> used_{0};
    std::atomic<size_t> dropped_{0};
    std::mutex claim_mu_;
};
// inline: header only, so a unit compiled alone (win32_vfs.cpp in tests that build it by hand) links without dev_console.cpp
inline std::atomic<CounterTable*> g_counters{nullptr};  // null while the console is off
}  // namespace detail

// Called by the graphics bridge once per presented frame, from the presenting thread (one thread).
// Off: one relaxed load and a branch. On: the same plus a clock read and three atomic stores.
// Callers today: x86_d3d9_bridge (EndScene/Present) and DxgiSwapChain::Present (D3D12/DXGI).
constexpr uint64_t kDrawsUnknown = ~0ull;  // the presenter does not count draws (shown as "-")
inline void PublishFrame(uint64_t draws_in_frame = kDrawsUnknown) {
    detail::FrameMetrics* m = detail::g_frame_metrics.load(std::memory_order_relaxed);
    if (m) detail::RecordFrame(*m, draws_in_frame, detail::NowNs());
}

// Publishes (replaces) the value of a named counter; the panel shows them grouped by the prefix
// before the last dot. Callable from any thread. Off: one relaxed load and a branch (no allocation,
// no write). `name` is copied on first use, so it need not outlive the call.
//
// Published today (all at most once per second, from the presenting thread; units in the name):
//   gpu.mem.used_mib            MTLDevice.currentAllocatedSize          DxgiSwapChain::Present
//   gpu.mem.budget_mib          QueryVideoMemoryInfo's LOCAL Budget     DxgiSwapChain::Present
//   gpu.mem.dedicated_mib       DedicatedVideoMemory DXGI reports       DxgiSwapChain::Present
//   pipeline.cache.hits         pipelines created from the MTL4Archive  DxgiSwapChain::Present
//   pipeline.cache.misses       pipelines compiled from scratch         DxgiSwapChain::Present
//   pipeline.compile.inflight   guarded Metal compiles running now      DxgiSwapChain::Present
//   cpu.exceptions              guest exceptions delivered + raised     x64_d3d12_bridge OnPresent
//   present.fullscreen          1 = window in native macOS full screen  MetalBackend::PresentRenderTargetToLayer
//   present.bars                1 = image kept its proportions, bars    MetalBackend::PresentRenderTargetToLayer
//   present.direct              1 Direct, 0 Composited, -1 unknown      MetalBackend::PresentRenderTargetToLayer
// The x86 D3D9 bridge (X86D3D9 Present) publishes the same gpu.mem.* and pipeline.cache.* /
// pipeline.compile.inflight names (values: see there) plus pipeline.msl.refusals (MSL translations
// skipped because an earlier run remembered a refusal).
// The x86 hybrid executor (ScheduleNext, emulation thread) publishes x86.unwind.* totals: host
// C++ exceptions that unwound lifted native frames, by kind (see X86HybridExecutor::LiftedStats).
inline void PublishCounter(const char* name, double value) {
    detail::CounterTable* t = detail::g_counters.load(std::memory_order_relaxed);
    if (t) t->Set(name, value);
}

// True while the console is on: lets a bridge skip gathering a counter's value (one relaxed load).
inline bool CountersEnabled() { return detail::g_counters.load(std::memory_order_relaxed) != nullptr; }

// Gate for per-second counters, called once per Present by the presenting thread: false (after one
// relaxed load and a branch) while the console is off, or when `last` is less than a second old;
// otherwise stores now in `last` and returns true. `last` belongs to the caller (one per presenter).
inline bool CountersDue(std::chrono::steady_clock::time_point& last) {
    if (!CountersEnabled()) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return false;
    last = now;
    return true;
}

// The three gpu.mem.* counters, from byte values (shown in MiB). Shared by every presenter so
// the names and units cannot drift apart.
inline void PublishGpuMemory(uint64_t used_bytes, uint64_t budget_bytes, uint64_t dedicated_bytes) {
    constexpr uint64_t kMiB = 1ull << 20;
    PublishCounter("gpu.mem.used_mib", static_cast<double>(used_bytes / kMiB));
    PublishCounter("gpu.mem.dedicated_mib", static_cast<double>(dedicated_bytes / kMiB));
    PublishCounter("gpu.mem.budget_mib", static_cast<double>(budget_bytes / kMiB));
}

// ---- Accumulated time counters ("where does the game thread's time go?") ----
//
// Cumulative nanoseconds (and bytes) per kind of host work that can block the game thread, summed
// across threads. They are PUBLISHED as totals since start (ms, MiB); the panel or the reader
// should compare deltas per second (a freeze shows as a jump in one of them, e.g. file.map.ms
// growing ~900 ms per second). Published by PublishTimeCounters(), which each presenter calls once
// per second right after CountersDue (x86 D3D9 bridge, DXGI), so a subsystem like the VFS never
// depends on a bridge:
//   file.read.ms / file.read.mib           ReadFile (VFS win32_vfs.cpp ReadFile: fread + seek sync)
//   file.map.ms  / file.map.mib            MapViewOfFile: real mapping, includes the whole copy into
//                                           the guest region (x86_shims_kernel.cpp)
//   pipeline.compile.ms                    the CALLING thread blocked on Metal pipelines: synchronous
//                                           newRenderPipelineState (archive probe + cold compile) plus
//                                           what it waited for an async PSO (metal_backend.mm)
//   pipeline.compile.wait.ms               subset of the above: only the wait for an async PSO
//   pipeline.compile.async.ms              wall time of compiles that ran on other threads
//                                           (MACKY_PSO_ASYNC=1), start to completion handler
//   upload.texture.ms                      UploadTextureRegion / UpdateTexture2D (replaceRegion,
//                                           storage rename + copy) in metal_backend.mm
//
// Cost: off (CountersEnabled() false) a ScopedTimer is one relaxed load and a branch; it does not
// read the clock. On, it reads steady_clock twice and does two relaxed fetch_add. Nothing is
// published per call.
enum class Timer : uint8_t {
    kFileRead,
    kFileMap,
    kPipelineCompileSync,   // published inside pipeline.compile.ms
    kPipelineCompileWait,   // published inside pipeline.compile.ms and alone as .wait.ms
    kPipelineCompileAsync,  // time on other threads (AddTime, not a ScopedTimer)
    kUploadTexture,
    kCount
};
constexpr size_t kTimerCount = static_cast<size_t>(Timer::kCount);

namespace detail {
struct TimeSlot {
    std::atomic<uint64_t> ns{0};
    std::atomic<uint64_t> bytes{0};
};
// inline (header only): a translation unit that is compiled alone (VFS in a test) needs no dev_console.cpp.
inline TimeSlot g_time[kTimerCount];
// Per thread and kind: how many ScopedTimers of that kind are open (to not count nested ones twice).
inline thread_local uint8_t t_timer_depth[kTimerCount] = {};
}  // namespace detail

// Adds time measured by the caller (e.g. a completion handler on another thread). Off: nothing.
inline void AddTime(Timer kind, uint64_t ns, uint64_t bytes = 0) {
    if (!CountersEnabled()) return;
    detail::TimeSlot& s = detail::g_time[static_cast<size_t>(kind)];
    s.ns.fetch_add(ns, std::memory_order_relaxed);
    if (bytes) s.bytes.fetch_add(bytes, std::memory_order_relaxed);
}

// RAII timer. Nesting: a ScopedTimer of the same kind opened inside another on the same thread
// adds nothing (the outer one already covers it), so a helper that times itself can be called from
// a timed caller without double counting. Different kinds do not interact. Bytes passed or added
// with AddBytes are always counted (they are volume, not time). Decided at construction: turning
// the console on or off mid-scope is safe, that scope just keeps its first decision.
class ScopedTimer {
public:
    explicit ScopedTimer(Timer kind, uint64_t bytes = 0) : kind_(kind) {
        if (!CountersEnabled()) return;  // off: no clock, no thread_local
        counted_ = true;
        if (detail::t_timer_depth[static_cast<size_t>(kind_)]++ == 0) {
            timing_ = true;
            start_ = detail::NowNs();
        }
        if (bytes) AddBytes(bytes);
    }
    ~ScopedTimer() {
        if (!counted_) return;
        --detail::t_timer_depth[static_cast<size_t>(kind_)];
        if (timing_) detail::g_time[static_cast<size_t>(kind_)].ns.fetch_add(detail::NowNs() - start_, std::memory_order_relaxed);
    }
    void AddBytes(uint64_t n) {
        if (counted_ && n) detail::g_time[static_cast<size_t>(kind_)].bytes.fetch_add(n, std::memory_order_relaxed);
    }
    bool Active() const { return counted_; }  // false while the console was off at construction
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    Timer kind_;
    bool counted_ = false;
    bool timing_ = false;
    uint64_t start_ = 0;
};

// Drains the accumulators into PublishCounter (names above). Cheap; call at most once per second
// from the presenting thread, right after CountersDue returned true. Off: nothing.
void PublishTimeCounters();

// Frame budget used for hitches, in ms; 0 = the display's refresh interval (60 Hz when unknown).
// Thread safe; takes effect on the next refresh. Off: just stores a number.
void SetFrameBudgetMs(double ms);

// UI side (dev_console_panel.mm); declared here so Install() can wire it.
namespace ui {
struct PanelHooks {
    std::function<Snapshot()> poll;               // takes a fresh sample and returns the snapshot
    LogRing* log = nullptr;
    std::string title;
    double game_budget_ms = 0.0;  // Options::frame_budget_ms (> 0: the game fixed it; the selector's first item says so)
};
void InstallMenuAndPanel(const PanelHooks& hooks);
// Refresh rate of the main display in Hz (0 if unknown). Main thread.
double MainDisplayRefreshHz();
}  // namespace ui

}  // namespace macky::devconsole
