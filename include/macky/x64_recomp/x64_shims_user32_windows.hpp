#pragma once

#include "macky/win32_window.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace macky {

/**
 * USER32 windows, messages, input, cursor, clipboard and MessageBox for PE32+ guests, on the
 * window model shared with the x86 executor (macky/win32_window.hpp). Registered by
 * RegisterX64CrtAndKernelBaseShims; the game host then takes X64WindowingOf(ex) to plug in.
 *
 * Covered imports (AoMRT_s.exe set): RegisterClass(Ex)W, UnregisterClassW, CreateWindowExW (sends
 * WM_NCCREATE / WM_CREATE with a CREATESTRUCTW, then WM_SIZE / WM_MOVE, and shows a WS_VISIBLE
 * window), DestroyWindow (WM_DESTROY / WM_NCDESTROY, children first), DefWindowProcW, ShowWindow,
 * UpdateWindow, InvalidateRect, BeginPaint, EndPaint, GetDC, ReleaseDC, MoveWindow, SetWindowPos,
 * Get/SetWindowLong(Ptr)W, Get/SetWindowPlacement, Get/SetWindowTextW, IsWindow, IsWindowUnicode,
 * IsChild, IsWindowVisible, IsWindowEnabled, IsZoomed, GetParent, GetAncestor, GetWindow, GetShellWindow,
 * GetWindowThreadProcessId, GetWindowTextA, GetWindowTextLengthA/W, CallWindowProcA/W, EnableWindow, BringWindowToTop, FindWindowW, FlashWindowEx, GetLastActivePopup,
 * GetMenu, DestroyMenu, GetScrollPos, SetLayeredWindowAttributes, WindowFromPoint; the message loop
 * (GetMessageW, PeekMessageW, DispatchMessageW, TranslateMessage, PostMessageA/W,
 * PostThreadMessageW, PostQuitMessage, SendMessageA/W); activation, focus and capture; keyboard
 * (GetAsyncKeyState, GetKeyState, MapVirtualKeyA/W, GetKeyNameTextW, GetKeyboardLayout(List),
 * SendInput, TrackMouseEvent, GetDoubleClickTime, GetCaretBlinkTime, MessageBeep); cursor
 * (GetCursorPos, SetCursorPos, ShowCursor, ClipCursor, LoadCursorW, LoadIconW, SetCursor,
 * DestroyCursor, CreateIconFromResourceEx); clipboard (Open/Close/EmptyClipboard,
 * Get/SetClipboardData, IsClipboardFormatAvailable, with kernel32 GlobalAlloc / GlobalLock /
 * GlobalUnlock / GlobalFree / GlobalSize / GlobalReAlloc as fixed blocks); MessageBoxA/W
 * (host_dialog); SystemParametersInfoW; GetProcessWindowStation, GetUserObjectInformationW;
 * advapi32 LookupAccountNameW and ConvertSidToStringSidW.
 * Dialog boxes from templates (DialogBox(Indirect)ParamW, GetDlgItem, SetDlgItemTextW,
 * SendDlgItemMessageW, EndDialog) fail as Windows does for a missing template / control and are
 * logged once ("[x64 user32] pending").
 *
 * Threads: the caller's thread id is TEB.ClientId.UniqueThread (gs:[0x48]), what
 * GetCurrentThreadId returns, so every guest thread gets its own queue. SendMessage to a window
 * of another thread is queued for its owner, which runs it inside its next GetMessage /
 * PeekMessage. With SetThreadsRunConcurrently(true) (guest threads on native host threads) the
 * sender waits for the result, running the messages sent to itself meanwhile; without it (today's
 * single-threaded executor) the sender cannot wait and gets 0 (logged once).
 */
class X64Windowing {
public:
    // First HWND handed out (GetDesktopWindow is 0x10010 and HMONITORs are 0x10001+).
    static constexpr uint64_t kFirstHwnd = 0x00030010u;
    static constexpr uint64_t kDesktopHwnd = 0x00010010u;
    // GetShellWindow (Progman): a window of the shell process, which is not the guest (GetWindowThreadProcessId).
    static constexpr uint64_t kShellHwnd = 0x00010020u;
    static constexpr uint32_t kShellProcessId = 0x0A38, kShellThreadId = 0x0A3C;

    win32wnd::WindowManager windows{kFirstHwnd, 0x10u};
    win32wnd::HostInput input;     // host -> guest input (any host thread)
    win32wnd::CursorModel cursor;
    win32wnd::Clipboard clipboard;

    // Host window hooks: create / move / show / destroy (and title, style, cursor warp and clip,
    // clipboard text). Without them every window is headless.
    void SetHost(win32wnd::HostWindowHooks hooks);
    // Caps / Num / Scroll lock as the host reports them (async and every thread's sync table).
    void SetKeyToggle(uint32_t vk, bool on);
    // Activation of the host app (WM_ACTIVATEAPP is also accepted through input.Post).
    void SetAppActive(bool active);
    // The player resized the host window: `hwnd` gets a client area of cw x ch pixels the next time its thread looks for a
    // message, with what a drag of the border sends on Windows (WM_ENTERSIZEMOVE, WM_SIZE, WM_EXITSIZEMOVE). Any host
    // thread; the last size wins. The host's `move` hook is not called: the window already has that size.
    void ResizeClient(uint64_t hwnd, int32_t cw, int32_t ch);
    struct HostResize {
        uint64_t hwnd = 0;
        int32_t cw = 0, ch = 0;
    };
    bool TakeHostResize(uint32_t tid, HostResize* out);   // the pending one, when `tid` owns its window
    // CAMetalLayer of a HWND (or of its top-level window): X64D3d12BridgeConfig::layer_for_hwnd.
    void* LayerForHwnd(uint64_t hwnd) { return windows.LayerForHwnd(hwnd); }
    // Window rectangle in screen pixels (X64WindowRectFn); false for an unknown HWND.
    bool WindowRect(uint64_t hwnd, int32_t rect[4]);
    // Client rectangle in screen pixels; false for an unknown HWND.
    bool ClientScreenRect(uint64_t hwnd, int32_t rect[4]);
    // Guest threads run on native host threads: cross-thread SendMessage waits for the owner.
    void SetThreadsRunConcurrently(bool on);
    bool ThreadsRunConcurrently();

    // Grows each time a thread that owns a visible window looks for its next message (Peek/GetMessage):
    // the host reads it to tell a guest that still pumps messages from one that is hung or loading.
    uint64_t MessagePumpCount() const { return msg_pump_count_.load(std::memory_order_relaxed); }
    void NoteMessagePump() { msg_pump_count_.fetch_add(1, std::memory_order_relaxed); }

    // In-process message hooks, what a WH_GETMESSAGE hook of a system DLL sees: each runs on the
    // guest thread inside GetMessageW / PeekMessageW(PM_REMOVE), right before the message is
    // copied to the guest's MSG (the guest still gets it). Only messages taken off the queue are
    // shown, so a PeekMessage(PM_NOREMOVE) followed by GetMessage reports the message once. DXGI's
    // Alt+Enter handling (IDXGIFactory::MakeWindowAssociation) uses one. A hook must not run guest
    // code. Returns an id for RemoveGetMessageHook.
    using GetMessageHook = std::function<void(X64HybridExecutor& e, uint32_t tid, const win32wnd::Message& m)>;
    uint64_t AddGetMessageHook(GetMessageHook hook);
    void RemoveGetMessageHook(uint64_t id);
    void RunGetMessageHooks(X64HybridExecutor& e, uint32_t tid, const win32wnd::Message& m);

private:
    friend struct X64WindowingAccess;
    std::mutex mu_;
    HostResize resize_;
    std::atomic<bool> resize_pending_{false};
    std::vector<std::pair<uint64_t, GetMessageHook>> msg_hooks_;
    uint64_t next_msg_hook_ = 1;
    bool concurrent_ = false;
    std::atomic<uint64_t> msg_pump_count_{0};
};

// Registers the imports above on `ex` (replacing earlier registrations of the same names) and
// returns the state; X64WindowingOf(ex) returns it later (nullptr before registration).
std::shared_ptr<X64Windowing> RegisterX64User32WindowShims(X64HybridExecutor& ex);
std::shared_ptr<X64Windowing> X64WindowingOf(const X64HybridExecutor& ex);

} // namespace macky
