#include "macky/job_gate.hpp"

#include <sys/sysctl.h>

#include <algorithm>

namespace macky {

uint64_t AvailableMemory() {
    uint64_t total = 0;
    int percent = 0;
    size_t n = sizeof total, m = sizeof percent;
    if (::sysctlbyname("hw.memsize", &total, &n, nullptr, 0) != 0) return UINT64_MAX;
    if (::sysctlbyname("kern.memorystatus_level", &percent, &m, nullptr, 0) != 0) return UINT64_MAX;
    return total / 100 * static_cast<uint64_t>(std::clamp(percent, 0, 100));
}

uint64_t JobGate::Need(uint64_t bytes) const { return o_.base + static_cast<uint64_t>(o_.per_byte * static_cast<double>(bytes)); }

bool JobGate::Fits(uint64_t need) {
    if (running_ == 0) return true;
    if (running_ >= o_.max_jobs) return false;
    const uint64_t now = o_.available();
    return now == UINT64_MAX || now >= need + promised_ / 2 + o_.margin;
}

uint64_t JobGate::Enter(uint64_t bytes) {
    std::unique_lock<std::mutex> hold(mu_);
    bool waited = false;
    while (!Fits(Need(bytes))) {
        waited |= running_ < o_.max_jobs;
        freed_.wait_for(hold, o_.retry);
    }
    waits_ += waited;
    const uint64_t reserved = Need(bytes);
    promised_ += reserved;
    peak_jobs_ = std::max(peak_jobs_, ++running_);
    return reserved;
}

void JobGate::Leave(uint64_t reserved, uint64_t bytes, uint64_t peak) {
    std::lock_guard<std::mutex> hold(mu_);
    promised_ -= reserved;
    --running_;
    // A small source says nothing about the price of a byte. The worst one seen counts: it is what makes a Mac swap.
    if (peak > o_.base && bytes >= 256 * 1024) {
        learned_ = std::max(learned_, static_cast<double>(peak - o_.base) / static_cast<double>(bytes));
        o_.per_byte = learned_;
    }
    freed_.notify_all();
}

} // namespace macky
