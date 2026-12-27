#include "macky/progress_plan.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace macky::progress {
namespace {

constexpr double kEtaMinElapsed = 3.0;  // of the counted stage, before its rate means anything
constexpr double kEtaMinDone = 0.05;    // of its count
constexpr double kEtaSmoothing = 8.0;   // s: how slowly the shown estimate follows the raw one
constexpr double kLastRunCap = 0.97;    // a count taken from earlier runs never fills its segment by itself
constexpr double kNotYet = 0.99;        // the most the bar shows before Finish()

double SteadyNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

bool StageTimes::Load(const std::string& path) {
    times_.clear();
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        std::string id, value;
        if (!std::getline(fields, id, '\t') || id.empty()) continue;
        while (std::getline(fields, value, '\t')) {
            char* end = nullptr;
            const double s = std::strtod(value.c_str(), &end);
            if (end != value.c_str()) Add(id, s);
        }
    }
    return true;
}

bool StageTimes::Save(const std::string& path) const {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        for (const auto& [id, list] : times_) {
            out << id;
            for (double s : list) out << '\t' << s;
            out << '\n';
        }
        out.flush();
        if (!out) return false;
    }
    fs::rename(tmp, path, ec);
    return !ec;
}

void StageTimes::Add(const std::string& id, double seconds) {
    if (!std::isfinite(seconds) || seconds < 0) return;
    auto& list = times_[id];
    list.push_back(seconds);
    if (list.size() > kKeep) list.erase(list.begin());
}

double StageTimes::Median(const std::string& id) const {
    const auto it = times_.find(id);
    if (it == times_.end() || it->second.empty()) return -1;
    std::vector<double> v = it->second;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

Plan::Plan(std::vector<StageDef> stages, std::string times_path, Clock clock)
    : times_path_(std::move(times_path)), clock_(clock ? std::move(clock) : Clock(SteadyNow)) {
    if (!times_path_.empty()) times_.Load(times_path_);
    double sum = 0;
    for (StageDef& def : stages) {
        Stage s;
        const double measured = times_.Median(def.id);
        s.measured = measured >= 0;
        s.seconds = std::max(0.001, s.measured ? measured : def.default_seconds);
        s.def = std::move(def);
        sum += s.seconds;
        stages_.push_back(std::move(s));
    }
    // Share of the bar = share of the time, with a floor; what the floor adds comes out of the longer stages.
    const double n = static_cast<double>(stages_.size());
    const double floor_share = n > 0 ? std::min(kMinShare, 1.0 / n) : 0;
    double floored = 0, free_time = sum;
    std::vector<bool> at_floor(stages_.size(), false);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < stages_.size(); ++i) {
            if (at_floor[i] || stages_[i].seconds / free_time * (1 - floored) >= floor_share) continue;
            at_floor[i] = changed = true;
            floored += floor_share;
            free_time -= stages_[i].seconds;
            if (free_time <= 0) break;
        }
        if (free_time <= 0) break;
    }
    double x = 0;
    for (size_t i = 0; i < stages_.size(); ++i) {
        stages_[i].start = x;
        x += at_floor[i] ? floor_share : stages_[i].seconds / free_time * (1 - floored);
        stages_[i].end = x;
    }
    if (!stages_.empty()) stages_.back().end = 1;
    t0_ = clock_();
}

int Plan::IndexOf(const std::string& id) const {
    for (size_t i = 0; i < stages_.size(); ++i)
        if (stages_[i].def.id == id) return static_cast<int>(i);
    return -1;
}

void Plan::CloseActive(StageState state, double now) {
    if (active_ < 0) return;
    Stage& s = stages_[static_cast<size_t>(active_)];
    s.state = state;
    s.took = now - s.t0;
    s.fill = 1;
    active_ = -1;
    if (state != StageState::Done || times_path_.empty()) return;
    times_.Add(s.def.id, s.took);
    if (s.seen) times_.Add(s.def.id + "#count", static_cast<double>(s.seen));
    times_.Save(times_path_); // now, not at the end: a cancel or a crash later keeps what was measured
}

void Plan::Begin(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int i = IndexOf(id);
    if (finished_ || cancelled_ || i < 0 || i == active_ || stages_[static_cast<size_t>(i)].state != StageState::Pending) return;
    const double now = clock_();
    CloseActive(StageState::Done, now);
    // A stage left behind had nothing to do.
    for (int k = 0; k < i; ++k)
        if (Stage& s = stages_[static_cast<size_t>(k)]; s.state == StageState::Pending) s.state = StageState::Skipped, s.fill = 1;
    active_ = i;
    stages_[static_cast<size_t>(i)].state = StageState::Active;
    stages_[static_cast<size_t>(i)].t0 = now;
}

void Plan::Count(uint64_t done, uint64_t total) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_ < 0 || finished_ || cancelled_) return;
    Stage& s = stages_[static_cast<size_t>(active_)];
    if (total && !s.total) {
        s.rate_t0 = clock_();
        s.rate_done0 = done;
    }
    s.done = std::min(done, total);
    s.total = total;
    // A total that grows would pull the bar back: it waits where it is.
    if (total) s.fill = std::max(s.fill, static_cast<double>(s.done) / static_cast<double>(total));
}

void Plan::CountLikeLastRun(uint64_t done) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_ < 0 || finished_ || cancelled_) return;
    Stage& s = stages_[static_cast<size_t>(active_)];
    s.seen = std::max(s.seen, done);
    const double before = times_.Median(s.def.id + "#count");
    if (before < 1) return;
    if (!s.total) {
        s.rate_t0 = clock_();
        s.rate_done0 = done;
    }
    s.total = static_cast<uint64_t>(before);
    s.done = std::min(s.seen, s.total);
    s.fill = std::max(s.fill, std::min(kLastRunCap, static_cast<double>(s.done) / static_cast<double>(s.total)));
}

void Plan::End() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!finished_ && !cancelled_) CloseActive(StageState::Done, clock_());
}

void Plan::Skip(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int i = IndexOf(id);
    if (i < 0 || finished_ || cancelled_) return;
    if (i == active_) return CloseActive(StageState::Skipped, clock_());
    if (Stage& s = stages_[static_cast<size_t>(i)]; s.state == StageState::Pending) s.state = StageState::Skipped, s.fill = 1;
}

void Plan::Fail() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!finished_ && !cancelled_) CloseActive(StageState::Failed, clock_());
}

void Plan::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_ || cancelled_) return;
    cancelled_ = true;
    t_end_ = clock_();
}

void Plan::Finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_ || cancelled_) return;
    t_end_ = clock_();
    CloseActive(StageState::Done, t_end_);
    for (Stage& s : stages_)
        if (s.state == StageState::Pending) s.state = StageState::Skipped, s.fill = 1;
    finished_ = true;
}

// Remaining time = what is left of the active stage + the stages after it. Every term needs evidence: a rate seen in
// this run, or a time measured on this Mac. The shipped defaults only size the bar; they never become a promise.
double Plan::Eta(double now) const {
    if (active_ < 0) return -1;
    double left = 0;
    for (const Stage& s : stages_) {
        if (s.state != StageState::Pending) continue;
        if (!s.measured) return -1;
        left += s.seconds;
    }
    const Stage& a = stages_[static_cast<size_t>(active_)];
    const double counting = now - a.rate_t0;
    const double moved = static_cast<double>(a.done) - static_cast<double>(a.rate_done0);
    if (a.total && counting >= kEtaMinElapsed && moved / static_cast<double>(a.total) >= kEtaMinDone)
        return left + static_cast<double>(a.total - a.done) * counting / moved;
    if (a.measured && now - a.t0 < a.seconds) return left + a.seconds - (now - a.t0);
    return -1; // no rate yet, or longer than it ever took here
}

Snapshot Plan::Take() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const double now = t_end_ >= 0 ? t_end_ : clock_();
    Snapshot out;
    out.active = active_;
    out.finished = finished_;
    out.cancelled = cancelled_;
    out.elapsed_s = now - t0_;
    double overall = 0;
    for (size_t i = 0; i < stages_.size(); ++i) {
        const Stage& s = stages_[i];
        StageView v;
        v.id = s.def.id;
        v.state = s.state;
        v.start = static_cast<float>(s.start);
        v.end = static_cast<float>(s.end);
        v.fill = static_cast<float>(s.fill);
        v.counted = s.total > 0;
        v.done = s.done;
        v.total = s.total;
        v.elapsed_s = s.state == StageState::Active ? now - s.t0 : s.took;
        overall += (s.end - s.start) * s.fill;
        out.stages.push_back(std::move(v));
    }
    shown_ = finished_ ? 1.0 : std::max(shown_, std::min(overall, kNotYet));
    out.overall = static_cast<float>(shown_);
    const double raw = finished_ || cancelled_ ? -1 : Eta(now);
    if (raw < 0 || eta_ < 0) {
        eta_ = raw;
    } else { // the old estimate runs down with the clock and leans towards the new one
        const double dt = std::max(0.0, now - eta_t_);
        const double expected = std::max(0.0, eta_ - dt);
        eta_ = expected + (raw - expected) * (1 - std::exp(-dt / kEtaSmoothing));
    }
    eta_t_ = now;
    out.eta_s = eta_;
    return out;
}

} // namespace macky::progress
