#include "macky/step_lines.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <atomic>
#include <csignal>

namespace macky::steps {
namespace {

std::atomic<bool> g_stop{false};
static_assert(std::atomic<bool>::is_always_lock_free, "used in a signal handler");

// Length of the valid UTF-8 sequence at `i`, 0 when there is none.
size_t SequenceAt(const std::string& s, size_t i) {
    const auto at = [&](size_t k) { return static_cast<unsigned char>(k < s.size() ? s[k] : 0); };
    const unsigned char c = at(i);
    if (c < 0x80) return 1;
    const size_t n = c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    for (size_t k = 1; k < n; ++k)
        if ((at(i + k) & 0xC0) != 0x80) return 0;
    const unsigned char second = at(i + 1);
    if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F) || (c == 0xF0 && second < 0x90) || (c == 0xF4 && second > 0x8F)) return 0;
    return n;
}

} // namespace

std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (size_t i = 0; i < text.size();) {
        const size_t n = SequenceAt(text, i);
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (n == 0) {
            out += "\\ufffd";
        } else if (c == '"' || c == '\\') {
            out += '\\';
            out += text[i];
        } else if (c < 0x20) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\u%04x", c);
            out += hex;
        } else {
            out.append(text, i, n);
        }
        i += n ? n : 1;
    }
    return out + "\"";
}

Object& Object::Raw(const std::string& key, const std::string& json) {
    if (!body_.empty()) body_ += ",";
    body_ += Quote(key) + ":" + json;
    return *this;
}
Object& Object::Text(const std::string& key, const std::string& value) { return Raw(key, Quote(value)); }
Object& Object::Number(const std::string& key, uint64_t value) { return Raw(key, std::to_string(value)); }
Object& Object::Flag(const std::string& key, bool value) { return Raw(key, value ? "true" : "false"); }
Object& Object::List(const std::string& key, const std::vector<std::string>& values) {
    std::string json = "[";
    for (const auto& v : values) json += (json.size() > 1 ? "," : "") + Quote(v);
    return Raw(key, json + "]");
}

Object RunningLine(const std::string& step, uint64_t done, uint64_t total, const std::string& detail) {
    Object o;
    o.Text("step", step).Text("state", "running");
    if (total) o.Number("done", done).Number("total", total);
    if (!detail.empty()) o.Text("detail", detail);
    return o;
}
Object DoneLine(const std::string& step, const std::string& detail) {
    Object o;
    o.Text("step", step).Text("state", "done");
    if (!detail.empty()) o.Text("detail", detail);
    return o;
}
Object CancelledLine(const std::string& step) { return Object().Text("step", step).Text("state", "cancelled"); }
Object FailedLine(const std::string& step, const std::string& error, const std::string& detail) {
    Object o;
    o.Text("step", step).Text("state", "failed").Text("error", error);
    if (!detail.empty()) o.Text("detail", detail);
    return o;
}

void Writer::Raw(const std::string& json) {
    const std::string line = json + "\n";
    std::lock_guard<std::mutex> hold(mutex_);
    std::fwrite(line.data(), 1, line.size(), out_);
    std::fflush(out_);
}
void Writer::Running(const std::string& step, uint64_t done, uint64_t total, const std::string& detail) { Line(RunningLine(step, done, total, detail)); }
void Writer::Done(const std::string& step) { Line(DoneLine(step)); }
void Writer::Cancelled(const std::string& step) { Line(CancelledLine(step)); }
void Writer::Failed(const std::string& step, const std::string& error, const std::string& detail) { Line(FailedLine(step, error, detail)); }

Lock::Lock(const std::string& path) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (fd_ >= 0) {
        const std::string pid = std::to_string(::getpid()) + "\n";
        if (::ftruncate(fd_, 0) == 0) (void)!::pwrite(fd_, pid.data(), pid.size(), 0);
    }
}
int Lock::Holder(const std::string& path) {
    int pid = 0;
    if (std::FILE* f = std::fopen(path.c_str(), "r")) {
        if (std::fscanf(f, "%d", &pid) != 1) pid = 0;
        std::fclose(f);
    }
    return pid;
}
Lock::~Lock() {
    if (fd_ >= 0) ::close(fd_);  // the file stays: deleting it would let two holders lock different files
}

void InstallStopSignals() {
    for (int s : {SIGTERM, SIGINT}) std::signal(s, [](int) { g_stop.store(true); });
    std::signal(SIGPIPE, [](int) { g_stop.store(true); });  // the launcher went away
}
bool StopRequested() { return g_stop.load(); }

} // namespace macky::steps
