#pragma once
// USER32 window model shared by the x86 and x64 executors: window classes, HWNDs, per-thread
// message queues (posted, sent, quit, input-synchronized key state), timers, activation / focus /
// capture, host input (keyboard, mouse, async key state), cursor display state and the clipboard.
//
// Nothing here runs guest code. A window procedure is guest code and each executor calls it its
// own way (x86: continuation CallGuest; x64: synchronous CallGuest), so the manager hands back the
// messages to send and the adapters make the calls, outside any lock.
//
// Threads, as in Windows:
//  - every guest thread (its GetCurrentThreadId) has its own queue; GetMessage / PeekMessage read
//    the caller's queue; PostThreadMessage targets one thread; PostMessage goes to the queue of the
//    thread that created the window;
//  - SendMessage to a window of another thread is queued as a "sent message" for the owner, which
//    runs it inside its next GetMessage / PeekMessage; the sender waits for the result (SentMessage).
// Every member is guarded by one mutex, so guest threads that are native host threads can share it.
//
// Host input (HostInput) is posted from the host's event thread and routed, when a guest thread
// reads its queue, to the thread that owns the target window (keyboard: the focus window; mouse:
// the capture window, else the active / first visible top-level window).

#include "macky/host_cursor.hpp"
#include "macky/win32_keyboard.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky::win32wnd {

// ---- Constants (winuser.h) ----------------------------------------------------------------------
constexpr uint32_t WM_NULL = 0x0000, WM_CREATE = 0x0001, WM_DESTROY = 0x0002, WM_MOVE = 0x0003, WM_SIZE = 0x0005,
                   WM_ACTIVATE = 0x0006, WM_SETFOCUS = 0x0007, WM_KILLFOCUS = 0x0008, WM_ENABLE = 0x000A,
                   WM_SETTEXT = 0x000C, WM_GETTEXT = 0x000D, WM_GETTEXTLENGTH = 0x000E, WM_PAINT = 0x000F,
                   WM_CLOSE = 0x0010, WM_QUIT = 0x0012, WM_ERASEBKGND = 0x0014, WM_SHOWWINDOW = 0x0018,
                   WM_ACTIVATEAPP = 0x001C, WM_SETCURSOR = 0x0020, WM_GETMINMAXINFO = 0x0024,
                   WM_NCCREATE = 0x0081, WM_NCDESTROY = 0x0082, WM_NCCALCSIZE = 0x0083, WM_NCHITTEST = 0x0084,
                   WM_NCACTIVATE = 0x0086, WM_KEYFIRST = 0x0100, WM_KEYDOWN = 0x0100, WM_KEYUP = 0x0101,
                   WM_CHAR = 0x0102, WM_SYSKEYDOWN = 0x0104, WM_SYSKEYUP = 0x0105, WM_SYSCHAR = 0x0106,
                   WM_KEYLAST = 0x0109, WM_SYSCOMMAND = 0x0112, WM_TIMER = 0x0113, WM_MOUSEFIRST = 0x0200,
                   WM_MOUSEMOVE = 0x0200, WM_LBUTTONDOWN = 0x0201, WM_LBUTTONUP = 0x0202, WM_RBUTTONDOWN = 0x0204,
                   WM_RBUTTONUP = 0x0205, WM_MBUTTONDOWN = 0x0207, WM_MBUTTONUP = 0x0208, WM_MOUSEWHEEL = 0x020A,
                   WM_XBUTTONDOWN = 0x020B, WM_XBUTTONUP = 0x020C, WM_MOUSEHWHEEL = 0x020E, WM_MOUSELAST = 0x020E,
                   WM_CAPTURECHANGED = 0x0215, WM_MOUSEHOVER = 0x02A1, WM_MOUSELEAVE = 0x02A3, WM_USER = 0x0400,
                   WM_LBUTTONDBLCLK = 0x0203, WM_RBUTTONDBLCLK = 0x0206, WM_MBUTTONDBLCLK = 0x0209;
constexpr uint32_t WM_QUERYENDSESSION = 0x0011, WM_QUERYOPEN = 0x0013, WM_MOUSEACTIVATE = 0x0021,
                   WM_ENTERSIZEMOVE = 0x0231, WM_EXITSIZEMOVE = 0x0232,
                   WM_WINDOWPOSCHANGING = 0x0046, WM_WINDOWPOSCHANGED = 0x0047, WM_NOTIFYFORMAT = 0x0055,
                   WM_NCPAINT = 0x0085, WM_DRAWCLIPBOARD = 0x0308, WM_CHANGECBCHAIN = 0x030D;
constexpr uint32_t WS_POPUP = 0x80000000u, WS_CHILD = 0x40000000u, WS_VISIBLE = 0x10000000u,
                   WS_DISABLED = 0x08000000u, WS_CAPTION = 0x00C00000u, WS_BORDER = 0x00800000u,
                   WS_DLGFRAME = 0x00400000u, WS_THICKFRAME = 0x00040000u, WS_MINIMIZE = 0x20000000u,
                   WS_MAXIMIZE = 0x01000000u;
constexpr int32_t kCwUseDefault = static_cast<int32_t>(0x80000000u);
constexpr uint32_t SWP_NOSIZE = 0x0001, SWP_NOMOVE = 0x0002, SWP_NOZORDER = 0x0004, SWP_NOREDRAW = 0x0008,
                   SWP_NOACTIVATE = 0x0010, SWP_FRAMECHANGED = 0x0020, SWP_SHOWWINDOW = 0x0040,
                   SWP_HIDEWINDOW = 0x0080, SWP_NOSENDCHANGING = 0x0400, SWP_NOCLIENTSIZE = 0x0800,
                   SWP_NOCLIENTMOVE = 0x1000, SWP_STATECHANGED = 0x8000;
constexpr uint32_t PM_REMOVE = 0x0001;
constexpr uint32_t CS_DBLCLKS = 0x0008;
constexpr uint32_t kDoubleClickMs = 500; // GetDoubleClickTime
// How far the second press may land. Windows takes half of SM_CXDOUBLECLK (4 pixels) at 96 dpi; twice that, because one
// point of a Retina screen is about two guest pixels.
constexpr int32_t kDoubleClickSlop = 4;
constexpr uint32_t HTNOWHERE = 0, HTCLIENT = 1, HTCAPTION = 2;
constexpr uint32_t SC_MINIMIZE = 0xF020u, SC_MAXIMIZE = 0xF030u, SC_CLOSE = 0xF060u, SC_RESTORE = 0xF120u;
// TrackMouseEvent dwFlags.
constexpr uint32_t TME_HOVER = 0x1u, TME_LEAVE = 0x2u, TME_NONCLIENT = 0x10u, TME_QUERY = 0x40000000u,
                   TME_CANCEL = 0x80000000u;
constexpr uint32_t kHoverDefaultMs = 400; // HOVER_DEFAULT: SPI_GETMOUSEHOVERTIME
// Window states (ShowWindow / WM_SYSCOMMAND), equal to the SIZE_* values WM_SIZE carries in wParam.
constexpr int SIZE_RESTORED = 0, SIZE_MINIMIZED = 1, SIZE_MAXIMIZED = 2;
// Rectangle of a minimized top-level window (no taskbar: Windows parks it off screen) and the size
// of its icon (SM_CXMINIMIZED x SM_CYMINIMIZED).
constexpr int32_t kMinimizedPos = -32000, kMinimizedW = 160, kMinimizedH = 28;

// The frame AdjustWindowRect adds for `style` (left, top, right, bottom insets, positive).
// Read from the GetSystemMetrics table (GuestSystemMetric, macky/win32_ui_system.hpp): SM_CXSIZEFRAME
// 4 for a sizing frame, SM_CXBORDER 1 for a thin one, SM_CYCAPTION 23; no menu bar.
void FrameInsets(uint32_t style, int32_t out[4]);

// ---- Messages ----------------------------------------------------------------------------------
struct Message {
    uint64_t hwnd = 0;
    uint32_t message = 0;
    uint64_t wparam = 0, lparam = 0;
    uint32_t time = 0;           // ms, guest clock
    int32_t pt_x = 0, pt_y = 0;  // cursor position (screen) when it was queued
    bool hw = false;             // came from the host's input (advances the sync key state when removed)
    bool filtered = false;       // the executor's input filter already saw it (NextMessage)
};

// A message sent to a window owned by another thread. The owner runs it and calls Complete();
// the sender waits in Wait().
class SentMessage {
public:
    explicit SentMessage(const Message& m) : msg(m) {}
    const Message msg;
    void Complete(uint64_t result);
    // True when completed within timeout_ms (UINT32_MAX = forever); *result set then.
    bool Wait(uint32_t timeout_ms, uint64_t* result);
    bool Done();
private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
    uint64_t result_ = 0;
};

// ---- Host input --------------------------------------------------------------------------------
// Events from the host (SDL / AppKit thread): the window messages Windows would generate (key
// messages from win32kbd::HostKeyboard, mouse messages with client coordinates in lParam,
// WM_ACTIVATEAPP), plus the real-time keyboard table GetAsyncKeyState reads and the mouse position.
class HostInput {
public:
    struct Event {
        uint32_t message = 0;
        uint64_t wparam = 0, lparam = 0;
        uint64_t host_ms = 0; // when it was posted: a slow frame must not stretch a double click
    };
    void Post(uint32_t message, uint64_t wparam, uint64_t lparam);
    void Drain(std::vector<Event>& out);
    bool Pending() const { return pending_.load(std::memory_order_acquire); }
    int16_t AsyncKeyState(uint32_t vk);
    void SetToggle(uint32_t vk, bool on); // Caps / Num / Scroll lock as the host reports them
    // Process-wide synchronized key table, for executors without per-thread queues (x86).
    int16_t SyncKeyState(uint32_t vk);
    void SyncKeyboardState(uint8_t out[256]);
    void AdvanceSync(uint32_t message, uint64_t wparam, uint64_t lparam);
    // Cursor position in screen pixels. The host may set it (absolute pointer); the window manager
    // also updates it from each routed mouse message (client point + window origin).
    void SetCursorPos(int32_t x, int32_t y);
    void CursorPos(int32_t* x, int32_t* y);
    // False until the first SetCursorPos (no mouse event yet): callers then report the center of
    // the active window, where a just-opened game window has the pointer.
    bool CursorKnown();
    // lParam (client point) of the newest mouse message still queued here (wheel excluded): the
    // pointer the host reported last, before the guest read its queue (GetCursorPos is real time).
    bool LastPendingMouse(uint64_t* lparam);
    // Optional wake-up for a thread blocked in GetMessage (called after every Post).
    void SetWake(std::function<void()> wake);
private:
    std::mutex mu_;
    std::vector<Event> events_;
    std::atomic<bool> pending_{false};
    win32kbd::KeyStateTable async_, sync_;
    int32_t cursor_x_ = 0, cursor_y_ = 0;
    bool cursor_known_ = false;
    std::function<void()> wake_;
};

// ---- Host window hooks -------------------------------------------------------------------------
// The real macOS window is the game host's. It registers these; without them (tests, headless)
// windows live only in the table and the swap chain has no layer.
struct HostWindowDesc {
    uint64_t hwnd = 0;
    std::string title_utf8;
    std::string class_utf8;
    int32_t x = 0, y = 0, width = 0, height = 0; // window rectangle, screen pixels
    int32_t client_width = 0, client_height = 0;
    uint32_t style = 0, ex_style = 0;
    uint64_t parent = 0;
};
struct HostWindowHooks {
    // A top-level window was created. Returns the CAMetalLayer* (as void*) the DXGI swap chain of
    // this HWND presents to, or nullptr (headless).
    std::function<void*(const HostWindowDesc&)> create;
    // Rectangle (screen pixels, outer) and client size changed (SetWindowPos, MoveWindow, maximize,
    // restore...). A minimized window is not moved to its icon rectangle: it gets show(false).
    std::function<void(uint64_t hwnd, int32_t x, int32_t y, int32_t w, int32_t h, int32_t cw, int32_t ch)> move;
    // Shown / hidden (ShowWindow, SWP_SHOWWINDOW / SWP_HIDEWINDOW, DestroyWindow); minimizing a
    // window is show(false) and restoring it show(true).
    std::function<void(uint64_t hwnd, bool visible)> show;
    std::function<void(uint64_t hwnd)> destroy;
    std::function<void(uint64_t hwnd, const std::string& title_utf8)> set_title;      // optional
    std::function<void(uint64_t hwnd, uint32_t style, uint32_t ex_style)> set_style;   // optional
    std::function<void(uint64_t hwnd)> activate;                                       // optional
    // The guest's swap chain went to / left full screen (IDXGISwapChain::SetFullscreenState, or
    // DXGI's Alt+Enter): the host may take the top-level window to native macOS full screen and
    // back. Optional; without it the state is only remembered and the window stays as it is.
    std::function<void(uint64_t hwnd, bool fullscreen)> set_fullscreen;
    // Cursor: warp (SetCursorPos) and confinement (ClipCursor; clipped == false releases it).
    std::function<void(int32_t x, int32_t y)> set_cursor_pos;
    std::function<void(bool clipped, int32_t left, int32_t top, int32_t right, int32_t bottom)> clip_cursor;
    // Clipboard text (UTF-16, LF line ends). Defaults to NSPasteboard (general pasteboard) when unset.
    std::function<bool(std::u16string* out)> get_clipboard_text;
    std::function<bool(const std::u16string& text)> set_clipboard_text;
    // Grows whenever anyone changes the host clipboard (NSPasteboard changeCount). Optional: with
    // custom text hooks and no counter, the clipboard is taken as changed only by the guest.
    std::function<int64_t()> clipboard_change_count;
};

// ---- Window manager ----------------------------------------------------------------------------
struct WndClass {
    std::string key;         // lower-case UTF-8 name, or "#atom"
    std::string name_utf8;
    uint16_t atom = 0;
    uint32_t style = 0;
    uint64_t wndproc = 0, hinstance = 0, icon = 0, cursor = 0, background = 0, menu_name = 0;
    uint32_t cls_extra = 0, wnd_extra = 0;
    bool unicode = true;
};

struct Window {
    uint64_t hwnd = 0;
    uint64_t wndproc = 0;
    uint32_t style = 0, ex_style = 0;
    uint64_t parent = 0, owner = 0, id = 0, hinstance = 0, userdata = 0;
    int32_t x = 0, y = 0, w = 0, h = 0;      // window rectangle (screen pixels; children: parent client)
    uint32_t owner_tid = 0;
    std::string class_key;
    std::u16string title;
    bool unicode = true;
    bool visible = false;
    bool invalid = false;                    // update region not empty
    bool enabled = true;
    bool size_sent = false;                  // WM_SIZE / WM_MOVE already sent once
    bool layered = false;
    void* layer = nullptr;                   // CAMetalLayer from HostWindowHooks::create
    std::vector<uint8_t> extra;              // cbWndExtra bytes (Get/SetWindowLong with offset >= 0)
    uint64_t class_cursor = 0;
    // x86 model kept from before the shared table: the client area is the whole window rectangle
    // (no frame insets), as the Sims 2 window code expects.
    bool client_is_window = false;
    // ShowWindow state: SIZE_RESTORED / SIZE_MINIMIZED / SIZE_MAXIMIZED. x, y, w, h always hold the
    // current window rectangle (the icon's while minimized); nx..nh keep the restored one while
    // minimized or maximized (GetWindowPlacement rcNormalPosition).
    int state = SIZE_RESTORED;
    bool restore_to_max = false;             // minimized from maximized: restore maximizes again
    int32_t nx = 0, ny = 0, nw = 0, nh = 0;
    bool destroying = false;                 // DestroyWindow is sending its messages
    // Client size (window minus frame insets of its style).
    int32_t ClientW() const;
    int32_t ClientH() const;
    // Client origin in screen pixels.
    void ClientOrigin(int32_t* x, int32_t* y) const;
};

struct Timer {
    uint64_t hwnd = 0, id = 0, proc = 0;
    uint32_t owner_tid = 0;
    uint64_t interval_us = 0, due_us = 0;
};

class WindowManager {
public:
    // hwnd values: first_hwnd, then +step (x86 keeps 0x00010010 / 0x10; x64 uses the same).
    explicit WindowManager(uint64_t first_hwnd = 0x00010010u, uint64_t step = 0x10u);

    std::mutex& Mutex() { return mu_; }

    // ---- classes (the *Locked calls need Mutex() held) ----
    uint16_t RegisterClass(const std::string& name_utf8, bool is_atom, WndClass c); // 0: already registered
    bool UnregisterClass(const std::string& name_utf8, bool is_atom);
    bool FindClass(const std::string& name_utf8, bool is_atom, WndClass* out);
    static std::string ClassKey(const std::string& name_utf8, bool is_atom);

    // ---- windows ----
    uint64_t CreateWindow(Window w);           // assigns hwnd; returns it
    Window* FindLocked(uint64_t hwnd);         // nullptr if unknown / destroyed
    bool Snapshot(uint64_t hwnd, Window* out); // copy under the lock
    bool Exists(uint64_t hwnd);
    void RemoveWindow(uint64_t hwnd);          // after WM_NCDESTROY; clears focus / active / capture / timers
    std::vector<uint64_t> Children(uint64_t hwnd);   // direct children, creation order
    std::vector<uint64_t> TopLevelWindows();
    uint64_t FindWindowByName(const std::string& class_key, const std::u16string* title);
    uint64_t WindowFromPoint(int32_t x, int32_t y);  // topmost visible top-level window containing it
    uint32_t OwnerThread(uint64_t hwnd);       // 0 if unknown
    bool HasVisibleWindow(uint32_t tid);       // the thread owns a visible window (it pumps for the user)
    // Screen origin of the window's client area (a child adds its parents' client origins).
    bool ScreenClientOrigin(uint64_t hwnd, int32_t* x, int32_t* y);
    uint64_t TopLevelOf(uint64_t hwnd);        // top-level ancestor following WS_CHILD parents
    // Screen point of a host mouse message's client point (lParam), relative to the window the routing
    // will give it to (capture, else the active window, else the first visible top-level one). False
    // with no such window. With HostInput::LastPendingMouse, GetCursorPos stays real time (as Windows)
    // for a host that only posts mouse messages (x86 PostHostWindowEvent).
    bool HostMouseToScreen(uint64_t lparam, int32_t* sx, int32_t* sy);
    void BringToTop(uint64_t hwnd);            // top of the z-order (last in creation order)

    // ---- activation, focus, capture ----
    void SetAppActive(bool active);
    bool AppActive();
    uint64_t ActiveWindow();                   // NULL while the app is in the background
    uint64_t FocusWindow();
    uint64_t SetActive(uint64_t hwnd);         // returns the previous one
    uint64_t SetFocus(uint64_t hwnd);
    uint64_t Capture();
    uint64_t SetCapture(uint64_t hwnd);        // returns the previous one
    uint64_t ReleaseCapture();                 // returns the window that had it

    // ---- TrackMouseEvent (one tracked window per thread, as Windows) ----
    // The host reports the pointer leaving its window by posting WM_MOUSELEAVE to HostInput; any host
    // mouse message means it is inside again. A host WM_MOUSELEAVE is never delivered as such: it
    // becomes a WM_MOUSELEAVE for each thread whose request has TME_LEAVE, once per request.
    // WM_MOUSEHOVER / WM_NCMOUSELEAVE are not generated (TME_HOVER / TME_NONCLIENT are only kept
    // for TME_QUERY).
    struct MouseTrack {
        uint64_t hwnd = 0;
        uint32_t flags = 0; // TME_HOVER | TME_LEAVE | TME_NONCLIENT
        uint32_t hover_ms = kHoverDefaultMs;
    };
    // TrackMouseEvent without TME_QUERY. False for an unknown window (ERROR_INVALID_WINDOW_HANDLE).
    // TME_LEAVE while the pointer is already outside posts the WM_MOUSELEAVE at once (time: now_ms).
    bool TrackMouse(uint32_t tid, uint64_t hwnd, uint32_t flags, uint32_t hover_ms, uint32_t now_ms);
    MouseTrack QueryMouseTrack(uint32_t tid); // TME_QUERY; hwnd 0 when nothing is tracked
    bool MouseInside();

    // RegisterWindowMessage: one id in 0xC000..0xFFFF per name, ignoring case; 0 when they run out.
    uint32_t RegisterWindowMessage(const std::string& name_utf8);

    // ---- queues ----
    // PostMessage: to the queue of the window's thread (hwnd == 0: the caller's thread).
    bool PostToWindow(uint32_t caller_tid, const Message& m);
    // PostThreadMessage: false when the thread has no queue and `create` is false.
    bool PostToThread(uint32_t tid, const Message& m, bool create = true);
    void PostQuit(uint32_t tid, uint64_t exit_code);
    // Queues `m` for the window's owner thread and returns the handle the sender waits on.
    std::shared_ptr<SentMessage> QueueSent(uint32_t owner_tid, const Message& m);
    // Next sent message for `tid` (runs before posted ones), or nullptr.
    std::shared_ptr<SentMessage> TakeSent(uint32_t tid);
    bool HasThreadQueue(uint32_t tid);
    // Next message for `tid` in Windows order: host input routed, posted (incl. input), WM_PAINT,
    // WM_TIMER, then WM_QUIT. hwnd_filter: 0 any, ~0 (-1) thread messages only, else that window.
    // `remove` takes posted messages off the queue, advances the thread's sync key state for
    // input and re-arms due timers. WM_PAINT stays until the window is validated.
    // MSG.time and MSG.pt: routed input and the generated WM_PAINT / WM_TIMER / WM_QUIT get now_us
    // and the cursor position; posted messages keep what the poster stamped.
    // `filter` (optional) sees each host input message once, in place, right before the guest gets
    // it (peeked or removed): it runs under the manager's lock and must not call back into it.
    using InputFilter = std::function<void(Message&)>;
    bool NextMessage(uint32_t tid, uint64_t hwnd_filter, uint32_t lo, uint32_t hi, bool remove, uint64_t now_us,
                     HostInput* input, Message& out, const InputFilter* filter = nullptr);
    uint64_t NextTimerDue(uint32_t tid);
    // Wait (real time) until something is posted to `tid`, host input arrives or timeout_ms passes.
    void WaitForWork(uint32_t tid, uint32_t timeout_ms);
    void Wake();

    // Per-thread synchronized key state (GetKeyState / GetKeyboardState).
    int16_t SyncKeyState(uint32_t tid, uint32_t vk);
    void SyncKeyboardState(uint32_t tid, uint8_t out[256]);
    void SetSyncToggle(uint32_t vk, bool on); // every thread's table

    // ---- timers ----
    uint64_t SetTimer(uint32_t tid, uint64_t hwnd, uint64_t id, uint32_t ms, uint64_t proc, uint64_t now_us);
    bool KillTimer(uint64_t hwnd, uint64_t id);

    // ---- painting ----
    void Invalidate(uint64_t hwnd); // 0: every window
    void Validate(uint64_t hwnd);

    // Messages a window gets when it becomes visible: WM_SHOWWINDOW, the activation messages for a
    // top-level window (WM_ACTIVATEAPP, WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS) and, when
    // `with_size`, WM_SIZE (wParam = its SIZE_* state; an icon's client area is empty) + WM_MOVE.
    static std::vector<Message> ShowMessages(const Window& w, uint32_t tid, bool activate, bool with_size);
    static uint64_t SizeLParam(int32_t w, int32_t h) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(h) & 0xFFFFu) << 16) | (static_cast<uint32_t>(w) & 0xFFFFu);
    }

    // ---- host window ----
    void SetHooks(HostWindowHooks hooks);
    HostWindowHooks Hooks();
    void* LayerForHwnd(uint64_t hwnd); // CAMetalLayer of the window (or its top-level ancestor)

    bool Trace() const { return trace_; }

private:
    struct ThreadQueue {
        std::deque<Message> posted;
        std::deque<std::shared_ptr<SentMessage>> sent;
        bool quit = false;
        uint64_t quit_code = 0;
        win32kbd::KeyStateTable sync_keys;
    };
    ThreadQueue& QueueLocked(uint32_t tid);
    void RouteHostInputLocked(HostInput* input, uint64_t now_us);
    uint64_t TopLevelLocked(uint64_t hwnd);
    uint64_t ActiveLocked();
    uint64_t FocusLocked();
    static bool Matches(const Message& m, uint64_t hwnd_filter, uint32_t lo, uint32_t hi);

    std::mutex mu_;
    std::condition_variable work_cv_;
    uint64_t work_seq_ = 0;
    std::map<std::string, WndClass> classes_;
    std::map<uint16_t, std::string> atoms_;
    uint16_t next_atom_ = 0xC100u;
    std::map<uint64_t, Window> windows_;
    std::vector<uint64_t> order_; // creation order (z-order approximation: last is on top)
    uint64_t next_hwnd_, step_;
    std::map<uint32_t, ThreadQueue> queues_;
    std::vector<Timer> timers_;
    uint64_t next_timer_id_ = 0x7F00u;
    bool app_active_ = true;
    uint64_t active_ = 0, focus_ = 0, capture_ = 0;
    // Whether the pointer is inside the host window, not inside a given guest window. With several
    // guest windows in one process, TME_LEAVE on a window the pointer is not over is not sent at once
    // (Windows would). Fine for one game window; per-window hit testing would be needed otherwise.
    bool mouse_inside_ = true;
    struct { uint32_t message = 0; uint64_t hwnd = 0, host_ms = 0, lparam = 0; } last_press_; // for WM_xBUTTONDBLCLK
    std::map<uint32_t, MouseTrack> tracks_;              // tid -> tracked window
    std::map<std::string, uint32_t> registered_messages_; // lower-case name -> id
    uint32_t next_registered_message_ = 0xC000u;
    std::array<bool, 256> toggles_{};
    HostWindowHooks hooks_;
    bool trace_ = false;
};

// ---- Cursor display state ------------------------------------------------------------------------
// HCURSOR table (system cursors from LoadCursor(NULL, IDC_*), decoded images), ShowCursor counter,
// current cursor and ClipCursor rectangle. Publishes what the guest shows through host_cursor.hpp.
class CursorModel {
public:
    static constexpr uint64_t kSystemCursorBase = 0x00C40000u; // + IDC_* (same handles x86 hands out)
    CursorModel();
    uint64_t LoadSystem(uint32_t idc);                // 0 if idc is not a system cursor
    uint64_t AddImage(std::shared_ptr<const DecodedWinCursor> img); // new HCURSOR
    std::shared_ptr<const DecodedWinCursor> Image(uint64_t h);      // nullptr for system / unknown
    bool Destroy(uint64_t h);                         // false for the cursor in use / unknown
    uint64_t Set(uint64_t h);                         // SetCursor: returns the previous one
    uint64_t Current();
    int32_t Show(bool show);                          // ShowCursor: new display counter
    int32_t ShowCount();
    bool Visible();
    void SetClip(bool clipped, const int32_t rect[4]);
    bool Clip(int32_t rect[4]);                       // false when not clipped
    bool IsCursor(uint64_t h);
private:
    void PublishLocked();
    std::mutex mu_;
    std::map<uint64_t, std::shared_ptr<const DecodedWinCursor>> images_;
    uint64_t next_ = 0x00C50004u;
    uint64_t current_;
    int32_t show_count_ = 0;
    bool clipped_ = false;
    int32_t clip_[4]{};
};

// ---- Clipboard ---------------------------------------------------------------------------------
// One process clipboard with Win32 ownership rules (OpenClipboard by one window / thread at a
// time, EmptyClipboard needs it open). Text (CF_UNICODETEXT 13, CF_TEXT 1) goes to the host
// through HostWindowHooks (default: NSPasteboard). Other formats stay in process.
class Clipboard {
public:
    static constexpr uint32_t CF_TEXT = 1, CF_OEMTEXT = 7, CF_UNICODETEXT = 13;
    static bool IsTextFormat(uint32_t f) { return f == CF_TEXT || f == CF_OEMTEXT || f == CF_UNICODETEXT; }
    bool Open(uint64_t hwnd, uint32_t tid);
    // `changed`: whether the contents changed while it was open (the viewers get WM_DRAWCLIPBOARD).
    bool Close(uint32_t tid, bool* changed = nullptr);
    bool Empty(uint32_t tid);
    bool IsOpenBy(uint32_t tid);
    // Host change counter (HostWindowHooks::clipboard_change_count, else NSPasteboard's): a value
    // other than the last one seen means someone else copied and blocks handed out are stale.
    int64_t ChangeCount(const HostWindowHooks& hooks);
    // Clipboard viewer chain (SetClipboardViewer / ChangeClipboardChain), head first.
    uint64_t AddViewer(uint64_t hwnd); // returns the next viewer (the previous head), 0 if none
    bool RemoveViewer(uint64_t hwnd);
    std::vector<uint64_t> Viewers();
    // Guest bytes of a text format <-> host text. Guest side: CF_UNICODETEXT is UTF-16LE,
    // CF_TEXT / CF_OEMTEXT cp1252 (OEM approximated as 1252), NUL-terminated, CRLF line ends.
    // Host side: UTF-16 with LF line ends (what NSPasteboard holds on the Mac).
    static std::u16string TextFromGuest(uint32_t format, const uint8_t* bytes, size_t size);
    static std::vector<uint8_t> TextToGuest(uint32_t format, const std::u16string& host_text);
    // Text: through the host hook (or NSPasteboard).
    bool SetText(const std::u16string& text, const HostWindowHooks& hooks);
    bool GetText(std::u16string* out, const HostWindowHooks& hooks);
    bool HasText(const HostWindowHooks& hooks);
    // Opaque formats kept in process (bytes).
    void SetData(uint32_t format, std::vector<uint8_t> bytes);
    bool GetData(uint32_t format, std::vector<uint8_t>* out);
    bool HasFormat(uint32_t format);
    // Copies made outside the guest (another Mac app). Windows sends WM_DRAWCLIPBOARD to the viewer
    // chain for any program's copy, and games such as Sims 2 paste from the copy they cached on that
    // message, so the executor's message pump asks for these and notifies the chain:
    // - HostPollDue: true at most once per poll interval (real time, `now_ms`), so the pump reads
    //   the host counter a few times a second, not on every PeekMessage.
    // - TakeHostChange: true once per host counter value the guest has not seen. The guest's own
    //   writes (SetText) and NoteHostChange (e.g. a new viewer, which gets WM_DRAWCLIPBOARD anyway)
    //   count as seen. The first call only takes the baseline. Custom text hooks without a counter
    //   never report a change.
    static constexpr uint32_t kHostPollMs = 250;
    bool HostPollDue(uint64_t now_ms);
    bool TakeHostChange(const HostWindowHooks& hooks);
    void NoteHostChange(const HostWindowHooks& hooks);
    void SetHostPollIntervalMs(uint32_t ms); // tests
private:
    void MarkHostSeen(int64_t count);
    std::mutex mu_;
    uint32_t open_tid_ = 0;
    uint64_t open_hwnd_ = 0;
    bool open_ = false;
    bool changed_ = false;
    std::map<uint32_t, std::vector<uint8_t>> data_;
    std::vector<uint64_t> viewers_;
    bool host_known_ = false;   // host_seen_ holds a baseline
    int64_t host_seen_ = 0;     // host counter the guest has heard of
    bool host_polled_ = false;
    uint64_t host_polled_ms_ = 0;
    uint32_t host_poll_ms_ = kHostPollMs;
};

// NSPasteboard (win32_clipboard.mm). False when there is no text.
bool HostPasteboardGetText(std::u16string* out);
bool HostPasteboardSetText(const std::u16string& text);
int64_t HostPasteboardChangeCount();
// Tests: true sends the HostPasteboard* calls to a private pasteboard nobody else can see
// (NSPasteboard pasteboardWithUniqueName, released when switched off), so the user's clipboard is
// never touched; false goes back to the general pasteboard.
void UsePrivateHostPasteboard(bool on);

// UTF-16 <-> UTF-8 helpers.
std::string Utf16ToUtf8(const std::u16string& s);
std::u16string Utf8ToUtf16(const std::string& s);

} // namespace macky::win32wnd
