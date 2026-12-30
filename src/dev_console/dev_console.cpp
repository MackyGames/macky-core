#include "macky/dev_console.hpp"

#include "macky/locale.hpp"

#include <mach/mach.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace macky::devconsole {

namespace detail {
std::atomic<FrameMetrics*> g_frame_metrics{nullptr};
}

void PublishTimeCounters() {
    if (!CountersEnabled()) return;
    auto ms = [](Timer k) { return static_cast<double>(detail::g_time[static_cast<size_t>(k)].ns.load(std::memory_order_relaxed)) / 1e6; };
    auto mib = [](Timer k) { return static_cast<double>(detail::g_time[static_cast<size_t>(k)].bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0); };
    PublishCounter("file.read.ms", ms(Timer::kFileRead));
    PublishCounter("file.read.mib", mib(Timer::kFileRead));
    PublishCounter("file.map.ms", ms(Timer::kFileMap));
    PublishCounter("file.map.mib", mib(Timer::kFileMap));
    PublishCounter("pipeline.compile.ms", ms(Timer::kPipelineCompileSync) + ms(Timer::kPipelineCompileWait));
    PublishCounter("pipeline.compile.wait.ms", ms(Timer::kPipelineCompileWait));
    PublishCounter("pipeline.compile.async.ms", ms(Timer::kPipelineCompileAsync));
    PublishCounter("upload.texture.ms", ms(Timer::kUploadTexture));
}

namespace {
std::atomic<double> g_budget_override_ms{0.0};
}
void SetFrameBudgetMs(double ms) { g_budget_override_ms.store(ms > 0.0 ? ms : 0.0, std::memory_order_relaxed); }

// ---- Frame statistics ----

FrameStats ComputeFrameStats(const std::vector<uint64_t>& stamps, double budget_ms, double window_s, double tolerance_ms) {
    FrameStats st;
    st.budget_ms = budget_ms > 0.0 ? budget_ms : 1000.0 / 60.0;
    if (stamps.size() < 2) return st;
    const uint64_t newest = stamps.back();
    const uint64_t span = static_cast<uint64_t>(window_s * 1e9);
    size_t first = stamps.size() - 1;
    while (first > 0 && stamps[first - 1] <= newest && newest - stamps[first - 1] <= span) --first;
    std::vector<double> dt;
    dt.reserve(stamps.size() - first);
    for (size_t i = first + 1; i < stamps.size(); ++i) {
        if (stamps[i] <= stamps[i - 1]) continue;  // clock step or torn read: skip, never invent a frame
        dt.push_back(static_cast<double>(stamps[i] - stamps[i - 1]) / 1e6);
    }
    if (dt.empty()) return st;
    double sum = 0.0;
    for (double d : dt) {
        sum += d;
        st.max_ms = std::max(st.max_ms, d);
        if (d > kFrozenFrameMs) {
            ++st.frozen;
        } else if (d > st.budget_ms + tolerance_ms) {
            const double hitch = d - st.budget_ms;
            ++st.late;
            st.total_hitch_ms += hitch;
            st.worst_hitch_ms = std::max(st.worst_hitch_ms, hitch);
        }
    }
    st.frames = dt.size();
    st.avg_ms = sum / static_cast<double>(dt.size());
    st.hitch_ms_per_s = st.total_hitch_ms / (sum / 1000.0);  // sum > 0: intervals are positive
    std::sort(dt.begin(), dt.end());
    const size_t rank = static_cast<size_t>(std::ceil(0.99 * static_cast<double>(dt.size())));
    st.p99_ms = dt[std::max<size_t>(1, rank) - 1];
    return st;
}

namespace detail {

std::vector<uint64_t> RecentFrameStamps(const FrameMetrics& m) {
    const uint64_t n1 = m.frames.load(std::memory_order_acquire);
    const uint64_t count = std::min<uint64_t>(n1, kFrameRing);
    const uint64_t first = n1 - count;
    std::vector<uint64_t> out;
    out.reserve(count);
    // Acquire: pairs with the release store of the stamp, so the count reread below is at least the
    // frame whose stamp we may have caught (see RecordFrame).
    for (uint64_t i = first; i < n1; ++i) out.push_back(m.stamps[i % kFrameRing].load(std::memory_order_acquire));
    // Frames below valid_min may have been overwritten while we copied; frame n2 is being written now
    // (its slot is the one of frame n2 - ring), so it is excluded too. Overwrites go in order: a prefix.
    const uint64_t n2 = m.frames.load(std::memory_order_acquire);
    const uint64_t valid_min = n2 + 1 >= kFrameRing ? n2 + 1 - kFrameRing : 0;
    if (valid_min > first) {
        const uint64_t stale = std::min<uint64_t>(count, valid_min - first);
        out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(stale));
    }
    return out;
}

// ---- Counters ----

void CounterTable::Set(const char* name, double value) {
    if (!name || !*name) return;
    size_t n = used_.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i)
        if (std::strncmp(slots_[i].name, name, kMaxName - 1) == 0) {
            slots_[i].value.store(value, std::memory_order_relaxed);
            return;
        }
    std::lock_guard<std::mutex> lock(claim_mu_);
    for (size_t i = n, m = used_.load(std::memory_order_acquire); i < m; ++i)  // claimed while we waited
        if (std::strncmp(slots_[i].name, name, kMaxName - 1) == 0) {
            slots_[i].value.store(value, std::memory_order_relaxed);
            return;
        }
    n = used_.load(std::memory_order_acquire);
    if (n >= kMaxCounters) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::strncpy(slots_[n].name, name, kMaxName - 1);
    slots_[n].name[kMaxName - 1] = 0;
    slots_[n].value.store(value, std::memory_order_relaxed);
    used_.store(n + 1, std::memory_order_release);  // publishes the immutable name
}

std::vector<CounterValue> CounterTable::Snapshot() const {
    const size_t n = used_.load(std::memory_order_acquire);
    std::vector<CounterValue> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) out.push_back({slots_[i].name, slots_[i].value.load(std::memory_order_relaxed)});
    std::sort(out.begin(), out.end(), [](const CounterValue& a, const CounterValue& b) { return a.name < b.name; });
    return out;
}

}  // namespace detail

// ---- Pending functions ----

namespace {

std::string Lower(const std::string& s) {
    std::string o = s;
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Leading "[tag]" (may contain spaces), "" if the line does not start with one.
std::string Tag(const std::string& line) {
    if (line.empty() || line[0] != '[') return "";
    const size_t e = line.find(']');
    return e == std::string::npos ? "" : line.substr(0, e + 1);
}

}  // namespace

namespace {

bool IsWordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// "[tag] text" with the tag only when there is one.
std::string Keyed(const std::string& tag, const std::string& text) {
    const std::string t = NormalizePendingText(Trim(text));
    return tag.empty() ? t : tag + " " + t;
}

}  // namespace

std::string NormalizePendingText(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const bool boundary = i == 0 || !IsWordChar(in[i - 1]);
        if (boundary && in[i] == '0' && i + 1 < in.size() && (in[i + 1] == 'x' || in[i + 1] == 'X')) {
            size_t j = i + 2;
            while (j < in.size() && std::isxdigit(static_cast<unsigned char>(in[j]))) ++j;
            const bool alone = j == in.size() || !IsWordChar(in[j]);
            if (alone && j - (i + 2) >= 5) {
                out += "0x\xE2\x80\xA6";  // 0x…
                i = j;
                continue;
            }
            out.append(in, i, j - i);
            i = j;
            continue;
        }
        if (boundary && std::isdigit(static_cast<unsigned char>(in[i]))) {
            size_t j = i;
            while (j < in.size() && std::isdigit(static_cast<unsigned char>(in[j]))) ++j;
            const bool alone = j == in.size() || !IsWordChar(in[j]);
            if (alone && j - i >= 2) {
                out += '#';
                i = j;
                continue;
            }
            out.append(in, i, j - i);
            i = j;
            continue;
        }
        out += in[i++];
    }
    return out;
}

bool ParsePendingLine(const std::string& line, std::string* key) {
    const std::string tag = Tag(line);
    // "[x64 d3d12] pending summary: N calls to M pending entries (top: ...)": a summary of lines
    // already counted one by one. The Spanish forms ("pendientes", "pendiente", "falta") are what
    // builds before 2026-12-10 printed; they are still read so older logs parse the same.
    if (line.find("] pending summary") != std::string::npos || line.find("] pendientes") != std::string::npos)
        return false;
    auto done = [&](const std::string& t) {
        if (t.empty()) return false;
        if (key) *key = t;
        return true;
    };
    // "[tag] pending (once): X" / "[tag] pending: X [-> 0xHRESULT]".
    for (const char* marker : {"pending (once):", "pending:", "pendiente (una vez):", "pendiente:"}) {
        const size_t at = line.find(marker);
        if (at == std::string::npos) continue;
        std::string text = line.substr(at + std::strlen(marker));
        const size_t arrow = text.find(" -> 0x");  // the HRESULT returned: not part of what is missing
        if (arrow != std::string::npos) text.resize(arrow);
        return done(Trim(text).empty() ? "" : Keyed(tag, text));
    }
    // "[dinput8] Foo(0x1c): pending, ...": the function, without its arguments.
    size_t mid = line.find(": pending,");
    if (mid == std::string::npos) mid = line.find(": pendiente,");
    if (mid != std::string::npos) {
        std::string head = Trim(line.substr(tag.size(), mid - tag.size()));
        const size_t paren = head.find('(');
        if (paren != std::string::npos) head.resize(paren);
        return done(Trim(head).empty() ? "" : Keyed(tag, head));
    }
    // "[registro] missing key|value X".
    for (const char* registro : {"[registro] missing ", "[registro] falta "}) {
        if (line.compare(0, std::strlen(registro), registro) == 0) return done(Keyed(tag, line.substr(tag.size())));
    }
    // x64: "stop UnsupportedImport: unsupported import KERNEL32.dll!Foo (...)" (any framing); x86:
    // "Unsupported wrapped import: X".
    const std::string low = Lower(line);
    const size_t imp = low.find("unsupported import ");
    const size_t wrapped = low.find("unsupported wrapped import:");
    if (line.find("UnsupportedImport") != std::string::npos || imp != std::string::npos || wrapped != std::string::npos) {
        std::string what;
        if (imp != std::string::npos) {
            what = line.substr(imp + std::strlen("unsupported import "));
        } else if (wrapped != std::string::npos) {
            what = line.substr(wrapped + std::strlen("unsupported wrapped import:"));
        }
        what = Trim(what);
        const size_t end = what.find_first_of(" \t(),;");
        if (end != std::string::npos) what.resize(end);
        return done(what.empty() ? Keyed(tag, line.substr(tag.size())) : "UnsupportedImport " + what);
    }
    if (low.find("not implemented") != std::string::npos || low.find("no implementado") != std::string::npos) {
        std::string t = line.substr(tag.size());
        const size_t at = t.find(", at 0x");  // syscall ... not implemented, at 0x<rip>
        if (at != std::string::npos) t.resize(at);
        return done(Keyed(tag, t));
    }
    return false;
}

bool IsPendingOrError(const std::string& line) {
    if (ParsePendingLine(line, nullptr)) return true;
    const std::string low = Lower(line);
    // The Spanish words catch lines from guests and older builds that log in Spanish.
    for (const char* w : {"error", "fail", "falla", "falló", "fatal", "exception", "excepción", "unsupported", "crash"})
        if (low.find(w) != std::string::npos) return true;
    return false;
}

bool LineMatchesFilter(const std::string& line, const std::string& text, bool only) {
    if (only && !IsPendingOrError(line)) return false;
    if (text.empty()) return true;
    return Lower(line).find(Lower(text)) != std::string::npos;
}

bool PendingList::Feed(const std::string& line) {
    std::string key;
    if (!ParsePendingLine(line, &key)) return false;
    ++total_;
    for (PendingEntry& e : entries_)
        if (e.text == key) {
            ++e.count;
            return true;
        }
    if (entries_.size() < max_unique_) entries_.push_back({key, 1});
    return true;
}

std::vector<PendingEntry> PendingList::Sorted() const {
    std::vector<PendingEntry> out = entries_;
    std::stable_sort(out.begin(), out.end(), [](const PendingEntry& a, const PendingEntry& b) { return a.count > b.count; });
    return out;
}

std::string PendingList::FormatForCopy() const {
    std::string out;
    for (const PendingEntry& e : Sorted()) out += std::to_string(e.count) + "\t" + e.text + "\n";
    return out;
}

std::string FormatCounters(const std::vector<CounterValue>& counters) {
    std::string out, group;
    size_t width = 0;
    for (const CounterValue& c : counters) {
        const size_t dot = c.name.rfind('.');
        width = std::max(width, c.name.size() - (dot == std::string::npos ? 0 : dot + 1));
    }
    for (const CounterValue& c : counters) {
        const size_t dot = c.name.rfind('.');
        const std::string g = dot == std::string::npos ? "" : c.name.substr(0, dot);
        const std::string leaf = dot == std::string::npos ? c.name : c.name.substr(dot + 1);
        if (out.empty() || g != group) {
            if (!g.empty()) out += g + '\n';
            group = g;
        }
        char val[32];
        if (c.value == std::floor(c.value) && std::fabs(c.value) < 1e15)
            std::snprintf(val, sizeof(val), "%lld", static_cast<long long>(c.value));
        else
            std::snprintf(val, sizeof(val), "%.2f", c.value);
        out += (g.empty() ? "" : "  ") + leaf + std::string(width - leaf.size(), ' ') + "  " + val + '\n';
    }
    if (!out.empty()) out.pop_back();
    return out;
}

// ---- Aggregator ----

void Aggregator::Feed(const Sample& s) {
    Snapshot out = latest_;
    out.frames_total = s.frames;
    out.steps_total = s.probe.steps;
    out.draws_last_frame = s.last_frame_draws;
    out.rss_bytes = s.rss_bytes;
    out.has_pc = s.probe.has_pc;
    out.last_pc = s.probe.last_pc;
    out.arch = s.probe.arch;
    out.guest_threads = s.probe.guest_threads;
    out.counters = s.counters;
    out.frame = ComputeFrameStats(s.frame_stamps_ns, s.frame_budget_ms);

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
        out.frame = FrameStats{};
        out.frame.budget_ms = s.frame_budget_ms > 0.0 ? s.frame_budget_ms : 1000.0 / 60.0;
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
            pending_.Feed(partial_);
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

std::vector<PendingEntry> LogRing::Pending() const {
    std::lock_guard<std::mutex> lock(mu_);
    return pending_.Sorted();
}

std::string LogRing::PendingForCopy() const {
    std::lock_guard<std::mutex> lock(mu_);
    return pending_.FormatForCopy();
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
    using ull = unsigned long long;
    std::vector<std::pair<std::string, std::string>> rows;
    // Top: what a developer checks first (is it running, is it smooth); then throughput and where.
    rows.emplace_back(L("macky.devconsole.label.state"), StateLabel(s));
    if (s.frame.frames > 0) {
        rows.emplace_back(L("macky.devconsole.label.frame_time"),
                          L("macky.devconsole.value.frame_time",
                            {Arg::Fixed(s.frame.avg_ms, 1), Arg::Fixed(s.frame.p99_ms, 1), Arg::Fixed(s.frame.max_ms, 1)}));
        rows.emplace_back(L("macky.devconsole.label.hitches"),
                          L("macky.devconsole.value.hitches",
                            {static_cast<ull>(s.frame.late), static_cast<ull>(s.frame.frames), Arg::Fixed(s.frame.budget_ms, 1),
                             Arg::Fixed(s.frame.worst_hitch_ms, 1), Arg::Fixed(s.frame.hitch_ms_per_s, 0)}));
        if (s.frame.frozen > 0)
            rows.emplace_back(L("macky.devconsole.label.frozen"),
                              L("macky.devconsole.value.frozen", {static_cast<ull>(s.frame.frozen)}));
    } else {
        rows.emplace_back(L("macky.devconsole.label.frame_time"), L("macky.devconsole.value.no_frames"));
    }
    rows.emplace_back(L("macky.devconsole.label.fps"),
                      L("macky.devconsole.value.fps",
                        {Arg::Fixed(s.fps, 1),
                         s.draws_last_frame == kDrawsUnknown ? Arg("-") : Arg(static_cast<ull>(s.draws_last_frame)),
                         static_cast<ull>(s.frames_total)}));
    rows.emplace_back(L("macky.devconsole.label.steps"),
                      L("macky.devconsole.value.steps", {Arg::Fixed(s.steps_per_sec / 1e6, 2), Arg::Fixed(static_cast<double>(s.steps_total) / 1e6, 1)}));
    if (s.guest_threads > 0) rows.emplace_back(L("macky.devconsole.label.threads"), std::to_string(s.guest_threads));
    const bool x64 = s.arch == Arch::kX64;
    const char* pc_label = x64 ? "macky.devconsole.label.rip" : "macky.devconsole.label.eip";
    if (s.has_pc) {
        char pc[24];
        std::snprintf(pc, sizeof(pc), x64 ? "%016llx" : "%08llx", static_cast<ull>(s.last_pc));
        rows.emplace_back(L(pc_label), L("macky.devconsole.value.eip", {pc}));
    } else {
        rows.emplace_back(L(pc_label), "-");
    }
    rows.emplace_back(L("macky.devconsole.label.code"),
                      s.native_active ? L("macky.devconsole.value.native", {Arg::Fixed(s.native_calls_per_sec, 0)})
                                      : L("macky.devconsole.value.interpreter"));
    rows.emplace_back(L("macky.devconsole.label.ram"),
                      L("macky.devconsole.value.ram", {Arg::Fixed(static_cast<double>(s.rss_bytes) / (1024.0 * 1024.0), 0)}));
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
    auto* frames = new detail::FrameMetrics;  // ~8 KiB, lives for the process
    auto* agg = new Aggregator(opt.hang_after_s);
    const auto t0 = std::chrono::steady_clock::now();
    auto* counters = new detail::CounterTable;
    auto probe = opt.probe;
    const double option_budget = opt.frame_budget_ms;

    ui::PanelHooks hooks;
    hooks.log = ring;
    hooks.title = L("macky.devconsole.title", {opt.app_name});
    hooks.game_budget_ms = option_budget;
    hooks.poll = [agg, frames, counters, probe, t0, option_budget]() {
        Sample s;
        s.t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (probe) s.probe = probe();
        s.frames = frames->frames.load(std::memory_order_relaxed);
        s.last_frame_draws = frames->last_draws.load(std::memory_order_relaxed);
        s.rss_bytes = ProcessRssBytes();
        s.frame_stamps_ns = detail::RecentFrameStamps(*frames);
        s.counters = counters->Snapshot();
        double budget = g_budget_override_ms.load(std::memory_order_relaxed);
        if (budget <= 0.0) budget = option_budget;
        if (budget <= 0.0) {
            const double hz = ui::MainDisplayRefreshHz();
            budget = hz > 1.0 ? 1000.0 / hz : 1000.0 / 60.0;
        }
        s.frame_budget_ms = budget;
        agg->Feed(s);
        return agg->Latest();
    };
    ui::InstallMenuAndPanel(hooks);
    detail::g_counters.store(counters, std::memory_order_release);
    detail::g_frame_metrics.store(frames, std::memory_order_release);
    g_installed = true;
    std::fprintf(stderr, "[devconsole] activa (View > Consola de desarrollo / Development console)\n");
    return true;
}

}  // namespace macky::devconsole
