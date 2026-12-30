// How many compile jobs fit in memory right now. The number of cores only says how many could run: a Mac with 16 GB
// must finish without swapping, so a job starts only if what is free, minus half of what the running ones need (they
// started at different times: the other half is already in use), leaves its need plus a margin (Longshot does the same: docs/longshot-estudio.md, 2.2). One job always runs, so a
// full Mac is slow but never stuck. The need of a job is learned from the ones that already ended.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>

namespace macky {

// What macOS could give without swapping: its own free percentage of the memory of this Mac.
uint64_t AvailableMemory();

class JobGate {
public:
    struct Options {
        unsigned max_jobs = 1;
        uint64_t margin = 1536ull << 20;
        uint64_t base = 160ull << 20;    // clang with an empty source
        double per_byte = 60.0;          // memory per byte of source, until a job ends and says better
        std::function<uint64_t()> available = AvailableMemory;
        std::chrono::milliseconds retry{500};  // memory freed by other apps tells nobody
    };
    explicit JobGate(Options options) : o_(std::move(options)) {}

    uint64_t Enter(uint64_t source_bytes);  // waits for its turn; what it returns goes back in Leave
    void Leave(uint64_t reserved, uint64_t source_bytes, uint64_t peak_bytes);  // peak 0 = not known
    unsigned Peak() const { return peak_jobs_; }     // most jobs at once
    uint64_t Waits() const { return waits_; }        // jobs that had to wait for memory
    uint64_t Need(uint64_t source_bytes) const;

private:
    bool Fits(uint64_t need);
    Options o_;
    mutable std::mutex mu_;
    std::condition_variable freed_;
    unsigned running_ = 0, peak_jobs_ = 0;
    uint64_t waits_ = 0, promised_ = 0;  // promised: needs of the running jobs
    double learned_ = 0;                 // the most memory per byte seen
};

} // namespace macky
