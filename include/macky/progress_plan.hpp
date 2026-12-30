#pragma once

// One progress bar for the whole preparation, split into named stages (macky::progress).
//
// - Each segment is as long as the stage's real cost: the median of its last measured runs on this Mac (kept in a
//   TSV), or a measured default the game ships for the first run. Lengths are fixed when the plan is created: they
//   never move during a run.
// - A stage with a real count (n of N) fills its segment; one without a count only reports activity.
// - The overall value never goes backwards and is exactly 1 only after Finish().
// - Remaining time is unknown (-1) until there is evidence for it.
// - Cancel keeps what is finished (and its measured times); a failed stage that does not block closes its segment.
//
// Thread-safe: the game's threads report, the screen's thread takes snapshots.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace macky::progress {

struct StageDef {
    std::string id;            // stable, used as the key of the measured times ("shaders", "engine")
    double default_seconds = 1; // measured by us on a reference Mac; used until this Mac has its own times
};

enum class StageState { Pending, Active, Done, Skipped, Failed };

struct StageView {
    std::string id;
    StageState state = StageState::Pending;
    float start = 0, end = 0; // position on the bar, 0..1
    float fill = 0;           // 0..1 inside the segment
    bool counted = false;     // false while Active: show activity, not a number
    uint64_t done = 0, total = 0;
    double elapsed_s = 0;
};

struct Snapshot {
    std::vector<StageView> stages;
    int active = -1;      // index of the active stage, -1 = none
    float overall = 0;    // 0..1, monotonic; below 1 until Finish()
    double eta_s = -1;    // -1 = not enough evidence
    double elapsed_s = 0;
    bool finished = false, cancelled = false;
};

// Measured times per stage: "<id>\t<s>\t<s>..." with the newest last ("<id>#count" = CountLikeLastRun). Only stages that ended well are recorded.
class StageTimes {
public:
    static constexpr size_t kKeep = 5;
    bool Load(const std::string& path);        // a missing file is an empty history; bad lines are skipped
    bool Save(const std::string& path) const;  // atomic; creates the folder
    void Add(const std::string& id, double seconds);
    double Median(const std::string& id) const; // -1 = never measured
private:
    std::map<std::string, std::vector<double>> times_;
};

class Plan {
public:
    using Clock = std::function<double()>; // seconds, monotonic
    // No segment is shorter than this share of the bar, so every stage can be seen.
    static constexpr double kMinShare = 0.02;

    // `times_path` "" = nothing is read or kept.
    Plan(std::vector<StageDef> stages, std::string times_path = {}, Clock clock = {});

    void Begin(const std::string& id); // ends the active stage as Done
    void Count(uint64_t done, uint64_t total); // of the active stage; total 0 = back to "no count"
    // For work that announces no total (files a game opens while it starts): the total is what the same stage reached
    // in its last runs on this Mac. Without earlier runs the stage has no count. The segment stops short of its end
    // until the stage does, because this run may need more.
    void CountLikeLastRun(uint64_t done);
    void End();                        // the active stage is Done
    void Skip(const std::string& id);  // nothing to do this time (not measured)
    void Fail();                       // the active stage did not finish and the game goes on without it
    void Cancel();                     // the player stopped: the state freezes
    void Finish();                     // everything is ready: overall = 1

    Snapshot Take() const;

private:
    struct Stage {
        StageDef def;
        StageState state = StageState::Pending;
        double seconds = 0;   // expected
        bool measured = false; // on this Mac
        double start = 0, end = 0, t0 = 0, took = 0;
        double fill = 0;
        uint64_t done = 0, total = 0;
        uint64_t seen = 0;        // CountLikeLastRun: how far this run went
        double rate_t0 = 0;       // when the count started
        uint64_t rate_done0 = 0;  // its first value: work found already done says nothing about speed
    };
    int IndexOf(const std::string& id) const;
    void CloseActive(StageState state, double now);
    double Eta(double now) const;

    mutable std::mutex mutex_;
    std::vector<Stage> stages_;
    std::string times_path_;
    StageTimes times_;
    Clock clock_;
    double t0_ = 0, t_end_ = -1;
    int active_ = -1;
    bool finished_ = false, cancelled_ = false;
    mutable double shown_ = 0, eta_ = -1, eta_t_ = 0;
};

} // namespace macky::progress
