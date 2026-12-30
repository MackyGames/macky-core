#pragma once

// MessageBoxA/W for the guest: maps the Win32 uType to buttons / return IDs / icon, and shows a
// native modal dialog (NSAlert) on the host's main thread while the calling (emulator) thread waits.
//
// MACKY_MSGBOX=yes|no|ok|cancel|ask  (default ask). Anything but ask never opens UI: it returns the
// requested ID when that button exists for the uType, otherwise the default button, and logs it.
// Used by tests and unattended runs (--max-steps).
//
// The decoding / policy / text conversion are plain C++ (unit tested); only ShowNativeAlert needs AppKit.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

// Win32 MessageBox return IDs.
enum : int {
    kIdOk = 1, kIdCancel = 2, kIdAbort = 3, kIdRetry = 4, kIdIgnore = 5, kIdYes = 6, kIdNo = 7,
    kIdTryAgain = 10, kIdContinue = 11,
};

enum class MsgBoxIcon { None, Error, Question, Warning, Info };

struct MsgBoxButton {
    int id = kIdOk;
    std::string label = "OK";  // localized label (macky::L) shown on the Mac dialog
    bool destructive = false;  // styled as a destructive action (red) on the Mac dialog
};

struct MsgBoxSpec {
    std::vector<MsgBoxButton> buttons;  // Windows order, left to right
    size_t default_index = 0;           // MB_DEFBUTTON1..4 (clamped to the button count)
    int escape_id = 0;                  // ID returned by Esc / 0 when Esc does nothing
    MsgBoxIcon icon = MsgBoxIcon::None;
    bool topmost = false;               // MB_TOPMOST | MB_SYSTEMMODAL
};

MsgBoxSpec DecodeMessageBoxType(uint32_t utype);

// MACKY_MSGBOX value: ask (UI) or a fixed answer.
struct MsgBoxPolicy {
    bool ask = true;
    int wanted_id = 0;  // when !ask
};
MsgBoxPolicy ParseMsgBoxPolicy(const char* value);  // null/empty/"ask"/unknown -> ask
// The wanted ID if the spec has that button (cancel also accepts the escape ID), else the default button's ID.
int ResolveAutoMessageBox(const MsgBoxSpec& spec, int wanted_id);

// Guest text -> UTF-8. ANSI bytes use the guest code page (1252 here; others pass through as Latin-1).
std::string AnsiToUtf8(const std::string& bytes, uint32_t codepage = 1252);
std::string GuestUtf16ToUtf8(const std::u16string& s);

// Full flow used by the shims: policy from MACKY_MSGBOX (or `policy_override`), UI otherwise.
// Safe to call from any thread. Returns the Win32 ID.
int HostMessageBox(const std::string& text_utf8, const std::string& caption_utf8, uint32_t utype,
                   const char* policy_override = nullptr);

// The game's own app may answer some messages itself and say them on its screen: `fn` returns the Win32 ID, or 0 to
// show the dialog as usual. Called from the thread of the guest; set it before the guest runs, empty to remove it.
using MessageBoxFilter = std::function<int(const std::string& text_utf8, const std::string& caption_utf8, uint32_t utype)>;
void SetMessageBoxFilter(MessageBoxFilter fn);

// Native modal alert (host_dialog.mm). Blocks the caller until the user answers; runs the alert on
// the main thread. Returns the chosen button ID.
int ShowNativeAlert(const std::string& text_utf8, const std::string& caption_utf8, const MsgBoxSpec& spec);

// Same alert without blocking the caller: the host loop keeps running (it must be the main thread, the one
// that runs AppKit) and polls for the answer. While it is open the host should not call SDL_PollEvent (the
// modal session reads the events). Esc answers `spec.escape_id`; Return the default button. Where there is
// no AppKit app (headless tools) it answers at once with the default button.
class NativeAlertSession {
public:
    NativeAlertSession(const std::string& text_utf8, const std::string& caption_utf8, const MsgBoxSpec& spec);
    ~NativeAlertSession();
    NativeAlertSession(const NativeAlertSession&) = delete;
    NativeAlertSession& operator=(const NativeAlertSession&) = delete;
    int Poll();    // 0 while open, the chosen button ID once answered (stays the same afterwards)
    void Close();  // dismisses it without an answer (e.g. the game finished); Poll then returns 0
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace macky
