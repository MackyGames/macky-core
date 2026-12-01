#include "macky/dev_console.hpp"

#include "macky/locale.hpp"

#include <mach/mach.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace macky::devconsole {

namespace detail {
std::atomic<FrameMetrics*> g_frame_metrics{nullptr};
}

// ---- Aggregator ----

void Aggregator::Feed(const Sample& s) {
    Snapshot out = latest_;
    out.frames_total = s.frames;
    out.steps_total = s.probe.steps;
    out.draws_last_frame = s.last_frame_draws;
    out.rss_bytes = s.rss_bytes;
    out.has_eip = s.probe.has_eip;
    out.last_eip = s.probe.last_eip;

    window_.push_back({s.t, s.probe.steps, s.frames, s.probe.native_calls});
    while (window_.size() > 2 && s.t - window_[1].t >= window_s_) window_.pop_front();
    const Point& oldest = window_.front();
    const double dt = s.t - oldest.t;
    if (dt > 0.05) {
        auto rate = [&](uint64_t now, uint64_t before) {
            return now >= before ? static_cast<double>(now - before) / dt : 0.0;
        };
        out.steps_per_sec = rate(s.probe.steps, oldest.steps);
        out.fps = rate(s.frames, oldest.frames);
        out.native_calls_per_sec = rate(s.probe.native_calls, oldest.native);
    } else {
        out.steps_per_sec = out.fps = out.native_calls_per_sec = 0.0;
    }
    out.native_active = out.native_calls_per_sec > 0.0;

    if (!s.probe.active) {
        out.state = RunState::kStopped;
        out.seconds_without_progress = 0.0;
        have_progress_ = false;
        out.steps_per_sec = out.fps = out.native_calls_per_sec = 0.0;
        out.native_active = false;
    } else {
        if (!have_progress_ || s.probe.steps != prev_steps_ || s.frames != prev_frames_) {
            last_progress_t_ = s.t;
            have_progress_ = true;
        }
        out.seconds_without_progress = s.t - last_progress_t_;
        out.state = out.seconds_without_progress >= hang_after_s_ ? RunState::kPossiblyHung : RunState::kRunning;
    }
    prev_steps_ = s.probe.steps;
    prev_frames_ = s.frames;
    latest_ = out;
}

// ---- LogRing ----

LogRing::LogRing(size_t max_lines) : cap_(std::max<size_t>(1, max_lines)) {}

void LogRing::Append(const char* data, size_t len) {
    std::lock_guard<std::mutex> lock(mu_);
    for (size_t i = 0; i < len; ++i) {
        const char c = data[i];
        if (c == '\n') {
            lines_.push_back(std::move(partial_));
            partial_.clear();
            ++total_;
            while (lines_.size() > cap_) lines_.pop_front();
        } else if (c != '\r') {
            if (partial_.size() < 8192) partial_.push_back(c);  // a runaway line without '\n' stays bounded
        }
    }
}

std::vector<std::string> LogRing::Lines() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out(lines_.begin(), lines_.end());
    if (!partial_.empty()) out.push_back(partial_);
    return out;
}

uint64_t LogRing::TotalLines() const {
    std::lock_guard<std::mutex> lock(mu_);
    return total_;
}

std::vector<std::string> LogRing::LinesSince(uint64_t since_total, uint64_t* new_total) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (new_total) *new_total = total_;
    std::vector<std::string> out;
    if (since_total >= total_) return out;
    const uint64_t want = total_ - since_total;
    const size_t n = static_cast<size_t>(std::min<uint64_t>(want, lines_.size()));
    out.assign(lines_.end() - static_cast<std::ptrdiff_t>(n), lines_.end());
    return out;
}

// ---- LogTee ----

bool LogTee::Attach(int fd, LogRing* ring) {
    if (!ring || orig_fd_ >= 0) return false;
    int p[2];
    if (pipe(p) != 0) return false;
    const int orig = dup(fd);
    if (orig < 0) {
        close(p[0]);
        close(p[1]);
        return false;
    }
    if (dup2(p[1], fd) < 0) {
        close(p[0]);
        close(p[1]);
        close(orig);
        return false;
    }
    close(p[1]);  // fd now holds the only write end
    orig_fd_ = orig;
    read_fd_ = p[0];
    ring_ = ring;
    th_ = std::thread([this] { Run(); });
    th_.detach();  // lives for the process: stdout/stderr stay redirected until exit
    return true;
}

void LogTee::Run() {
    char buf[4096];
    for (;;) {
        const ssize_t n = read(read_fd_, buf, sizeof(buf));
        if (n <= 0) break;
        ring_->Append(buf, static_cast<size_t>(n));
        ssize_t off = 0;
        while (off < n) {
            const ssize_t w = write(orig_fd_, buf + off, static_cast<size_t>(n - off));
            if (w <= 0) break;
            off += w;
        }
    }
}

LogTee::~LogTee() {
    // Deliberately empty: the reader thread is detached and owns the pipe for the process lifetime
    // (Install() leaks its LogTee objects), so destroying one while it runs is never done.
}

// ---- Formatting ----

namespace {

std::string StateLabel(const Snapshot& snap) {
    switch (snap.state) {
        case RunState::kRunning: return L("macky.devconsole.state.running");
        case RunState::kPossiblyHung: return L("macky.devconsole.state.hung", {locale::Arg::Fixed(snap.seconds_without_progress, 0)});
        default: return L("macky.devconsole.state.stopped");
    }
}

// Code points, so that padding stays right with accented letters (CJK labels are wider than one column
// in a monospaced font: that is accepted).
size_t CodePoints(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

}  // namespace

std::string FormatSnapshot(const Snapshot& s) {
    using locale::Arg;
    const std::string state = StateLabel(s);
    std::vector<std::pair<std::string, std::string>> rows;
    rows.emplace_back(L("macky.devconsole.label.state"), state);
    rows.emplace_back(L("macky.devconsole.label.steps"),
                      L("macky.devconsole.value.steps", {Arg::Fixed(s.steps_per_sec / 1e6, 2), Arg::Fixed(static_cast<double>(s.steps_total) / 1e6, 1)}));
    rows.emplace_back(L("macky.devconsole.label.fps"),
                      L("macky.devconsole.value.fps", {Arg::Fixed(s.fps, 1), static_cast<unsigned long long>(s.draws_last_frame),
                                                       static_cast<unsigned long long>(s.frames_total)}));
    rows.emplace_back(L("macky.devconsole.label.ram"),
                      L("macky.devconsole.value.ram", {Arg::Fixed(static_cast<double>(s.rss_bytes) / (1024.0 * 1024.0), 0)}));
    if (s.has_eip) {
        char eip[16];
        std::snprintf(eip, sizeof(eip), "%08x", s.last_eip);
        rows.emplace_back(L("macky.devconsole.label.eip"), L("macky.devconsole.value.eip", {eip}));
    } else {
        rows.emplace_back(L("macky.devconsole.label.eip"), "-");
    }
    rows.emplace_back(L("macky.devconsole.label.code"),
                      s.native_active ? L("macky.devconsole.value.native", {Arg::Fixed(s.native_calls_per_sec, 0)})
                                      : L("macky.devconsole.value.interpreter"));
    size_t width = 0;
    for (const auto& r : rows) width = std::max(width, CodePoints(r.first));
    std::string out;
    for (const auto& r : rows) {
        if (!out.empty()) out += '\n';
        out += r.first + std::string(width - CodePoints(r.first), ' ') + "  " + r.second;
    }
    return out;
}

uint64_t ProcessRssBytes() {
    mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
        return 0;
    return info.resident_size;
}

// ---- Install ----

bool ParseFlag(const std::string& v) {
    return v == "1" || v == "true" || v == "on" || v == "yes" || v == "TRUE" || v == "ON" || v == "YES";
}

bool EnvEnabled() {
    const char* e = std::getenv("MACKY_DEV_CONSOLE");
    return e && ParseFlag(e);
}

namespace {
bool g_installed = false;
}

bool IsInstalled() { return g_installed; }

bool Install(const Options& opt) {
    if (g_installed) return true;
    if (!(EnvEnabled() || opt.enabled_by_config)) return false;

    // Everything below lives for the process: the panel, the timer and the tee threads outlive Install.
    auto* ring = new LogRing(opt.log_lines);
    if (opt.capture_log) {
        std::fflush(stdout);
        std::fflush(stderr);
        std::setvbuf(stdout, nullptr, _IOLBF, 0);  // so the panel sees lines as they are printed
        (new LogTee)->Attach(STDOUT_FILENO, ring);
        (new LogTee)->Attach(STDERR_FILENO, ring);
    }
    auto* frames = new detail::FrameMetrics;
    auto* agg = new Aggregator(opt.hang_after_s);
    const auto t0 = std::chrono::steady_clock::now();
    auto probe = opt.probe;

    ui::PanelHooks hooks;
    hooks.log = ring;
    hooks.title = L("macky.devconsole.title", {opt.app_name});
    hooks.poll = [agg, frames, probe, t0]() {
        Sample s;
        s.t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (probe) s.probe = probe();
        s.frames = frames->frames.load(std::memory_order_relaxed);
        s.last_frame_draws = frames->last_draws.load(std::memory_order_relaxed);
        s.rss_bytes = ProcessRssBytes();
        agg->Feed(s);
        return agg->Latest();
    };
    ui::InstallMenuAndPanel(hooks);
    detail::g_frame_metrics.store(frames, std::memory_order_release);
    g_installed = true;
    std::fprintf(stderr, "[devconsole] activa (View > Consola de desarrollo / Development console)\n");
    return true;
}

}  // namespace macky::devconsole
