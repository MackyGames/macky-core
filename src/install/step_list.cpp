#include "macky/step_list.hpp"

#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace macky::steps {
namespace {

std::string ReadAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

bool WriteWhole(const std::string& path, const std::string& text, bool survive_power_cut) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    if (ok && survive_power_cut) ok = ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
    ::close(fd);
    return ok && ::rename(tmp.c_str(), path.c_str()) == 0;
}

} // namespace

StepList::StepList(std::string folder) : folder_(std::move(folder)) {
    std::error_code ec;
    fs::create_directories(folder_, ec);
}

std::map<std::string, std::string> StepList::Memory() const {
    std::map<std::string, std::string> done;
    std::istringstream in(ReadAll(folder_ + "/steps.cfg"));
    for (std::string line; std::getline(in, line);)
        if (const size_t eq = line.find('='); eq != std::string::npos) done[line.substr(0, eq)] = line.substr(eq + 1);
    return done;
}

bool StepList::Remember(const std::string& name, const std::string& key) const {
    auto done = Memory();
    done[name] = key;
    std::string text;
    for (const auto& [n, k] : done) text += n + "=" + k + "\n";
    // What the step made reaches the disk before the note that says it is done.
    ::sync_volume_np(folder_.c_str(), SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT);
    return WriteWhole(folder_ + "/steps.cfg", text, true);
}

bool StepList::Finished(const Step& step, std::string* key) const {
    if (step.present && !step.present()) return false;
    if (!step.key) return static_cast<bool>(step.present);
    const std::string now = step.key();
    if (key) *key = now;
    const auto done = Memory();
    const auto it = done.find(step.name);
    return !now.empty() && it != done.end() && it->second == now;
}

bool StepList::Finished(const std::string& name) const {
    for (const Step& s : steps_)
        if (s.name == name) return Finished(s, nullptr);
    return false;
}

std::vector<std::string> StepList::Pending() const {
    std::vector<std::string> names;
    for (const Step& s : steps_)
        if (!Finished(s, nullptr)) names.push_back(s.name);
    return names;
}

// Whether that process is this same helper: a number left by one that was killed may be another program's now.
static bool SameProgram(int pid) {
    char mine[PROC_PIDPATHINFO_MAXSIZE] = {}, other[PROC_PIDPATHINFO_MAXSIZE] = {};
    return pid > 1 && ::proc_pidpath(::getpid(), mine, sizeof mine) > 0 && ::proc_pidpath(pid, other, sizeof other) > 0 && std::strcmp(mine, other) == 0;
}

Object StepList::Describe() const {
    std::vector<std::string> names;
    for (const Step& s : steps_) names.push_back(s.name);
    const std::vector<std::string> pending = Pending();
    Object line = Object().Text("result", "steps").List("names", names).List("pending", pending);
    const std::string last = pending.empty() ? "" : ReadAll(folder_ + "/now.json");
    if (last.empty() || last.find("\"state\":\"failed\"") != std::string::npos || last.find("\"result\":\"ready\"") != std::string::npos) return line;
    // Never by taking the lock: whoever starts at that moment would find it taken.
    const bool open = last.find("\"state\":\"cancelled\"") == std::string::npos && SameProgram(Lock::Holder(LockPath()));
    return line.Text("run", open ? "working" : "stopped");
}

RunEnd StepList::RunPending(const std::function<void(const Object&, bool)>& say) {
    say(Describe(), true);
    for (const Step& s : steps_) {
        std::string key;
        if (Finished(s, &key)) continue;
        if (StopRequested()) return say(CancelledLine(s.name), true), RunEnd::Stopped;
        say(RunningLine(s.name), true);
        const StepEnd end = s.run([&](uint64_t done, uint64_t total, const std::string& detail) { say(RunningLine(s.name, done, total, detail), false); });
        if (end.kind == StepEnd::Kind::Stopped) return say(CancelledLine(s.name), true), RunEnd::Stopped;
        if (end.kind == StepEnd::Kind::Failed) return say(FailedLine(s.name, end.error, end.detail), true), RunEnd::Failed;
        if (s.present && !s.present()) return say(FailedLine(s.name, "incomplete"), true), RunEnd::Failed;
        if (s.key) {
            if (key.empty()) key = s.key();  // known only now (what was copied, what was captured)
            if (key.empty() || !Remember(s.name, key)) return say(FailedLine(s.name, "write_error"), true), RunEnd::Failed;
        }
        say(DoneLine(s.name, end.detail), true);
    }
    say(Object().Text("result", "ready"), true);
    return RunEnd::Ready;
}

RunEnd StepList::Work(Writer& out) {
    const std::string now = folder_ + "/now.json";  // the last line, for whoever opens while this one works
    auto last = std::chrono::steady_clock::time_point{};
    return RunPending([&](const Object& line, bool always) {
        const auto t = std::chrono::steady_clock::now();
        if (!always && t - last < std::chrono::milliseconds(100)) return;
        last = t;
        out.Line(line);
        WriteWhole(now, line.Json(), false);
    });
}

RunEnd StepList::Run(Writer& out) {
    std::string seen;
    bool followed = false, passed_stop = false;
    for (;;) {
        auto lock = std::make_unique<Lock>(LockPath());
        const std::string line = followed || !lock->Held() ? ReadAll(folder_ + "/now.json") : "";
        if (!line.empty() && line != seen) {
            if (!followed) out.Line(Describe());
            seen = line;
            out.Raw(line);
        }
        if (lock->Held()) {
            // The other one ended by itself: its end is this one's too. Without an end it was killed: go on here.
            if (followed && line.find("\"result\":\"ready\"") != std::string::npos) return RunEnd::Ready;
            if (followed && line.find("\"state\":\"failed\"") != std::string::npos) return RunEnd::Failed;
            if (followed && line.find("\"state\":\"cancelled\"") != std::string::npos) return RunEnd::Stopped;
            return Work(out);
        }
        followed = true;
        if (StopRequested() && !passed_stop) {
            passed_stop = true;
            if (const int pid = Lock::Holder(LockPath()); pid > 1) ::kill(pid, SIGTERM);
        }
        lock.reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

} // namespace macky::steps
