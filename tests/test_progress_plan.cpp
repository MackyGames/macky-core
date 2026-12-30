// macky::progress::Plan: weights, monotonic bar, stages without a count, estimate, cancel and failure.
#include "macky/progress_plan.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>

using namespace macky::progress;
namespace fs = std::filesystem;

namespace {
bool Near(double a, double b, double e = 1e-4) { return std::fabs(a - b) < e; }
struct Fake {
    double t = 100;
    Plan::Clock Clock() { return [this] { return t; }; }
};

void Weights(const std::string& dir) {
    Fake c;
    {   // first run: the shipped defaults size the bar
        Plan p({{"a", 10}, {"b", 30}, {"c", 60}}, dir + "/t.tsv", c.Clock());
        const Snapshot s = p.Take();
        assert(Near(s.stages[0].end, 0.1) && Near(s.stages[1].end, 0.4) && s.stages[2].end == 1.0f);
        assert(s.overall == 0 && s.active == -1 && s.eta_s == -1);
        p.Begin("a"); c.t += 40;
        p.Begin("b"); c.t += 40;
        p.Begin("c"); c.t += 20;
        assert(Near(p.Take().stages[0].end, 0.1)); // lengths never move during a run
        p.Finish();
    }
    {   // next run: this Mac's own times
        Plan p({{"a", 10}, {"b", 30}, {"c", 60}}, dir + "/t.tsv", c.Clock());
        const Snapshot s = p.Take();
        assert(Near(s.stages[0].end, 0.4) && Near(s.stages[1].end, 0.8));
    }
    {   // tiny stages stay visible and the bar still adds up
        Plan p({{"x", 0.001}, {"y", 100}, {"z", 0.001}}, "", c.Clock());
        const Snapshot s = p.Take();
        assert(Near(s.stages[0].end, Plan::kMinShare) && Near(s.stages[2].start, 1 - Plan::kMinShare));
    }
    {
        Plan p({{"x", 0}, {"y", 0}}, "", c.Clock());
        assert(Near(p.Take().stages[0].end, 0.5));
        Plan none({}, "", c.Clock());
        assert(none.Take().overall == 0);
        none.Finish();
        assert(none.Take().overall == 1);
    }
}

void Times(const std::string& dir) {
    StageTimes t;
    assert(!t.Load(dir + "/missing.tsv") && t.Median("a") == -1);
    for (double s : {900.0, 1.0, 2.0, 3.0, 4.0, 5.0}) t.Add("a", s); // the oldest drops out
    t.Add("a", NAN); t.Add("a", -3);
    assert(t.Median("a") == 3 && t.Save(dir + "/new/deep.tsv"));
    StageTimes u;
    assert(u.Load(dir + "/new/deep.tsv") && u.Median("a") == 3);
    std::ofstream(dir + "/bad.tsv") << "\n\t5\nok\t2\tzz\t4\nempty\n";
    assert(u.Load(dir + "/bad.tsv") && u.Median("ok") == 3 && u.Median("empty") == -1);
}

void Monotonic() {
    Fake c;
    Plan p({{"a", 50}, {"b", 50}}, "", c.Clock());
    p.Begin("a");
    float last = 0;
    auto check = [&] { const float o = p.Take().overall; assert(o >= last && o < 1); last = o; };
    p.Count(50, 100); check();
    assert(Near(last, 0.25));
    p.Count(50, 400); check(); // the total grew
    p.Count(10, 100); check(); // the count went back
    p.Count(300, 100); check();
    p.Begin("b"); check();
    p.Begin("a"); assert(p.Take().active == 1); // a closed stage does not reopen
    p.Begin("nope"); assert(p.Take().active == 1);
    p.Count(100, 100); check();
    p.End(); check();
    assert(Near(last, 0.99)); // everything done, but nobody said it is ready
    p.Finish();
    assert(p.Take().overall == 1 && p.Take().finished);
}

void NoCount() {
    Fake c;
    Plan p({{"a", 50}, {"b", 50}}, "", c.Clock());
    p.Begin("a");
    c.t += 500;
    Snapshot s = p.Take();
    assert(s.active == 0 && !s.stages[0].counted && s.stages[0].fill == 0 && s.overall == 0 && s.eta_s == -1);
    assert(Near(s.stages[0].elapsed_s, 500));
    p.Begin("b");
    assert(Near(p.Take().overall, 0.5));
}

void Estimate(const std::string& dir) {
    Fake c;
    {
        Plan p({{"a", 10}, {"b", 10}}, dir + "/eta.tsv", c.Clock());
        p.Begin("a"); p.Count(0, 100);
        c.t += 10; p.Count(50, 100);
        assert(p.Take().eta_s == -1); // b was never measured here: the default is not a promise
        c.t += 10; p.Begin("b"); p.Count(40, 100); // 40 found ready
        c.t += 1; p.Count(70, 100);
        assert(p.Take().eta_s == -1); // too soon
        c.t += 9; p.Count(80, 100);
        assert(Near(p.Take().eta_s, 5)); // 40 in 10 s, 20 left
        c.t += 5; p.Finish();
        assert(p.Take().eta_s == -1);
    }
    {
        Plan p({{"a", 10}, {"b", 10}}, dir + "/eta.tsv", c.Clock());
        p.Begin("a");
        c.t += 5;
        assert(Near(p.Take().eta_s, 30)); // 20 - 5 of a, 15 of b
        c.t += 1; assert(Near(p.Take().eta_s, 29));
        c.t += 20; assert(p.Take().eta_s == -1); // longer than ever: we no longer know
    }
}

void CancelAndFail(const std::string& dir) {
    Fake c;
    const std::string path = dir + "/cancel.tsv";
    {
        Plan p({{"a", 10}, {"b", 10}, {"c", 10}}, path, c.Clock());
        p.Begin("a"); c.t += 7;
        p.Begin("b"); p.Count(1, 2); c.t += 3;
        p.Cancel();
        const Snapshot s = p.Take();
        c.t += 50; p.Count(2, 2); p.Begin("c"); p.Finish();
        const Snapshot after = p.Take();
        assert(after.cancelled && !after.finished && after.overall == s.overall && after.elapsed_s == s.elapsed_s);
        StageTimes t; t.Load(path);
        assert(t.Median("a") == 7 && t.Median("b") == -1); // what finished is kept, the rest is not measured
    }
    {
        Plan p({{"a", 10}, {"shaders", 10}, {"c", 10}}, path, c.Clock());
        p.Begin("a"); p.Begin("shaders"); p.Count(3, 10); c.t += 2;
        p.Fail();
        Snapshot s = p.Take();
        assert(s.stages[1].state == StageState::Failed && Near(s.overall, s.stages[1].end) && !s.finished);
        p.Begin("c"); // playing is not blocked
        p.Finish();
        s = p.Take();
        assert(s.finished && s.overall == 1 && s.stages[1].state == StageState::Failed);
        StageTimes t; t.Load(path);
        assert(t.Median("shaders") == -1);
    }
    {
        Plan p({{"a", 10}, {"b", 10}, {"c", 10}}, "", c.Clock());
        p.Skip("a"); p.Begin("c");
        const Snapshot s = p.Take();
        assert(s.stages[0].state == StageState::Skipped && s.stages[1].state == StageState::Skipped && Near(s.overall, 2.0 / 3));
    }
}

void LikeLastRun(const std::string& dir) {
    Fake c;
    const std::string path = dir + "/last.tsv";
    {   // nothing to compare with: activity, no number
        Plan p({{"a", 10}, {"b", 10}}, path, c.Clock());
        p.Begin("a"); p.CountLikeLastRun(150);
        assert(!p.Take().stages[0].counted && p.Take().overall == 0);
        p.CountLikeLastRun(200); c.t += 10;
        p.Begin("b");
        p.CountLikeLastRun(40);
        p.Cancel(); // "b" did not end: its count says nothing about a whole run
    }
    {
        Plan p({{"a", 10}, {"b", 10}}, path, c.Clock());
        p.Begin("a"); p.CountLikeLastRun(100);
        Snapshot s = p.Take();
        assert(s.stages[0].counted && s.stages[0].total == 200 && Near(s.stages[0].fill, 0.5));
        p.CountLikeLastRun(500); // this run needs more: it waits near the end instead of saying it is done
        s = p.Take();
        assert(s.stages[0].fill < 1 && s.stages[0].state == StageState::Active);
        p.Begin("b"); p.CountLikeLastRun(40);
        assert(p.Take().stages[0].fill == 1 && !p.Take().stages[1].counted);
    }
}

void Threads() {
    Plan p({{"a", 1}}, "");
    p.Begin("a");
    std::thread w([&] { for (uint64_t i = 0; i <= 20000; ++i) p.Count(i, 20000); });
    float last = 0;
    for (int i = 0; i < 2000; ++i) { const float o = p.Take().overall; assert(o >= last); last = o; }
    w.join();
}
} // namespace

int main() {
    const std::string dir = (fs::temp_directory_path() / ("macky_progress_" + std::to_string(::getpid()))).string();
    fs::create_directories(dir);
    Weights(dir); Times(dir); Monotonic(); NoCount(); Estimate(dir); CancelAndFail(dir); LikeLastRun(dir); Threads();
    fs::remove_all(dir);
    std::puts("progress_plan OK");
}
