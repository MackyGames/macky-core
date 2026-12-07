#include "macky/dev_console_x64.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

namespace macky::devconsole {

ProbeSample ProbeFromX64State(const X64LiveState& s) {
    ProbeSample p;
    p.active = s.running;
    p.steps = s.steps;
    p.last_pc = s.rip;
    p.has_pc = s.rip != 0;
    p.arch = Arch::kX64;
    p.guest_threads = s.guest_threads;
    p.native_calls = 0;  // the x64 executor has no lifted ARM64 module yet
    return p;
}

std::function<ProbeSample()> MakeX64Probe(const X64HybridExecutor& exec, const std::atomic<bool>* running) {
    const X64HybridExecutor* e = &exec;
    return [e, running]() {
        X64LiveState s;
        s.running = running ? running->load(std::memory_order_relaxed) : true;
        // ProbeLive: relaxed atomic reads, safe from the UI thread while guest threads run.
        const X64HybridExecutor::ProbeSnapshot live = e->ProbeLive();
        s.steps = live.total_steps;
        s.rip = live.last_rip;
        s.guest_threads = live.live_threads;
        return ProbeFromX64State(s);
    };
}

}  // namespace macky::devconsole
