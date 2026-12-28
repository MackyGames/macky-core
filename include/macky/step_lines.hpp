// How a helper tells its launcher (or MackyStore) what it is doing: one JSON object per line on stdout. The
// same lines for every game, so nothing here may name a game or a CPU:
//   {"step":"copy","state":"running","done":1048576,"total":14000000000,"detail":"Base/a.package"}
//   {"step":"copy","state":"failed","error":"no_space"}        "error" is a stable code, never text for people
//   {"step":"copy","state":"cancelled"}   {"step":"copy","state":"done"}
//   {"result":"copy_found", ...}                               an answer, with the fields of that answer
// `total` appears only when it is a real count. Whoever draws the bar shows 100 % on "done", not before.
#pragma once

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace macky::steps {

// A JSON string with its quotes. Bytes that are not UTF-8 become U+FFFD, so a line always parses.
std::string Quote(const std::string& text);

// One object, built field by field in order.
class Object {
public:
    Object& Text(const std::string& key, const std::string& value);
    Object& Number(const std::string& key, uint64_t value);
    Object& Flag(const std::string& key, bool value);
    Object& List(const std::string& key, const std::vector<std::string>& values);
    std::string Json() const { return "{" + body_ + "}"; }
private:
    Object& Raw(const std::string& key, const std::string& json);
    std::string body_;
};

// The four lines of a step, for whoever has to keep or repeat them.
Object RunningLine(const std::string& step, uint64_t done = 0, uint64_t total = 0, const std::string& detail = "");
Object DoneLine(const std::string& step, const std::string& detail = "");  // detail: done, but something was left out
Object CancelledLine(const std::string& step);
Object FailedLine(const std::string& step, const std::string& error, const std::string& detail = "");

class Writer {
public:
    explicit Writer(std::FILE* out = stdout) : out_(out) {}
    void Running(const std::string& step, uint64_t done = 0, uint64_t total = 0, const std::string& detail = "");
    void Done(const std::string& step);
    void Cancelled(const std::string& step);
    void Failed(const std::string& step, const std::string& error, const std::string& detail = "");
    void Line(const Object& object) { Raw(object.Json()); }
    void Raw(const std::string& json);  // whole line and flushed; any thread
private:
    std::FILE* out_;
    std::mutex mutex_;
};

// One preparation at a time per game: held until destroyed or the process ends, a crash included.
class Lock {
public:
    explicit Lock(const std::string& path);
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    bool Held() const { return fd_ >= 0; }
    static int Holder(const std::string& path);  // process that took it last (0 = unknown); only true while it is held
private:
    int fd_ = -1;
};

// Ends the work cleanly on SIGTERM or SIGINT (Pause, Cancel, quit): the steps ask StopRequested() and return.
void InstallStopSignals();
bool StopRequested();

} // namespace macky::steps
