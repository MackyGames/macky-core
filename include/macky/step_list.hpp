// What has to be done before a game can be played, as one list of steps per game. The helper inside the app runs
// it; the launcher and MackyStore only read its lines (step_lines.hpp). A step is finished when what it was made
// from has not changed and what it made is still there, so nothing is repeated after a pause, a quit, a kill or a
// power cut, and only what changed is done again after an update.
//
//   {"result":"steps","names":["copy","tools","translate"],"pending":["translate"]}   first line of every run
//   {"step":"translate","state":"running","done":88,"total":1050} ...                  the lines of each pending step
//   {"result":"ready"}                                                                nothing is missing: Play
//
// Kept in <folder>/steps.cfg (one "name=key" per finished step). A step keeps its own parts on disk while it works;
// one that cannot stop half way (a capture) simply starts again.
#pragma once

#include "macky/step_lines.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace macky::steps {

struct StepEnd {
    enum class Kind { Done, Stopped, Failed } kind = Kind::Done;
    std::string error, detail;  // stable code (only for Failed) and technical detail
    static StepEnd Ok(std::string detail = "") { return {Kind::Done, "", std::move(detail)}; }
    static StepEnd Stop() { return {Kind::Stopped, "", ""}; }
    static StepEnd Fail(std::string error, std::string detail = "") { return {Kind::Failed, std::move(error), std::move(detail)}; }
};
using Report = std::function<void(uint64_t done, uint64_t total, const std::string& detail)>;  // total 0 = no real count

struct Step {
    std::string name;                         // "copy", "tools", "capture", "translate", "graphics"
    // What the result depends on (hashes and versions, never dates). "" = not known yet. Without it the step has
    // no memory: `present` alone decides.
    std::function<std::string()> key;
    std::function<bool()> present;            // what it makes is there and whole; empty = trust the key
    std::function<StepEnd(const Report&)> run;  // asks StopRequested() often and returns Stop()
};

enum class RunEnd { Ready = 0, Failed = 1, Stopped = 2 };  // the helper's exit code

class StepList {
public:
    explicit StepList(std::string folder);  // <state>/prepare
    void Add(Step step) { steps_.push_back(std::move(step)); }

    bool Finished(const std::string& name) const;
    std::vector<std::string> Pending() const;  // in order
    Object Describe() const;                   // the {"result":"steps",...} line

    // Does what is pending, in order, one process at a time per folder. When another one is already preparing this
    // game its lines are passed on, a stop is passed to it, and if it dies this one goes on from there.
    RunEnd Run(Writer& out);

    std::string LockPath() const { return folder_ + "/preparing.lock"; }

private:
    bool Finished(const Step& step, std::string* key) const;
    RunEnd Work(Writer& out);
    RunEnd RunPending(const std::function<void(const Object&, bool)>& say);
    std::map<std::string, std::string> Memory() const;
    bool Remember(const std::string& name, const std::string& key) const;

    std::string folder_;
    std::vector<Step> steps_;
};

} // namespace macky::steps
