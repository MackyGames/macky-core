#include "macky/x64_recomp/x64_code_capture.hpp"

#include "macky/image_snapshot.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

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

} // namespace macky
