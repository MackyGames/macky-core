#pragma once

// xinput1_4.dll / xinput9_1_0.dll for PE32+ guests: XInputGetState and XInputGetCapabilities, the two exports
// AoMRT_s.exe names (0x1442b7378, 0x1442b7360, next to the xinput1_4 / 1_2 / 1_1 / 1_3 / 9_1_0 file names).
// No host controller is wired to x64 guests yet, so every slot answers what Windows answers for an empty one:
// ERROR_DEVICE_NOT_CONNECTED, with the caller's buffer untouched.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <string>

namespace macky {

namespace xinput {

inline constexpr uint32_t kErrorBadArguments = 160, kErrorDeviceNotConnected = 1167;
inline constexpr uint32_t kUserMaxCount = 4;   // XUSER_MAX_COUNT
inline constexpr uint32_t kFlagGamepad = 1;    // XINPUT_FLAG_GAMEPAD

// The XInput DLLs that ship in System32 since Windows 8 (1_1, 1_2 and 1_3 came with the DirectX redistributable).
inline bool IsInboxDll(const std::string& lower_dll) { return lower_dll == "xinput1_4.dll" || lower_dll == "xinput9_1_0.dll"; }

} // namespace xinput

void RegisterX64XinputShims(X64HybridExecutor& ex);

} // namespace macky
