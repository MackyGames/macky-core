// Dev console probe for x64 guests (X64HybridExecutor). Kept apart from dev_console.hpp so that
// header knows nothing about any executor.
#pragma once

#include "macky/dev_console.hpp"

#include <atomic>
#include <functional>

namespace macky {
class X64HybridExecutor;
}

namespace macky::devconsole {

// What a monitor can read from an x64 executor from another thread. Plain numbers so the mapping
// to ProbeSample is testable without an executor.
struct X64LiveState {
    bool running = false;          // the run loop exists and has not ended
    uint64_t steps = 0;
    uint64_t rip = 0;              // 0 = unknown
    uint32_t guest_threads = 0;    // live guest threads
};

ProbeSample ProbeFromX64State(const X64LiveState& s);

// Reads the live numbers of `exec` (must outlive the probe). `running` is the host's flag for "the
// emulation thread is inside Run": the executor itself does not say.
//
// TODO(x64 threads): StepsExecuted() and Cpu().rip are plain fields written by the emulation
// thread, so these reads are a benign data race and may be stale (the interpreter can keep them in
// registers between yields). It can raise a false "possibly hung". Replace with the atomic
// X64HybridExecutor::ProbeLive() that dev_console needs (see the report of this change):
//   struct LiveProbe { uint64_t steps; uint64_t rip; uint32_t guest_threads; };
//   LiveProbe ProbeLive() const;   // relaxed atomic loads, the same as the x86 executor has
std::function<ProbeSample()> MakeX64Probe(const X64HybridExecutor& exec, const std::atomic<bool>* running);

}  // namespace macky::devconsole
