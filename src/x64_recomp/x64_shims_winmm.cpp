// winmm.dll multimedia timer shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_winmm.hpp"

#include <map>
#include <memory>
#include <mutex>

namespace macky {

namespace {

using R = X64CpuState;
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

struct State {
    std::mutex mu;
    std::map<uint32_t, uint32_t> periods; // period (ms) -> outstanding timeBeginPeriod calls
};

uint32_t TimeMs(X64HybridExecutor& e) { return static_cast<uint32_t>((e.VirtualMicros() / 1000) & 0xFFFFFFFFull); }

} // namespace

void RegisterX64WinmmShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    auto st = std::make_shared<State>();

    // MMRESULT timeBeginPeriod(UINT uPeriod): [1, 1000000], counted per period.
    reg("timeBeginPeriod", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t p = static_cast<uint32_t>(e.Arg(0));
        if (p < winmm::kPeriodMin || p > winmm::kPeriodMax) { Ret(cpu, winmm::kTimerrNoCandidate); return true; }
        std::lock_guard<std::mutex> lk(st->mu);
        ++st->periods[p];
        Ret(cpu, winmm::kTimerrNoError);
        return true;
    });
    // MMRESULT timeEndPeriod(UINT uPeriod): must match an outstanding timeBeginPeriod of the same period.
    reg("timeEndPeriod", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t p = static_cast<uint32_t>(e.Arg(0));
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->periods.find(p);
        if (p < winmm::kPeriodMin || p > winmm::kPeriodMax || it == st->periods.end()) { Ret(cpu, winmm::kTimerrNoCandidate); return true; }
        if (--it->second == 0) st->periods.erase(it);
        Ret(cpu, winmm::kTimerrNoError);
        return true;
    });
    // DWORD timeGetTime(void): milliseconds on the virtual clock (same base as GetTickCount).
    reg("timeGetTime", [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, TimeMs(e)); return true; });
    // MMRESULT timeGetDevCaps(LPTIMECAPS ptc, UINT cbtc)
    reg("timeGetDevCaps", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t ptc = e.Arg(0);
        const uint32_t cb = static_cast<uint32_t>(e.Arg(1));
        if (!ptc) { Ret(cpu, winmm::kTimerrNoCandidate); return true; }
        if (cb < winmm::kSizeofTimeCaps) { Ret(cpu, winmm::kTimerrStruct); return true; }
        if (!e.WriteU32(ptc, winmm::kPeriodMin) || !e.WriteU32(ptc + 4, winmm::kPeriodMax)) { Ret(cpu, winmm::kTimerrNoCandidate); return true; }
        Ret(cpu, winmm::kTimerrNoError);
        return true;
    });
    // MMRESULT timeGetSystemTime(LPMMTIME pmmt, UINT cbmmt): TIME_MS and the same milliseconds as timeGetTime.
    reg("timeGetSystemTime", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const uint32_t cb = static_cast<uint32_t>(e.Arg(1));
        if (!p || cb < winmm::kSizeofMmTime) { Ret(cpu, winmm::kTimerrStruct); return true; }
        if (!e.WriteU32(p, winmm::kTimeMs) || !e.WriteU32(p + 4, TimeMs(e))) { Ret(cpu, winmm::kTimerrNoCandidate); return true; }
        Ret(cpu, winmm::kTimerrNoError);
        return true;
    });
}

} // namespace macky
