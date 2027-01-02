#pragma once

// Capturing by itself the code a protected x64 game decrypts while it starts (image_snapshot.hpp says why it is
// needed and where it may live). The game's own start and its licence check run as they are; this only looks.
//
// When is it complete? Never a fixed number of steps: the game must have reached the point its host names (its first
// picture) and, after it, the amount of decrypted code must have stopped growing. Only then is the run stopped and
// the file written, whole or not at all. A capture that was cut short leaves nothing behind.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <ios>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace macky {

class Pe64Image;
class X64HybridExecutor;

// The rule, apart from the game: fed with one look after another.
class CaptureProgress {
public:
    struct Options {
        std::chrono::milliseconds settle{20000};  // how long nothing new may appear after the milestone
        double tolerance = 0.001;         // growth that still counts as nothing: code that decrypts itself on every run
        uint64_t least_bytes = 1;         // less than this is not a decrypted game
    };
    explicit CaptureProgress(Options o) : o_(o) {}
    // `bytes`: code that differs from the file. True once it is complete.
    bool Look(std::chrono::steady_clock::time_point now, uint64_t bytes, bool milestone);
    uint64_t Bytes() const { return bytes_; }

private:
    Options o_;
    uint64_t bytes_ = 0, base_ = 0;
    bool counting_ = false;
    std::chrono::steady_clock::time_point since_{};
};

class X64CodeCapture {
public:
    struct Options {
        std::string path;                 // where the snapshot goes
        CaptureProgress::Options rule;
        std::chrono::milliseconds every{2000};
        std::function<void(uint64_t bytes, bool milestone)> on_look;  // for the step's line
        std::function<bool()> stop;       // Pause, Cancel: ends the run without a file
    };
    // Looks at `ex` from its own thread until it is complete, then asks it to stop. `file` is the exe it loaded.
    X64CodeCapture(X64HybridExecutor& ex, const Pe64Image& file, Options options);
    ~X64CodeCapture();
    void Milestone() { milestone_ = true; }  // any thread
    // After the run ended. True: the snapshot is written. `error`: "stopped", "incomplete" or why it cannot be written.
    bool Finish(std::string* error);

private:
    void Watch();
    X64HybridExecutor& ex_;
    const Pe64Image& file_;
    Options o_;
    std::atomic<bool> milestone_{false}, end_{false}, complete_{false}, stopped_{false};
    std::thread thread_;
};

// Turns `[capture] <secs> s: <bytes> bytes[, drawn]` lines from a capture run into a monotonic 0..98 percent.
class CaptureLogProgress {
public:
    struct Options {
        uint64_t expected_bytes = 40'000'000;
        double settle_seconds = 20.0;
    };
    CaptureLogProgress() = default;
    explicit CaptureLogProgress(Options o) : o_(o) {}
    // Parses one log line; returns true when percent() increased.
    bool FeedLine(std::string_view line);
    // Reads newly completed lines from log_path since the last poll; returns true when percent() increased.
    bool PollFile(const std::string& log_path);
    int percent() const { return percent_; }

private:
    Options o_;
    std::streamoff offset_ = 0;
    double drawn_since_ = -1.0;
    int percent_ = 0;
};

} // namespace macky
