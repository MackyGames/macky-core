#pragma once

// Host-side pieces of the USER32 / OLE32 / SHELL32 "system" shims (SystemParametersInfo,
// GetSystemMetrics, clipboard, GUID strings, special folders). Plain C++17 so tests can drive them
// without a guest; the import handlers that expose them to the game live in
// src/x86_recomp/x86_shims_ui_system.cpp.

#include <cstdint>
#include <memory>
#include <string>

namespace macky {

// ---- GetSystemMetrics ----
// Value Windows 10 reports at 96 dpi for `index`, with the screen-dependent entries taken from the
// given desktop size (SM_CXSCREEN, SM_CXVIRTUALSCREEN, work-area based ones...). Unknown indices
// give 0, as Windows does.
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

// ---- Host clipboard ----
// Text clipboard under the Win32 clipboard shims. The default is the macOS general pasteboard;
// tests install their own so the user's real clipboard is never touched.
class HostClipboard {
public:
    virtual ~HostClipboard() = default;
    virtual bool GetText(std::string& utf8) = 0; // false when there is no text
    virtual void SetText(const std::string& utf8) = 0; // replaces the whole contents
    virtual void Clear() = 0;
    virtual int64_t ChangeCount() = 0; // grows on every change, by anyone
};

// The macOS general pasteboard (NSPasteboard.generalPasteboard).
std::shared_ptr<HostClipboard> MakeGeneralClipboard();
// A private pasteboard that nobody else can see (NSPasteboard pasteboardWithUniqueName), released
// when the object dies. For tests.
std::shared_ptr<HostClipboard> MakePrivateClipboard();

// Replaces the clipboard the shims use; null restores the general pasteboard.
void SetHostClipboard(std::shared_ptr<HostClipboard> clipboard);
std::shared_ptr<HostClipboard> GetHostClipboard();

} // namespace macky
