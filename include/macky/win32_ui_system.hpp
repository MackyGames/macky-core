#pragma once

// Host-side pieces of the USER32 / OLE32 / SHELL32 "system" shims (SystemParametersInfo,
// GetSystemMetrics, GUID strings, special folders), shared by the x86 shims
// (src/x86_recomp/x86_shims_ui_system.cpp) and the x64 ones (x64_shims_user32_windows.cpp,
// x64_shims_monitor_handle.cpp). Plain C++17 so tests can drive them without a guest. The clipboard
// lives in the window model (win32wnd::Clipboard, macky/win32_window.hpp).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace macky {

// ---- GetSystemMetrics ----
// Value Windows 10 reports at 96 dpi for `index`, with the screen-dependent entries taken from the
// given desktop size (SM_CXSCREEN, SM_CXVIRTUALSCREEN, work-area based ones...). Unknown indices
// give 0, as Windows does. The only metric table of the runtime: the x86 shim passes the virtual
// desktop (GetHostPrimaryDisplaySize), the x64 one the primary DXGI output (and overrides the
// multi-monitor entries 76..80), and the window model's frame insets read it too.
uint32_t GuestSystemMetric(uint32_t index, uint32_t screen_w, uint32_t screen_h);

// ---- GUID <-> string ----
// "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" (exactly 38 characters, braces mandatory, hex digits of
// either case) into the 16-byte little-endian GUID layout. False for anything else.
bool ParseGuidString(const std::u16string& text, uint8_t out[16]);
// Same layout back to the braced, upper-case form StringFromGUID2 writes (38 characters).
std::u16string FormatGuid(const uint8_t guid[16]);

// ---- Special folders (CSIDL) ----
// Guest-visible path for a CSIDL (flag bits above 0xFF are ignored). They are the virtual
// "C:\Users\macky\..." paths the VFS already maps (Documents goes to the game save root).
// False for a CSIDL Windows would not know.
bool GuestSpecialFolderPath(uint32_t csidl, std::string& out);

// ---- SystemParametersInfo ----
// One store and one implementation for the x86 (A and W) and x64 (W) shims. The host is a Mac:
// accessibility shortcuts (sticky / filter / toggle keys, access timeout) and the screen saver are
// only remembered (games switch the hotkeys off while they run and restore them on exit; macOS is
// never touched). Values are Windows 10 defaults.
struct GuestSpiSettings {
    uint32_t wheel_lines = 3;     // SPI_GETWHEELSCROLLLINES (macOS has no line count)
    uint32_t screensave = 1;      // SPI_GETSCREENSAVEACTIVE
    uint32_t sticky_flags = 0x1FEu;
    uint32_t filter_flags = 0x7Eu, filter_wait = 1000, filter_delay = 1000, filter_repeat = 500, filter_bounce = 0;
    uint32_t toggle_flags = 0x3Au;
    uint32_t access_flags = 0x2u, access_timeout = 300000;
};
void ResetGuestSpiSettings();

// Guest memory as the executor reaches it (pv and the structures it points to).
struct SpiMemory {
    std::function<bool(uint64_t va, void* out, size_t n)> read;
    std::function<bool(uint64_t va, const void* in, size_t n)> write;
};
struct SpiResult {
    bool ok = false;
    uint32_t error = 0;   // Win32 error for FALSE: ERROR_INVALID_PARAMETER (87) or ERROR_NOACCESS (998)
    bool unknown = false; // action not implemented (FALSE + ERROR_INVALID_PARAMETER, like Windows)
};
// SystemParametersInfo(action, param, pv). `work_area` is the desktop the executor reports
// (left, top, right, bottom; no taskbar or Dock reserved). `ptr64`: pointers inside structures are
// 8 bytes (SPI_GETHIGHCONTRAST lpszDefaultScheme).
SpiResult GuestSystemParametersInfo(uint32_t action, uint32_t param, uint64_t pv, const SpiMemory& mem,
                                    const int32_t work_area[4], bool ptr64);

} // namespace macky
