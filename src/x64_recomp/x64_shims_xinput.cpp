// XInput shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_xinput.hpp"

namespace macky {

void RegisterX64XinputShims(X64HybridExecutor& ex) {
    // DWORD XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState)
    ex.RegisterImport("XInputGetState", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const bool bad = static_cast<uint32_t>(e.Arg(0)) >= xinput::kUserMaxCount || !e.Arg(1);
        cpu.gpr[X64CpuState::RAX] = bad ? xinput::kErrorBadArguments : xinput::kErrorDeviceNotConnected;
        return true;
    });
    // DWORD XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, XINPUT_CAPABILITIES* pCapabilities)
    ex.RegisterImport("XInputGetCapabilities", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        const bool bad = static_cast<uint32_t>(e.Arg(0)) >= xinput::kUserMaxCount || !e.Arg(2) ||
                         (flags & ~xinput::kFlagGamepad) != 0;
        cpu.gpr[X64CpuState::RAX] = bad ? xinput::kErrorBadArguments : xinput::kErrorDeviceNotConnected;
        return true;
    });
}

} // namespace macky
