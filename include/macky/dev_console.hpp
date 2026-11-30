// Dev console: floating AppKit panel (View > "Consola de desarrollo") with the live state of the
// emulator. Development only: it exists when MACKY_DEV_CONSOLE=1 is in the environment or the
// game's config file turned it on (Options::enabled_by_config). Otherwise Install() returns
// false, creates nothing (no menu item, no thread, no pipe) and the only cost left is one relaxed
// pointer load per published frame.
//
// Nothing in here knows about a particular game. The game passes a probe (what is the emulator
// doing right now) and the bridges publish frames; everything else is aggregated here.
//
// The non-UI parts (LogRing, Aggregator, LogTee, FormatSnapshot) are plain C++ and unit tested.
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
struct ProbeSample {
    bool active = false;        // the emulation loop exists and has not ended
    uint64_t steps = 0;         // guest instructions executed so far (any monotonic progress counter)
    uint32_t last_eip = 0;      // last interpreted instruction address
    bool has_eip = false;
    uint64_t native_calls = 0;  // calls into lifted ARM64 code so far (0 when there is no module)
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
    bool has_eip = false;
    uint32_t last_eip = 0;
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
};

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
struct FrameMetrics {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> last_draws{0};
};
extern std::atomic<FrameMetrics*> g_frame_metrics;  // null while the console is off
}  // namespace detail

// Called by the graphics bridge once per presented frame. Off: one relaxed load and a branch.
inline void PublishFrame(uint64_t draws_in_frame) {
    detail::FrameMetrics* m = detail::g_frame_metrics.load(std::memory_order_relaxed);
    if (m) {
        m->last_draws.store(draws_in_frame, std::memory_order_relaxed);
        m->frames.fetch_add(1, std::memory_order_relaxed);
    }
}

// UI side (dev_console_panel.mm); declared here so Install() can wire it.
namespace ui {
struct PanelHooks {
    std::function<Snapshot()> poll;               // takes a fresh sample and returns the snapshot
    LogRing* log = nullptr;
    std::string title;
};
void InstallMenuAndPanel(const PanelHooks& hooks);
}  // namespace ui

}  // namespace macky::devconsole
