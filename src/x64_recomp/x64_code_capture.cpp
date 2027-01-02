#include "macky/x64_recomp/x64_code_capture.hpp"

#include "macky/image_snapshot.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>

namespace macky {

bool CaptureProgress::Look(std::chrono::steady_clock::time_point now, uint64_t bytes, bool milestone) {
    bytes_ = bytes;
    if (!milestone || bytes < o_.least_bytes) {
        counting_ = false;
        return false;
    }
    const uint64_t apart = bytes > base_ ? bytes - base_ : base_ - bytes;
    if (!counting_ || static_cast<double>(apart) > o_.tolerance * static_cast<double>(base_)) {
        counting_ = true;
        base_ = bytes;
        since_ = now;
    }
    return now - since_ >= o_.settle;
}

X64CodeCapture::X64CodeCapture(X64HybridExecutor& ex, const Pe64Image& file, Options options) : ex_(ex), file_(file), o_(std::move(options)) {
    thread_ = std::thread([this] { Watch(); });
}
X64CodeCapture::~X64CodeCapture() {
    end_ = true;
    if (thread_.joinable()) thread_.join();
}

void X64CodeCapture::Watch() {
    CaptureProgress rule(o_.rule);
    auto next = std::chrono::steady_clock::now() + o_.every;
    while (!end_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (o_.stop && o_.stop()) {
            stopped_ = true;
            return ex_.RequestStop();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < next) continue;
        next = now + o_.every;
        // Read while the game writes: this is only a count, the snapshot itself is taken once the run has ended.
        const uint64_t bytes = ex_.ChangedCodeBytes(file_);
        if (o_.on_look) o_.on_look(bytes, milestone_);
        if (rule.Look(now, bytes, milestone_)) {
            complete_ = true;
            return ex_.RequestStop();
        }
    }
}

bool X64CodeCapture::Finish(std::string* error) {
    end_ = true;
    if (thread_.joinable()) thread_.join();
    std::string why;
    ImageSnapshot snap;
    if (stopped_) why = "stopped";
    else if (!complete_) why = "incomplete";
    else if (ex_.ChangedCodeSnapshot(file_, snap, why) && WriteImageSnapshot(o_.path, snap, &why)) return true;
    if (error) *error = why;
    return false;
}

bool CaptureLogProgress::FeedLine(std::string_view line) {
    if (line.size() < 10 || line.compare(0, 10, "[capture] ") != 0) return false;
    const std::string s(line);
    double secs = 0.0;
    unsigned long long bytes = 0;
    int consumed = 0;
    if (std::sscanf(s.c_str(), "[capture] %lf s: %llu bytes%n", &secs, &bytes, &consumed) != 2 || consumed <= 0)
        return false;
    const bool drawn = s.compare(static_cast<size_t>(consumed), 7, ", drawn") == 0;
    int candidate = 0;
    if (drawn) {
        if (drawn_since_ < 0.0) drawn_since_ = secs;
        const double settle = o_.settle_seconds > 0.0 ? std::clamp((secs - drawn_since_) / o_.settle_seconds, 0.0, 1.0) : 1.0;
        candidate = 80 + static_cast<int>(settle * 18.0);
    } else if (bytes > 0 && o_.expected_bytes > 0) {
        const double ratio = std::clamp(static_cast<double>(bytes) / static_cast<double>(o_.expected_bytes), 0.0, 1.0);
        candidate = std::clamp(static_cast<int>(ratio * 80.0), 1, 80);
    }
    if (candidate <= percent_) return false;
    percent_ = candidate;
    return true;
}

bool CaptureLogProgress::PollFile(const std::string& log_path) {
    std::ifstream in(log_path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= offset_) return false;
    in.seekg(offset_, std::ios::beg);
    std::string chunk(static_cast<size_t>(size - offset_), '\0');
    if (!in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()))) return false;
    const size_t last_nl = chunk.rfind('\n');
    if (last_nl == std::string::npos) return false;
    offset_ += static_cast<std::streamoff>(last_nl + 1);
    const int before = percent_;
    size_t pos = 0;
    while (pos <= last_nl) {
        const size_t nl = chunk.find('\n', pos);
        FeedLine(std::string_view(chunk.data() + pos, nl - pos));
        pos = nl + 1;
    }
    return percent_ > before;
}

} // namespace macky
