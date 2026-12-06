// USER32 window manager for guest code: window classes, windows with real window procedures,
// per-thread message queues, WM_PAINT, timers and DefWindowProc.
//
// Window procedures are guest code, so every "send" (SendMessage, UpdateWindow, ShowWindow,
// DispatchMessage, CallWindowProc) uses X86HybridExecutor::CallGuest: the import returns only
// after the guest procedure did. Several messages in a row (ShowWindow) chain those calls.
//
// Games built on a message loop often render inside WM_PAINT (InvalidateRect + UpdateWindow
// every tick); without a real wndproc dispatch they load forever without drawing a frame.

#include "x86_shims_win32_wnd.hpp"

#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kFirstHwnd = 0x00010010u; // the first window keeps the hwnd older shims return
constexpr uint32_t kHwndStep = 0x10u;
constexpr uint32_t kMainHdc = 0x00020010u;
constexpr uint32_t kCwUseDefault = 0x80000000u;

constexpr uint32_t WM_KEYDOWN = 0x0100, WM_SYSCHAR = 0x0106;
constexpr uint32_t WM_CREATE = 0x0001, WM_DESTROY = 0x0002, WM_MOVE = 0x0003, WM_SIZE = 0x0005,
                   WM_ACTIVATE = 0x0006, WM_SETFOCUS = 0x0007, WM_KILLFOCUS = 0x0008, WM_SETTEXT = 0x000C,
                   WM_GETTEXT = 0x000D, WM_GETTEXTLENGTH = 0x000E, WM_PAINT = 0x000F, WM_CLOSE = 0x0010,
                   WM_QUERYENDSESSION = 0x0011, WM_QUIT = 0x0012, WM_QUERYOPEN = 0x0013, WM_ERASEBKGND = 0x0014,
                   WM_SHOWWINDOW = 0x0018, WM_ACTIVATEAPP = 0x001C, WM_SETCURSOR = 0x0020,
                   WM_MOUSEACTIVATE = 0x0021, WM_GETMINMAXINFO = 0x0024, WM_WINDOWPOSCHANGING = 0x0046,
                   WM_WINDOWPOSCHANGED = 0x0047, WM_NOTIFYFORMAT = 0x0055, WM_NCCREATE = 0x0081,
                   WM_NCDESTROY = 0x0082, WM_NCCALCSIZE = 0x0083, WM_NCHITTEST = 0x0084, WM_NCPAINT = 0x0085,
                   WM_NCACTIVATE = 0x0086, WM_SYSCOMMAND = 0x0112, WM_TIMER = 0x0113, WM_MOUSEMOVE = 0x0200,
                   WM_MOUSEWHEEL = 0x020A, WM_CAPTURECHANGED = 0x0215, WM_MOUSELEAVE = 0x02A3;
constexpr uint32_t kHtNoWhere = 0, kHtClient = 1, kHtCaption = 2;
constexpr uint32_t kScClose = 0xF060u, kScMinimize = 0xF020u, kScMaximize = 0xF030u, kScRestore = 0xF120u;
constexpr uint32_t kTmeHover = 0x1u, kTmeLeave = 0x2u, kTmeNonClient = 0x10u, kTmeQuery = 0x40000000u,
                   kTmeCancel = 0x80000000u;
constexpr uint32_t kErrInvalidParameter = 87u, kErrInvalidWindowHandle = 1400u, kErrClassDoesNotExist = 1411u,
                   kErrAccessDenied = 5u, kErrNotEnoughMemory = 8u;
constexpr uint32_t kWsChild = 0x40000000u, kWsMinimize = 0x20000000u, kWsMaximize = 0x01000000u;
constexpr uint32_t kCsGlobalClass = 0x4000u;
constexpr uint32_t kDesktopHwnd = 0x00010004u; // never collides with kFirstHwnd + n * kHwndStep
constexpr int32_t kMinimizedPos = -32000, kMinimizedW = 160, kMinimizedH = 28;
// Window states, equal to the SIZE_* values WM_SIZE carries in wParam.
constexpr int kStateRestored = 0, kStateMinimized = 1, kStateMaximized = 2;
constexpr uint32_t kGwlWndProc = 0xFFFFFFFCu, kGwlHInstance = 0xFFFFFFFAu, kGwlId = 0xFFFFFFF4u,
                   kGwlStyle = 0xFFFFFFF0u, kGwlExStyle = 0xFFFFFFECu, kGwlUserData = 0xFFFFFFEBu;
constexpr uint32_t kWsVisible = 0x10000000u;
constexpr uint32_t kSwpNoSize = 0x0001u, kSwpNoMove = 0x0002u, kSwpNoZOrder = 0x0004u, kSwpNoRedraw = 0x0008u,
                   kSwpNoActivate = 0x0010u, kSwpFrameChanged = 0x0020u, kSwpShowWindow = 0x0040u,
                   kSwpHideWindow = 0x0080u, kSwpNoSendChanging = 0x0400u, kSwpNoClientSize = 0x0800u,
                   kSwpNoClientMove = 0x1000u, kSwpStateChanged = 0x8000u;

bool TraceWnd() {
    static const bool on = std::getenv("MACKY_TRACE_WND") != nullptr;
    return on;
}

struct WndClass {
    uint32_t wndproc = 0;
    uint32_t style = 0;
    uint32_t extra_bytes = 0;   // cbWndExtra
    uint32_t class_extra = 0;   // cbClsExtra
    uint32_t hinstance = 0, icon = 0, cursor = 0, background = 0, menu_name = 0;
    uint32_t atom = 0;
};

struct Window {
    uint32_t hwnd = 0;
    uint32_t wndproc = 0;
    uint32_t style = 0, ex_style = 0;
    uint32_t parent = 0, id = 0, hinstance = 0, userdata = 0;
    int32_t x = 0, y = 0, w = 1024, h = 768;
    uint32_t owner_tid = 0;
    bool visible = false;
    bool invalid = false; // update region not empty
    bool destroyed = false;
    bool destroying = false; // DestroyWindow is running its messages
    std::map<uint32_t, uint32_t> extra; // SetWindowLong with a byte offset >= 0
    // kState*: x, y, w, h always hold the current window rectangle (the icon rectangle while minimized);
    // nx..nh keep the restored rectangle while minimized or maximized.
    int state = kStateRestored;
    bool restore_to_max = false; // minimized from maximized: restore returns to maximized
    int32_t nx = 0, ny = 0, nw = 0, nh = 0;
    std::string title;
};

struct Msg {
    uint32_t hwnd = 0, message = 0, wparam = 0, lparam = 0;
    bool hw = false; // came from the host's input (advances GetKeyState when retrieved), not PostMessage
    bool filtered = false; // the game's host input filter already saw it
    bool stamped = false;  // time and pt set when the message entered the queue
    uint32_t time = 0;
    int32_t ptx = 0, pty = 0;
};

// TrackMouseEvent state of a thread (Windows tracks one window per thread).
struct MouseTrack {
    uint32_t hwnd = 0, flags = 0, hover_ms = 400;
};

struct Timer {
    uint32_t hwnd = 0, id = 0, proc = 0, owner_tid = 0;
    uint64_t interval_us = 0, due_us = 0;
};

struct WindowManager {
    std::map<std::string, WndClass> classes; // by lower-case name, or "#atom"
    std::map<uint32_t, std::string> atoms;
    uint32_t next_atom = 0xC100u;
    std::map<uint32_t, Window> windows;
    uint32_t next_hwnd = kFirstHwnd;
    std::map<uint32_t, std::vector<Msg>> posted; // tid -> FIFO of posted messages
    std::vector<Timer> timers;
    uint32_t next_timer_id = 0x7F00u;
    // Activation and keyboard focus. The host app being active (WM_ACTIVATEAPP from the host) gates
    // GetFocus/GetActiveWindow/GetForegroundWindow like Windows does for a background app.
    bool app_active = true;
    uint32_t active_hwnd = 0, focus_hwnd = 0;
    uint32_t capture_hwnd = 0;
    // The host reports the pointer leaving the window as WM_MOUSELEAVE (PostHostWindowEvent); any host
    // mouse message means it is inside again. Only TrackMouseEvent(TME_LEAVE) turns it into a message.
    bool mouse_inside = true;
    std::map<uint32_t, MouseTrack> tracks; // tid -> tracked window
    std::map<std::string, uint32_t> registered_messages; // RegisterWindowMessage, by lower-case name
    uint32_t next_registered_message = 0xC000u;

    // Active top-level window; before any ShowWindow activated one, the first window created
    // (what GetActiveWindow always returned before this was tracked), or kFirstHwnd without windows.
    uint32_t ActiveWindow() {
        if (!app_active) return 0;
        if (Find(active_hwnd)) return active_hwnd;
        for (const auto& [h, w] : windows) if (!w.destroyed && w.parent == 0) return h;
        return kFirstHwnd;
    }
    uint32_t FocusWindow() {
        if (!app_active) return 0;
        if (Find(focus_hwnd)) return focus_hwnd;
        return ActiveWindow();
    }

    Window* Find(uint32_t hwnd) {
        auto it = windows.find(hwnd);
        return (it == windows.end() || it->second.destroyed) ? nullptr : &it->second;
    }
};

std::string ClassKey(X86HybridExecutor& e, uint32_t name_or_atom) {
    if (name_or_atom <= 0xFFFFu) return "#" + std::to_string(name_or_atom);
    std::string s = e.ReadGuestCString(name_or_atom, 256);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) {
        if (!e.Pop32(cpu, out[i])) return false;
    }
    return true;
}

// MSG: hwnd, message, wParam, lParam, time, pt.x, pt.y. time and pt were taken when the message
// entered the queue (StampMsg); a message built on the spot gets them now.
void WriteMsg(X86HybridExecutor& e, uint32_t va, const Msg& m) {
    if (!va) return;
    const uint32_t now = static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u);
    const uint32_t words[7] = {m.hwnd, m.message, m.wparam, m.lparam, m.stamped ? m.time : now,
                               static_cast<uint32_t>(m.ptx), static_cast<uint32_t>(m.pty)};
    e.WriteGuestBytes(va, words, sizeof(words));
}

// Desktop size for the desktop window, the maximized rectangle and GetWindowRect(GetDesktopWindow()).
void DesktopSize(uint32_t& w, uint32_t& h) {
    w = 0; h = 0;
    GetHostPrimaryDisplaySize(w, h);
    if (w == 0 || h == 0) { w = 1024; h = 768; }
}

// Pointer in screen coordinates: the last host position (client coordinates of the active window).
void CursorScreenPos(X86HybridExecutor& e, WindowManager& wm, int32_t& sx, int32_t& sy) {
    Window* w = wm.Find(wm.ActiveWindow());
    const int32_t wx = w ? w->x : 0, wy = w ? w->y : 0;
    int32_t cx = 0, cy = 0;
    if (!e.LastMouseClientPos(cx, cy)) { cx = (w ? w->w : 1024) / 2; cy = (w ? w->h : 768) / 2; }
    sx = wx + cx;
    sy = wy + cy;
}

// Fills MSG.time and MSG.pt the way Windows does when a message is queued: tick count now and the
// pointer in screen coordinates. Mouse messages carry client coordinates in lParam (the wheel, screen
// ones), which are the pointer position of that message.
void StampMsg(X86HybridExecutor& e, WindowManager& wm, Msg& m) {
    m.stamped = true;
    m.time = static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u);
    if (m.message >= WM_MOUSEMOVE && m.message <= 0x0209u) {
        Window* w = wm.Find(m.hwnd);
        m.ptx = static_cast<int16_t>(m.lparam & 0xFFFFu) + (w ? w->x : 0);
        m.pty = static_cast<int16_t>(m.lparam >> 16) + (w ? w->y : 0);
    } else if (m.message == WM_MOUSEWHEEL) {
        m.ptx = static_cast<int16_t>(m.lparam & 0xFFFFu);
        m.pty = static_cast<int16_t>(m.lparam >> 16);
    } else {
        CursorScreenPos(e, wm, m.ptx, m.pty);
    }
}

// Calls the window procedure of `hwnd` with each message in turn, then sets EAX to `result`
// (or, with result_from_last, leaves the last procedure's return value).
void SendChain(X86HybridExecutor& e, HybridCpuState& cpu, std::shared_ptr<WindowManager> wm, uint32_t hwnd,
               std::shared_ptr<std::vector<Msg>> msgs, size_t index, uint32_t result, bool result_from_last) {
    while (index < msgs->size()) {
        Window* w = wm->Find(hwnd);
        if (!w) break;
        if (!w->wndproc) { ++index; continue; }
        const Msg m = (*msgs)[index];
        if (TraceWnd()) std::fprintf(stderr, "[wnd] send hwnd=0x%x msg=0x%x wp=0x%x lp=0x%x\n", hwnd, m.message, m.wparam, m.lparam);
        e.CallGuest(w->wndproc, {hwnd, m.message, m.wparam, m.lparam},
                    [wm, hwnd, msgs, index, result, result_from_last](HybridCpuState& c, X86HybridExecutor& ex) {
                        if (index + 1 >= msgs->size()) {
                            if (!result_from_last) c.regs[0] = result;
                            return;
                        }
                        SendChain(ex, c, wm, hwnd, msgs, index + 1, result, result_from_last);
                    });
        return;
    }
    cpu.regs[0] = result_from_last ? 0u : result;
}

void SendOne(X86HybridExecutor& e, HybridCpuState& cpu, std::shared_ptr<WindowManager> wm, const Msg& m) {
    auto msgs = std::make_shared<std::vector<Msg>>(std::vector<Msg>{m});
    SendChain(e, cpu, wm, m.hwnd, msgs, 0, 0, true);
}

// Messages a window gets when it becomes visible as the active top-level window.
std::vector<Msg> ShowMessages(const Window& w, uint32_t tid, bool activate) {
    std::vector<Msg> v;
    v.push_back({w.hwnd, WM_SHOWWINDOW, 1u, 0u});
    if (activate && w.parent == 0) {
        v.push_back({w.hwnd, WM_ACTIVATEAPP, 1u, tid});
        v.push_back({w.hwnd, WM_NCACTIVATE, 1u, 0u});
        v.push_back({w.hwnd, WM_ACTIVATE, 1u, 0u}); // WA_ACTIVE
        v.push_back({w.hwnd, WM_SETFOCUS, 0u, 0u});
    }
    const bool min = w.state == kStateMinimized; // the client area of an icon is empty
    const uint32_t cw = min ? 0u : static_cast<uint32_t>(w.w & 0xFFFF), ch = min ? 0u : static_cast<uint32_t>(w.h & 0xFFFF);
    v.push_back({w.hwnd, WM_SIZE, static_cast<uint32_t>(w.state), (ch << 16) | cw});
    v.push_back({w.hwnd, WM_MOVE, 0u, (static_cast<uint32_t>(w.y & 0xFFFF) << 16) | static_cast<uint32_t>(w.x & 0xFFFF)});
    return v;
}

bool MatchesFilter(const Msg& m, uint32_t hwnd_filter, uint32_t lo, uint32_t hi) {
    if (hwnd_filter == 0xFFFFFFFFu) { if (m.hwnd != 0) return false; }
    else if (hwnd_filter != 0 && m.hwnd != hwnd_filter) return false;
    if (lo == 0 && hi == 0) return true;
    return m.message >= lo && m.message <= hi;
}

// Next message for thread `tid` in Windows order: posted, then WM_PAINT, then WM_TIMER.
// `remove` takes posted messages off the queue and re-arms due timers; WM_PAINT stays until
// the window is validated (BeginPaint/ValidateRect/DefWindowProc).
bool NextMessage(X86HybridExecutor& e, WindowManager& wm, uint32_t tid, uint32_t hwnd_filter, uint32_t lo, uint32_t hi,
                 bool remove, Msg& out) {
    // Route any pending host SDL input events to the first visible window owned by `tid`.
    uint32_t target_hwnd = 0;
    for (const auto& [h, w] : wm.windows) {
        if (!w.destroyed && w.owner_tid == tid && w.visible) {
            target_hwnd = h;
            break;
        }
    }
    if (target_hwnd != 0) {
        e.NoteMessagePump();
        std::vector<X86HybridExecutor::HostWindowEvent> host_ev;
        e.DrainHostWindowEvents(host_ev);
        if (!host_ev.empty()) {
            auto& q_in = wm.posted[tid];
            // Keyboard messages go to the window with the focus (WM_KEYDOWN..WM_SYSCHAR), the rest to
            // the first visible window as before. While a window has the mouse captured, the mouse
            // messages (not the wheel, which follows the focus) go to it.
            uint32_t key_target = wm.FocusWindow();
            if (key_target == 0 || !wm.Find(key_target)) key_target = target_hwnd;
            uint32_t mouse_target = target_hwnd;
            if (wm.capture_hwnd != 0 && wm.Find(wm.capture_hwnd)) mouse_target = wm.capture_hwnd;
            for (const auto& ev : host_ev) {
                const bool is_key = ev.message >= WM_KEYDOWN && ev.message <= WM_SYSCHAR;
                const bool is_mouse = ev.message >= WM_MOUSEMOVE && ev.message <= 0x0209u;
                if (ev.message == WM_ACTIVATEAPP) wm.app_active = ev.wparam != 0;
                if (ev.message == WM_MOUSELEAVE) {
                    // The host's pointer left the window. It becomes a message only for a thread that asked
                    // for it with TrackMouseEvent(TME_LEAVE), once per request, like Windows.
                    wm.mouse_inside = false;
                    auto it = wm.tracks.find(tid);
                    if (it != wm.tracks.end() && (it->second.flags & kTmeLeave) && wm.Find(it->second.hwnd)) {
                        Msg m{it->second.hwnd, WM_MOUSELEAVE, 0u, 0u};
                        StampMsg(e, wm, m);
                        q_in.push_back(m);
                        it->second.flags &= ~kTmeLeave;
                        if (!(it->second.flags & (kTmeHover | kTmeNonClient))) wm.tracks.erase(it);
                    }
                    continue;
                }
                if (is_mouse || ev.message == WM_MOUSEWHEEL) wm.mouse_inside = true;
                Msg m{is_key ? key_target : (is_mouse ? mouse_target : target_hwnd), ev.message, ev.wparam, ev.lparam};
                m.hw = true;
                StampMsg(e, wm, m);
                q_in.push_back(m);
            }
        }
    }
    auto& q = wm.posted[tid];
    for (size_t i = 0; i < q.size(); ++i) {
        if (!MatchesFilter(q[i], hwnd_filter, lo, hi)) continue;
        if (q[i].hw && !q[i].filtered) {
            q[i].filtered = true;
            X86HybridExecutor::HostWindowEvent ev{q[i].message, q[i].wparam, q[i].lparam};
            e.FilterHostInput(ev);
            q[i].message = ev.message;
            q[i].wparam = ev.wparam;
            q[i].lparam = ev.lparam;
        }
        out = q[i];
        if (remove) {
            q.erase(q.begin() + static_cast<std::ptrdiff_t>(i));
            if (out.hw) e.AdvanceSyncKeys(out.message, out.wparam, out.lparam);
        }
        return true;
    }
    for (auto& [h, w] : wm.windows) {
        if (w.destroyed || w.owner_tid != tid || !w.visible || !w.invalid) continue;
        Msg m{h, WM_PAINT, 0u, 0u};
        if (!MatchesFilter(m, hwnd_filter, lo, hi)) continue;
        StampMsg(e, wm, m);
        out = m;
        return true;
    }
    const uint64_t now = e.PeekVirtualMicros();
    for (Timer& t : wm.timers) {
        if (t.owner_tid != tid || now < t.due_us) continue;
        Msg m{t.hwnd, WM_TIMER, t.id, t.proc};
        if (!MatchesFilter(m, hwnd_filter, lo, hi)) continue;
        StampMsg(e, wm, m);
        out = m;
        if (remove) t.due_us = now + t.interval_us;
        return true;
    }
    return false;
}

uint64_t NextTimerDue(const WindowManager& wm, uint32_t tid) {
    uint64_t due = UINT64_MAX;
    for (const Timer& t : wm.timers) {
        if (t.owner_tid == tid && t.due_us < due) due = t.due_us;
    }
    return due;
}


// ---------------------------------------------------------------------------------------------
// Message sequences. Windows runs most window operations as a series of messages sent to the
// window procedure, each one seeing the state the previous ones left. A Step is one message (or
// bookkeeping that runs between two messages); RunSteps walks the list, calling the guest
// procedure through CallGuest, and the import returns only after the last step.
// ---------------------------------------------------------------------------------------------
using StepMake = std::function<bool(X86HybridExecutor&, Msg&)>;
struct Step {
    StepMake make;                      // false: nothing to send (bookkeeping steps always return false)
    std::function<void(uint32_t)> done; // the procedure's result (0 when the window has none)
};
using StepList = std::shared_ptr<std::vector<Step>>;
using FinalFn = std::function<uint32_t()>;

void RunSteps(X86HybridExecutor& e, HybridCpuState& cpu, const std::shared_ptr<WindowManager>& wm,
              const StepList& steps, size_t i, const FinalFn& final_eax) {
    while (i < steps->size()) {
        const Step& st = (*steps)[i];
        Msg m;
        if (!st.make || !st.make(e, m)) { ++i; continue; }
        Window* w = wm->Find(m.hwnd);
        if (!w || !w->wndproc) {
            if (st.done) st.done(0u);
            ++i;
            continue;
        }
        if (TraceWnd()) std::fprintf(stderr, "[wnd] send hwnd=0x%x msg=0x%x wp=0x%x lp=0x%x\n", m.hwnd, m.message, m.wparam, m.lparam);
        e.CallGuest(w->wndproc, {m.hwnd, m.message, m.wparam, m.lparam},
                    [wm, steps, i, final_eax](HybridCpuState& c, X86HybridExecutor& ex) {
                        const Step& cur = (*steps)[i];
                        if (cur.done) cur.done(c.regs[0]);
                        RunSteps(ex, c, wm, steps, i + 1, final_eax);
                    });
        return;
    }
    cpu.regs[0] = final_eax ? final_eax() : 0u;
}

void Run(X86HybridExecutor& e, HybridCpuState& cpu, const std::shared_ptr<WindowManager>& wm,
         std::vector<Step> steps, FinalFn final_eax) {
    RunSteps(e, cpu, wm, std::make_shared<std::vector<Step>>(std::move(steps)), 0, final_eax);
}

Step Act(std::function<void(X86HybridExecutor&)> fn) {
    return Step{[fn](X86HybridExecutor& e, Msg&) { fn(e); return false; }, nullptr};
}
Step Send(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    return Step{[=](X86HybridExecutor&, Msg& m) { m = Msg{hwnd, msg, wp, lp}; return true; }, nullptr};
}
// Sends only if `cond()` holds when its turn comes.
Step SendIf(std::function<bool()> cond, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    return Step{[=](X86HybridExecutor&, Msg& m) {
                    if (!cond()) return false;
                    m = Msg{hwnd, msg, wp, lp};
                    return true;
                }, nullptr};
}

// Top-level ancestor following WS_CHILD parents.
uint32_t RootOf(WindowManager& wm, uint32_t hwnd) {
    Window* w = wm.Find(hwnd);
    for (int depth = 0; w && depth < 32 && (w->style & kWsChild) && w->parent != 0; ++depth) {
        Window* p = wm.Find(w->parent);
        if (!p) break;
        w = p;
    }
    return w ? w->hwnd : 0u;
}

// Screen origin of a window's client area: a top-level window's x,y; a child adds its parents'.
bool ScreenOrigin(WindowManager& wm, uint32_t hwnd, int32_t& ox, int32_t& oy) {
    if (hwnd == kDesktopHwnd) { ox = 0; oy = 0; return true; }
    Window* w = wm.Find(hwnd);
    if (!w) return false;
    ox = 0; oy = 0;
    for (int depth = 0; w && depth < 16; ++depth) {
        ox += w->x; oy += w->y;
        if (!(w->style & kWsChild) || w->parent == 0) break;
        w = wm.Find(w->parent);
    }
    return true;
}

// ---- WM_WINDOWPOSCHANGING / WM_WINDOWPOSCHANGED ----------------------------------------------
// SetWindowPos, MoveWindow and the state changes of ShowWindow (minimize, maximize, restore) share
// one sequence: WM_WINDOWPOSCHANGING (unless SWP_NOSENDCHANGING; the procedure may edit the
// WINDOWPOS), the window takes its new rectangle, then WM_WINDOWPOSCHANGED, whose DefWindowProc
// sends WM_SIZE and WM_MOVE. No frame is modeled: the client area is the window rectangle.
struct PosCtx {
    uint32_t hwnd = 0, after = 0;
    int32_t x = 0, y = 0, cx = 0, cy = 0;
    uint32_t flags = 0;
    int new_state = -1; // state this change enters (ShowWindow), -1 for none
    uint32_t wp_va = 0; // guest WINDOWPOS (hwnd, after, x, y, cx, cy, flags)
    bool ok = false, send_changed = false;
};

void AppendPosSteps(std::vector<Step>& v, const std::shared_ptr<WindowManager>& wm, const std::shared_ptr<PosCtx>& c) {
    v.push_back(Act([wm, c](X86HybridExecutor& e) {
        if (!wm->Find(c->hwnd)) return;
        c->wp_va = e.HeapAllocBlock(28u, true);
        if (!c->wp_va) return;
        const uint32_t wp[7] = {c->hwnd, c->after, static_cast<uint32_t>(c->x), static_cast<uint32_t>(c->y),
                                static_cast<uint32_t>(c->cx), static_cast<uint32_t>(c->cy), c->flags};
        e.WriteGuestBytes(c->wp_va, wp, sizeof(wp));
        c->ok = true;
    }));
    v.push_back(Step{[wm, c](X86HybridExecutor&, Msg& m) {
                         if (!c->ok || (c->flags & kSwpNoSendChanging) || !wm->Find(c->hwnd)) return false;
                         m = Msg{c->hwnd, WM_WINDOWPOSCHANGING, 0u, c->wp_va};
                         return true;
                     }, nullptr});
    v.push_back(Act([wm, c](X86HybridExecutor& e) {
        if (!c->ok) return;
        Window* w = wm->Find(c->hwnd);
        if (!w) { c->ok = false; return; } // the procedure destroyed it
        uint32_t wp[7]{};
        e.ReadGuestBytes(c->wp_va, wp, sizeof(wp)); // the procedure may have edited it
        uint32_t fl = wp[6];
        const int32_t ox = w->x, oy = w->y, ow = w->w, oh = w->h;
        const int32_t nx = (fl & kSwpNoMove) ? ox : static_cast<int32_t>(wp[2]);
        const int32_t ny = (fl & kSwpNoMove) ? oy : static_cast<int32_t>(wp[3]);
        const int32_t ncx = (fl & kSwpNoSize) ? ow : static_cast<int32_t>(wp[4]);
        const int32_t ncy = (fl & kSwpNoSize) ? oh : static_cast<int32_t>(wp[5]);
        if (nx == ox && ny == oy) fl |= kSwpNoMove;
        if (ncx == ow && ncy == oh) fl |= kSwpNoSize;
        const bool state_change = c->new_state >= 0 && c->new_state != w->state;
        if (state_change) {
            if (w->state == kStateRestored) { w->nx = ox; w->ny = oy; w->nw = ow; w->nh = oh; }
            w->restore_to_max = (c->new_state == kStateMinimized && w->state == kStateMaximized);
            w->state = c->new_state;
            w->style &= ~(kWsMinimize | kWsMaximize);
            if (w->state == kStateMinimized) w->style |= kWsMinimize;
            if (w->state == kStateMaximized) w->style |= kWsMaximize;
            fl |= kSwpStateChanged;
        }
        if (!(fl & kSwpNoMove)) { w->x = nx; w->y = ny; }
        if (!(fl & kSwpNoSize)) { w->w = ncx; w->h = ncy; }
        if (fl & kSwpHideWindow) { w->visible = false; w->style &= ~kWsVisible; }
        // The client area moves and resizes with the window (no frame), except on a state change, where
        // the client size always changes (an icon has none).
        fl &= ~(kSwpNoClientSize | kSwpNoClientMove);
        if ((fl & kSwpNoSize) && !state_change) fl |= kSwpNoClientSize;
        if ((fl & kSwpNoMove) && !state_change) fl |= kSwpNoClientMove;
        c->send_changed = !((fl & kSwpNoSize) && (fl & kSwpNoMove)) || (fl & (kSwpStateChanged | kSwpFrameChanged | kSwpHideWindow | kSwpShowWindow));
        if ((!(fl & kSwpNoSize) || state_change) && w->visible && !(fl & kSwpNoRedraw)) w->invalid = true;
        const uint32_t out[7] = {c->hwnd, wp[1], static_cast<uint32_t>(w->x), static_cast<uint32_t>(w->y),
                                 static_cast<uint32_t>(w->w), static_cast<uint32_t>(w->h), fl};
        e.WriteGuestBytes(c->wp_va, out, sizeof(out));
    }));
    v.push_back(Step{[wm, c](X86HybridExecutor&, Msg& m) {
                         if (!c->ok || !c->send_changed || !wm->Find(c->hwnd)) return false;
                         m = Msg{c->hwnd, WM_WINDOWPOSCHANGED, 0u, c->wp_va};
                         return true;
                     }, nullptr});
    v.push_back(Act([c](X86HybridExecutor& e) {
        if (c->wp_va) { e.HeapFreeBlock(c->wp_va); c->wp_va = 0; }
    }));
}

// ---- activation ------------------------------------------------------------------------------
// The window becomes the active one: WM_ACTIVATEAPP if the application was inactive, WM_NCACTIVATE,
// WM_ACTIVATE (WA_ACTIVE) and WM_SETFOCUS, in the order ShowWindow always sent them.
void AppendActivateSteps(std::vector<Step>& v, const std::shared_ptr<WindowManager>& wm, uint32_t tid, uint32_t hwnd) {
    auto was_inactive = std::make_shared<bool>(false);
    auto need = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_inactive, need](X86HybridExecutor&) {
        *was_inactive = !wm->app_active;
        *need = !wm->app_active || wm->ActiveWindow() != hwnd; // already the active window: nothing to say
        wm->app_active = true;
        wm->active_hwnd = wm->focus_hwnd = hwnd;
    }));
    auto if_need = [need] { return *need; };
    v.push_back(SendIf([was_inactive] { return *was_inactive; }, hwnd, WM_ACTIVATEAPP, 1u, tid));
    v.push_back(SendIf(if_need, hwnd, WM_NCACTIVATE, 1u, 0u));
    v.push_back(SendIf(if_need, hwnd, WM_ACTIVATE, 1u, 0u));
    v.push_back(SendIf(if_need, hwnd, WM_SETFOCUS, 0u, 0u));
}

// The active window is minimized: it stops being the active one and the application becomes inactive
// (the host's window is not minimized; the state is the game's view).
void AppendDeactivateSteps(std::vector<Step>& v, const std::shared_ptr<WindowManager>& wm, uint32_t tid, uint32_t hwnd) {
    auto was_active = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_active](X86HybridExecutor&) { *was_active = wm->ActiveWindow() == hwnd; }));
    auto cond = [was_active] { return *was_active; };
    v.push_back(SendIf(cond, hwnd, WM_NCACTIVATE, 0u, 0u));
    v.push_back(SendIf(cond, hwnd, WM_ACTIVATE, 0x00010000u, 0u)); // WA_INACTIVE, minimized
    v.push_back(SendIf(cond, hwnd, WM_ACTIVATEAPP, 0u, tid));
    v.push_back(SendIf(cond, hwnd, WM_KILLFOCUS, 0u, 0u));
    v.push_back(Act([wm, was_active](X86HybridExecutor&) { if (*was_active) wm->app_active = false; }));
}

// ---- ShowWindow ------------------------------------------------------------------------------
// Builds the steps of ShowWindow(hwnd, cmd). Returns false for an invalid window; `was` is whether it
// was visible before.
bool BuildShowSteps(const std::shared_ptr<WindowManager>& wm, uint32_t tid, uint32_t hwnd, uint32_t cmd,
                    std::vector<Step>& v, bool& was) {
    Window* w = wm->Find(hwnd);
    if (!w) return false;
    was = w->visible;
    if (cmd == 0u) { // SW_HIDE
        if (was) {
            w->visible = false;
            w->style &= ~kWsVisible;
            v.push_back(Send(hwnd, WM_SHOWWINDOW, 0u, 0u));
        }
        return true;
    }
    const bool minimize = cmd == 2u || cmd == 6u || cmd == 7u || cmd == 11u;
    const bool maximize = cmd == 3u;
    const bool restore = (cmd == 1u || cmd == 9u || cmd == 10u) && w->state != kStateRestored;
    const bool activate = cmd != 4u && cmd != 7u && cmd != 8u; // SW_SHOWNOACTIVATE/MINNOACTIVE/SHOWNA
    int target = minimize ? kStateMinimized : maximize ? kStateMaximized : restore ? (w->restore_to_max ? kStateMaximized : kStateRestored) : -1;
    if (target == w->state) target = -1;
    if (target < 0) {
        if (was) return true;
        // Plain show of a hidden window.
        w->visible = true;
        w->style |= kWsVisible;
        w->invalid = true;
        if (activate && w->parent == 0) wm->active_hwnd = wm->focus_hwnd = hwnd;
        for (const Msg& m : ShowMessages(*w, tid, activate)) v.push_back(Send(m.hwnd, m.message, m.wparam, m.lparam));
        return true;
    }
    if (!was) {
        w->visible = true;
        w->style |= kWsVisible;
        w->invalid = true;
        v.push_back(Send(hwnd, WM_SHOWWINDOW, 1u, 0u));
    }
    auto c = std::make_shared<PosCtx>();
    c->hwnd = hwnd;
    c->flags = kSwpNoZOrder | (activate ? 0u : kSwpNoActivate);
    c->new_state = target;
    uint32_t dw = 0, dh = 0;
    DesktopSize(dw, dh);
    if (target == kStateMinimized) {
        c->x = kMinimizedPos; c->y = kMinimizedPos; c->cx = kMinimizedW; c->cy = kMinimizedH;
    } else if (target == kStateMaximized) {
        c->x = 0; c->y = 0; c->cx = static_cast<int32_t>(dw); c->cy = static_cast<int32_t>(dh);
    } else {
        c->x = w->nx; c->y = w->ny; c->cx = w->nw; c->cy = w->nh;
    }
    AppendPosSteps(v, wm, c);
    if (w->parent == 0 || !(w->style & kWsChild)) {
        if (target == kStateMinimized) {
            if (cmd != 7u) AppendDeactivateSteps(v, wm, tid, hwnd);
        } else if (activate) {
            AppendActivateSteps(v, wm, tid, hwnd);
        }
    }
    return true;
}

// ---- DestroyWindow ---------------------------------------------------------------------------
// A visible window is hidden (WM_WINDOWPOSCHANGING/CHANGED), loses the activation and the focus,
// gets WM_DESTROY, then its children and owned windows are destroyed the same way, and last it gets
// WM_NCDESTROY. The window stays valid (IsWindow) until the procedure returned from WM_NCDESTROY.
void AppendDestroySteps(std::vector<Step>& v, const std::shared_ptr<WindowManager>& wm, uint32_t tid, uint32_t hwnd, bool top) {
    Window* w = wm->Find(hwnd);
    if (!w || w->destroying) return;
    w->destroying = true;
    if (top && w->visible) {
        auto c = std::make_shared<PosCtx>();
        c->hwnd = hwnd;
        c->flags = kSwpNoMove | kSwpNoSize | kSwpNoZOrder | kSwpNoActivate | kSwpHideWindow;
        AppendPosSteps(v, wm, c);
    }
    auto was_active = std::make_shared<bool>(false);
    auto had_focus = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_active, had_focus](X86HybridExecutor&) {
        *was_active = wm->active_hwnd == hwnd;
        *had_focus = wm->focus_hwnd == hwnd;
    }));
    auto active = [was_active] { return *was_active; };
    v.push_back(SendIf(active, hwnd, WM_NCACTIVATE, 0u, 0u));
    v.push_back(SendIf(active, hwnd, WM_ACTIVATE, 0u, 0u)); // WA_INACTIVE
    v.push_back(SendIf([had_focus] { return *had_focus; }, hwnd, WM_KILLFOCUS, 0u, 0u));
    v.push_back(Send(hwnd, WM_DESTROY, 0u, 0u));
    std::vector<uint32_t> kids;
    for (const auto& [h, k] : wm->windows) {
        if (!k.destroyed && !k.destroying && k.parent == hwnd) kids.push_back(h);
    }
    for (uint32_t k : kids) AppendDestroySteps(v, wm, tid, k, false);
    v.push_back(Send(hwnd, WM_NCDESTROY, 0u, 0u));
    v.push_back(Act([wm, hwnd](X86HybridExecutor&) {
        auto it = wm->windows.find(hwnd);
        if (it != wm->windows.end()) it->second.destroyed = true;
        if (wm->active_hwnd == hwnd) wm->active_hwnd = 0;
        if (wm->focus_hwnd == hwnd) wm->focus_hwnd = 0;
        if (wm->capture_hwnd == hwnd) wm->capture_hwnd = 0;
        wm->timers.erase(std::remove_if(wm->timers.begin(), wm->timers.end(), [hwnd](const Timer& t) { return t.hwnd == hwnd; }),
                         wm->timers.end());
        for (auto& [t, q] : wm->posted) {
            q.erase(std::remove_if(q.begin(), q.end(), [hwnd](const Msg& m) { return m.hwnd == hwnd; }), q.end());
        }
        for (auto tr = wm->tracks.begin(); tr != wm->tracks.end();) {
            if (tr->second.hwnd == hwnd) tr = wm->tracks.erase(tr); else ++tr;
        }
    }));
}

// ---- DefWindowProc ---------------------------------------------------------------------------
void DefProc(X86HybridExecutor& e, HybridCpuState& cpu, const std::shared_ptr<WindowManager>& wm, uint32_t hwnd,
             uint32_t msg, uint32_t wp, uint32_t lp) {
    Window* w = wm->Find(hwnd);
    const uint32_t tid = e.CurrentThreadId();
    switch (msg) {
        case WM_NCCREATE:
        case WM_ERASEBKGND:
        case WM_NCACTIVATE:
        case WM_QUERYENDSESSION:
        case WM_QUERYOPEN:
        case WM_NOTIFYFORMAT: // NFR_ANSI = 1
        case WM_MOUSEACTIVATE: // MA_ACTIVATE = 1
            cpu.regs[0] = 1u;
            return;
        case WM_NCHITTEST: {
            // lParam is the pointer in screen coordinates: inside the window it is the client area (an
            // icon has only a caption), outside it is nowhere.
            int32_t ox = 0, oy = 0;
            if (!w || !ScreenOrigin(*wm, hwnd, ox, oy)) { cpu.regs[0] = kHtNoWhere; return; }
            const int32_t px = static_cast<int16_t>(lp & 0xFFFFu), py = static_cast<int16_t>(lp >> 16);
            const bool inside = px >= ox && py >= oy && px < ox + w->w && py < oy + w->h;
            cpu.regs[0] = !inside ? kHtNoWhere : (w->state == kStateMinimized ? kHtCaption : kHtClient);
            return;
        }
        case WM_PAINT:
            if (w) w->invalid = false;
            cpu.regs[0] = 0u;
            return;
        case WM_CLOSE: {
            std::vector<Step> v;
            AppendDestroySteps(v, wm, tid, hwnd, true);
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SETTEXT:
            if (w) w->title = lp ? e.ReadGuestCString(lp, 4096) : std::string();
            cpu.regs[0] = w ? 1u : 0u;
            return;
        case WM_GETTEXTLENGTH:
            cpu.regs[0] = w ? static_cast<uint32_t>(w->title.size()) : 0u;
            return;
        case WM_GETTEXT: {
            if (!w || !lp || wp == 0) { cpu.regs[0] = 0u; return; }
            const size_t n = std::min<size_t>(w->title.size(), wp - 1u);
            std::string out = w->title.substr(0, n); // always NUL-terminated, truncated to the buffer
            e.WriteGuestBytes(lp, out.c_str(), n + 1u);
            cpu.regs[0] = static_cast<uint32_t>(n);
            return;
        }
        case WM_WINDOWPOSCHANGED: {
            // The default sends WM_SIZE and WM_MOVE for what changed in the client area.
            uint32_t pos[7]{};
            if (!w || !lp || !e.ReadGuestBytes(lp, pos, sizeof(pos))) { cpu.regs[0] = 0u; return; }
            const uint32_t fl = pos[6];
            std::vector<Step> v;
            if (!(fl & kSwpNoClientSize)) {
                const bool min = w->state == kStateMinimized;
                const uint32_t cw = min ? 0u : (pos[4] & 0xFFFFu), ch = min ? 0u : (pos[5] & 0xFFFFu);
                v.push_back(Send(hwnd, WM_SIZE, static_cast<uint32_t>(w->state), (ch << 16) | cw));
            }
            if (!(fl & kSwpNoClientMove)) v.push_back(Send(hwnd, WM_MOVE, 0u, ((pos[3] & 0xFFFFu) << 16) | (pos[2] & 0xFFFFu)));
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SYSCOMMAND: {
            const uint32_t sc = wp & 0xFFF0u;
            std::vector<Step> v;
            if (sc == kScClose) {
                v.push_back(Send(hwnd, WM_CLOSE, 0u, 0u));
            } else if (sc == kScMinimize || sc == kScMaximize || sc == kScRestore) {
                bool was = false;
                BuildShowSteps(wm, tid, hwnd, sc == kScMinimize ? 6u : sc == kScMaximize ? 3u : 9u, v, was);
            }
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SETCURSOR: {
            // A child offers the cursor to its parent first; a nonzero answer ends the processing. The
            // class cursor is not applied (the host owns the cursor, see host_cursor.hpp).
            if (w && (w->style & kWsChild) && w->parent != 0 && wm->Find(w->parent)) {
                auto r = std::make_shared<uint32_t>(0);
                std::vector<Step> v;
                v.push_back(Step{[parent = w->parent, wp, lp](X86HybridExecutor&, Msg& m) {
                                     m = Msg{parent, WM_SETCURSOR, wp, lp};
                                     return true;
                                 }, [r](uint32_t res) { *r = res; }});
                Run(e, cpu, wm, std::move(v), [r] { return *r; });
                return;
            }
            cpu.regs[0] = 0u;
            return;
        }
        default:
            // WM_CREATE, WM_DESTROY, WM_NCDESTROY, WM_NCCALCSIZE, WM_NCPAINT, WM_WINDOWPOSCHANGING,
            // WM_GETMINMAXINFO, WM_SHOWWINDOW, WM_ACTIVATE, WM_SETFOCUS, ...: nothing to do.
            cpu.regs[0] = 0u;
            return;
    }
}

} // namespace

void RegisterWindowShims(X86HybridExecutor& exec) {
    auto wm = std::make_shared<WindowManager>();

    // RegisterClassA(const WNDCLASSA*): style, lpfnWndProc, cbClsExtra, cbWndExtra, hInstance,
    // hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName.
    // RegisterClassExA(const WNDCLASSEXA*): cbSize first, then the same fields (+ hIconSm).
    for (bool ex : {false, true}) {
        exec.RegisterImportHandler(ex ? "RegisterClassExA" : "RegisterClassA", [wm, ex](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t p = 0;
            if (!e.Pop32(cpu, p)) return false;
            const uint32_t base = p + (ex ? 4u : 0u);
            WndClass c;
            uint32_t name = 0;
            e.ReadGuestU32(base + 0u, c.style);
            e.ReadGuestU32(base + 4u, c.wndproc);
            e.ReadGuestU32(base + 8u, c.class_extra);
            e.ReadGuestU32(base + 12u, c.extra_bytes);
            e.ReadGuestU32(base + 16u, c.hinstance);
            e.ReadGuestU32(base + 20u, c.icon);
            e.ReadGuestU32(base + 24u, c.cursor);
            e.ReadGuestU32(base + 28u, c.background);
            e.ReadGuestU32(base + 32u, c.menu_name);
            e.ReadGuestU32(base + 36u, name);
            const uint32_t atom = wm->next_atom++;
            c.atom = atom;
            const std::string key = ClassKey(e, name);
            wm->classes[key] = c;
            wm->classes["#" + std::to_string(atom)] = c;
            wm->atoms[atom] = key;
            if (TraceWnd()) std::fprintf(stderr, "[wnd] class '%s' atom=0x%x wndproc=0x%08x\n", key.c_str(), atom, c.wndproc);
            cpu.regs[0] = atom;
            return true;
        });
    }
    exec.RegisterImportHandler("UnregisterClassA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        cpu.regs[0] = wm->classes.erase(ClassKey(e, a[0])) ? 1u : 0u;
        return true;
    });

    // CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight,
    //                 hWndParent, hMenu, hInstance, lpParam).
    // Creation messages are not sent: the window procedures seen so far only find their object
    // through GWL_USERDATA, which is set after CreateWindowEx returns.
    exec.RegisterImportHandler("CreateWindowExA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[12]{};
        if (!PopN(cpu, e, a, 12)) return false;
        Window w;
        w.hwnd = wm->next_hwnd;
        wm->next_hwnd += kHwndStep;
        auto cls = wm->classes.find(ClassKey(e, a[1]));
        w.wndproc = (cls != wm->classes.end()) ? cls->second.wndproc : 0u;
        w.ex_style = a[0];
        w.style = a[3];
        if (a[4] != kCwUseDefault) w.x = static_cast<int32_t>(a[4]);
        if (a[5] != kCwUseDefault) w.y = static_cast<int32_t>(a[5]);
        if (a[6] != kCwUseDefault) w.w = static_cast<int32_t>(a[6]);
        if (a[7] != kCwUseDefault) w.h = static_cast<int32_t>(a[7]);
        w.parent = a[8];
        w.id = a[9];
        w.hinstance = a[10];
        w.owner_tid = e.CurrentThreadId();
        w.visible = (w.style & kWsVisible) != 0;
        w.invalid = w.visible;
        const std::string cls_name = (a[1] > 0xFFFFu) ? e.ReadGuestCString(a[1]) : ClassKey(e, a[1]);
        const std::string title = a[2] ? e.ReadGuestCString(a[2]) : "";
        w.title = title;
        std::printf("[x86 CreateWindowExA] class='%s' title='%s' style=0x%x size=%dx%d wndproc=0x%08x -> hwnd=0x%08x\n",
                    cls_name.c_str(), title.c_str(), w.style, w.w, w.h, w.wndproc, w.hwnd);
        wm->windows[w.hwnd] = w;
        cpu.regs[0] = w.hwnd;
        return true;
    });
    // DestroyWindow(hWnd): see AppendDestroySteps. A thread cannot destroy another thread's window and
    // the desktop cannot be destroyed (ERROR_ACCESS_DENIED).
    exec.RegisterImportHandler("DestroyWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window* w = wm->Find(h);
        if (!w) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        if (w->owner_tid != e.CurrentThreadId()) { SetLastError(kErrAccessDenied); cpu.regs[0] = 0u; return true; }
        if (w->destroying) { cpu.regs[0] = 1u; return true; }
        std::vector<Step> v;
        AppendDestroySteps(v, wm, e.CurrentThreadId(), h, true);
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    exec.RegisterImportHandler("IsWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = (h == kDesktopHwnd || wm->Find(h)) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindowVisible", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window* w = wm->Find(h);
        cpu.regs[0] = (h == kDesktopHwnd || (w && w->visible)) ? 1u : 0u;
        return true;
    });

    // GetWindowLongA / SetWindowLongA (SetWindowLong returns the previous value).
    auto long_slot = [](Window& w, uint32_t idx) -> uint32_t* {
        switch (idx) {
            case kGwlWndProc: return &w.wndproc;
            case kGwlHInstance: return &w.hinstance;
            case kGwlId: return &w.id;
            case kGwlStyle: return &w.style;
            case kGwlExStyle: return &w.ex_style;
            case kGwlUserData: return &w.userdata;
            default: return (idx < 0x10000u) ? &w.extra[idx] : nullptr;
        }
    };
    exec.RegisterImportHandler("GetWindowLongA", [wm, long_slot](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window* w = wm->Find(a[0]);
        uint32_t* slot = w ? long_slot(*w, a[1]) : nullptr;
        cpu.regs[0] = slot ? *slot : 0u;
        return true;
    });
    exec.RegisterImportHandler("SetWindowLongA", [wm, long_slot](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        Window* w = wm->Find(a[0]);
        uint32_t* slot = w ? long_slot(*w, a[1]) : nullptr;
        cpu.regs[0] = slot ? *slot : 0u;
        if (slot) {
            *slot = a[2];
            if (a[1] == kGwlStyle) w->visible = (a[2] & kWsVisible) != 0 ? true : w->visible;
        }
        if (TraceWnd()) std::fprintf(stderr, "[wnd] SetWindowLong hwnd=0x%x idx=%d val=0x%x\n", a[0], static_cast<int32_t>(a[1]), a[2]);
        return true;
    });

    // ShowWindow(hWnd, nCmdShow): returns whether the window was visible before. Show and hide keep the
    // messages they always sent; minimize, maximize and restore go through WM_WINDOWPOSCHANGING/CHANGED
    // (WM_SIZE with SIZE_MINIMIZED/MAXIMIZED/RESTORED) and the activation messages (BuildShowSteps).
    exec.RegisterImportHandler("ShowWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        if (TraceWnd()) std::fprintf(stderr, "[wnd] ShowWindow hwnd=0x%x cmd=%u\n", a[0], a[1]);
        std::vector<Step> v;
        bool was = false;
        if (!BuildShowSteps(wm, e.CurrentThreadId(), a[0], a[1], v, was)) {
            SetLastError(kErrInvalidWindowHandle);
            cpu.regs[0] = 0u;
            return true;
        }
        Run(e, cpu, wm, std::move(v), [was] { return was ? 1u : 0u; });
        return true;
    });
    // SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags)
    exec.RegisterImportHandler("SetWindowPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[7]{};
        if (!PopN(cpu, e, a, 7)) return false;
        Window* w = wm->Find(a[0]);
        if (!w) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        const uint32_t fl = a[6];
        std::vector<Step> v;
        if ((fl & kSwpShowWindow) && !w->visible) {
            // Becoming visible: the geometry is applied first and the window gets the show messages.
            if (!(fl & kSwpNoMove)) { w->x = static_cast<int32_t>(a[2]); w->y = static_cast<int32_t>(a[3]); }
            if (!(fl & kSwpNoSize)) { w->w = static_cast<int32_t>(a[4]); w->h = static_cast<int32_t>(a[5]); }
            w->visible = true;
            w->style |= kWsVisible;
            w->invalid = true;
            const bool activate = !(fl & kSwpNoActivate);
            if (activate && w->parent == 0) wm->active_hwnd = wm->focus_hwnd = a[0];
            for (const Msg& m : ShowMessages(*w, e.CurrentThreadId(), activate)) v.push_back(Send(m.hwnd, m.message, m.wparam, m.lparam));
        } else if ((fl & kSwpHideWindow) && w->visible) {
            if (!(fl & kSwpNoMove)) { w->x = static_cast<int32_t>(a[2]); w->y = static_cast<int32_t>(a[3]); }
            if (!(fl & kSwpNoSize)) { w->w = static_cast<int32_t>(a[4]); w->h = static_cast<int32_t>(a[5]); }
            w->visible = false;
            w->style &= ~kWsVisible;
            v.push_back(Send(a[0], WM_SHOWWINDOW, 0u, 0u));
        } else {
            auto c = std::make_shared<PosCtx>();
            c->hwnd = a[0]; c->after = a[1];
            c->x = static_cast<int32_t>(a[2]); c->y = static_cast<int32_t>(a[3]);
            c->cx = static_cast<int32_t>(a[4]); c->cy = static_cast<int32_t>(a[5]);
            c->flags = fl & ~(kSwpShowWindow | kSwpHideWindow); // already in that state
            AppendPosSteps(v, wm, c);
        }
        if (TraceWnd()) std::fprintf(stderr, "[wnd] SetWindowPos hwnd=0x%x %dx%d at %d,%d flags=0x%x\n", a[0], static_cast<int32_t>(a[4]), static_cast<int32_t>(a[5]), static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]), fl);
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    // MoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint) is SetWindowPos(NOZORDER | NOACTIVATE) that also
    // repaints the window when bRepaint.
    exec.RegisterImportHandler("MoveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        if (!wm->Find(a[0])) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        auto c = std::make_shared<PosCtx>();
        c->hwnd = a[0];
        c->x = static_cast<int32_t>(a[1]); c->y = static_cast<int32_t>(a[2]);
        c->cx = static_cast<int32_t>(a[3]); c->cy = static_cast<int32_t>(a[4]);
        c->flags = kSwpNoZOrder | kSwpNoActivate | (a[5] ? 0u : kSwpNoRedraw);
        std::vector<Step> v;
        AppendPosSteps(v, wm, c);
        const uint32_t h = a[0];
        const bool repaint = a[5] != 0;
        v.push_back(Act([wm, h, repaint](X86HybridExecutor&) {
            if (Window* w = wm->Find(h)) { if (repaint && w->visible) w->invalid = true; }
        }));
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    // The desktop is the host's primary display; an icon's client area is empty and its window
    // rectangle sits at (-32000, -32000).
    for (bool client : {false, true}) {
        exec.RegisterImportHandler(client ? "GetClientRect" : "GetWindowRect", [wm, client](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            Window* w = wm->Find(a[0]);
            int32_t x = (w && !client) ? w->x : 0, y = (w && !client) ? w->y : 0;
            int32_t cw = w ? w->w : 1024, ch = w ? w->h : 768;
            if (a[0] == kDesktopHwnd) {
                uint32_t dw = 0, dh = 0;
                DesktopSize(dw, dh);
                x = 0; y = 0; cw = static_cast<int32_t>(dw); ch = static_cast<int32_t>(dh);
            } else if (w && client && w->state == kStateMinimized) {
                cw = 0; ch = 0;
            }
            if (a[1]) {
                const int32_t r[4] = {x, y, x + cw, y + ch};
                e.WriteGuestBytes(a[1], r, sizeof(r));
            }
            cpu.regs[0] = 1u;
            return true;
        });
    }

    // Pointer coordinates. A top-level window's x,y is its screen origin (its client area starts
    // there: GetClientRect and GetWindowRect have the same size); a child's is relative to its parent.
    auto screen_origin = [wm](uint32_t hwnd, int32_t& ox, int32_t& oy) -> bool { return ScreenOrigin(*wm, hwnd, ox, oy); };
    exec.RegisterImportHandler("GetCursorPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t pt = 0;
        if (!e.Pop32(cpu, pt)) return false;
        if (!pt) { cpu.regs[0] = 0u; return true; }
        int32_t sx = 0, sy = 0;
        CursorScreenPos(e, *wm, sx, sy);
        const int32_t r[2] = {sx, sy};
        e.WriteGuestBytes(pt, r, sizeof(r));
        cpu.regs[0] = 1u;
        return true;
    });
    for (bool to_screen : {true, false}) {
        exec.RegisterImportHandler(to_screen ? "ClientToScreen" : "ScreenToClient",
                                   [screen_origin, to_screen](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t hwnd = 0, pt = 0;
            if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, pt)) return false;
            int32_t ox = 0, oy = 0, p[2]{};
            if (!pt || !screen_origin(hwnd, ox, oy) || !e.ReadGuestBytes(pt, p, sizeof(p))) { cpu.regs[0] = 0u; return true; }
            p[0] += to_screen ? ox : -ox;
            p[1] += to_screen ? oy : -oy;
            e.WriteGuestBytes(pt, p, sizeof(p));
            cpu.regs[0] = 1u;
            return true;
        });
    }

    // Painting: InvalidateRect marks the window; UpdateWindow sends WM_PAINT at once when the
    // window is visible and invalid; BeginPaint/ValidateRect/DefWindowProc(WM_PAINT) validate.
    exec.RegisterImportHandler("InvalidateRect", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        if (a[0] == 0) {
            for (auto& [h, w] : wm->windows) w.invalid = true;
        } else if (Window* w = wm->Find(a[0])) {
            w->invalid = true;
        }
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("ValidateRect", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        if (Window* w = wm->Find(a[0])) w->invalid = false;
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("UpdateWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window* w = wm->Find(h);
        if (!w) { cpu.regs[0] = 0u; return true; }
        if (w->visible && w->invalid && w->wndproc) {
            auto msgs = std::make_shared<std::vector<Msg>>(std::vector<Msg>{{h, WM_PAINT, 0u, 0u}});
            SendChain(e, cpu, wm, h, msgs, 0, 1u, false);
            return true;
        }
        cpu.regs[0] = 1u;
        return true;
    });
    // BeginPaint(hWnd, LPPAINTSTRUCT): hdc, fErase, rcPaint, fRestore, fIncUpdate, rgbReserved[32].
    exec.RegisterImportHandler("BeginPaint", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window* w = wm->Find(a[0]);
        if (w) w->invalid = false;
        if (a[1]) {
            std::vector<uint8_t> z(64, 0);
            e.WriteGuestBytes(a[1], z.data(), z.size());
            e.WriteGuestU32(a[1], kMainHdc);
            e.WriteGuestU32(a[1] + 16u, static_cast<uint32_t>(w ? w->w : 1024));
            e.WriteGuestU32(a[1] + 20u, static_cast<uint32_t>(w ? w->h : 768));
        }
        cpu.regs[0] = kMainHdc;
        return true;
    });
    exec.RegisterImportHandler("EndPaint", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        cpu.regs[0] = 1u;
        return true;
    });

    // Sending: the window procedure runs before the call returns.
    exec.RegisterImportHandler("SendMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        SendOne(e, cpu, wm, Msg{a[0], a[1], a[2], a[3]});
        return true;
    });
    exec.RegisterImportHandler("CallWindowProcA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        if (!a[0]) { cpu.regs[0] = 0u; return true; }
        e.CallGuest(a[0], {a[1], a[2], a[3], a[4]});
        return true;
    });
    // DefWindowProcA(hWnd, Msg, wParam, lParam): the default processing (DefProc).
    exec.RegisterImportHandler("DefWindowProcA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        DefProc(e, cpu, wm, a[0], a[1], a[2], a[3]);
        return true;
    });

    // Posting and the message loop.
    exec.RegisterImportHandler("PostMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        Window* w = a[0] ? wm->Find(a[0]) : nullptr;
        if (a[0] && !w) { cpu.regs[0] = 0u; return true; }
        Msg pm{a[0], a[1], a[2], a[3]};
        StampMsg(e, *wm, pm);
        wm->posted[w ? w->owner_tid : e.CurrentThreadId()].push_back(pm);
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("PostQuitMessage", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t code = 0;
        if (!e.Pop32(cpu, code)) return false;
        Msg qm{0u, WM_QUIT, code, 0u};
        StampMsg(e, *wm, qm);
        wm->posted[e.CurrentThreadId()].push_back(qm);
        cpu.regs[0] = 0u;
        return true;
    });
    // PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg)
    exec.RegisterImportHandler("PeekMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        Msg m;
        if (!NextMessage(e, *wm, e.CurrentThreadId(), a[1], a[2], a[3], (a[4] & 1u) != 0, m)) {
            cpu.regs[0] = 0u;
            return true;
        }
        WriteMsg(e, a[0], m);
        cpu.regs[0] = 1u;
        return true;
    });
    // GetMessageA(lpMsg, hWnd, min, max): blocks until a message; FALSE for WM_QUIT.
    exec.RegisterImportHandler("GetMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        Msg m;
        const uint32_t tid = e.CurrentThreadId();
        if (!NextMessage(e, *wm, tid, a[1], a[2], a[3], true, m)) {
            e.BlockAndRetryImport(NextTimerDue(*wm, tid));
            return true;
        }
        WriteMsg(e, a[0], m);
        cpu.regs[0] = (m.message == WM_QUIT) ? 0u : 1u;
        return true;
    });
    // WaitMessage: blocks the thread until its queue has something (or a timer is due).
    exec.RegisterImportHandler("WaitMessage", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        Msg m;
        const uint32_t tid = e.CurrentThreadId();
        if (!NextMessage(e, *wm, tid, 0u, 0u, 0u, false, m)) {
            e.BlockAndRetryImport(NextTimerDue(*wm, tid));
            return true;
        }
        cpu.regs[0] = 1u;
        return true;
    });
    // DispatchMessageA(const MSG*): runs the window procedure (or a WM_TIMER callback).
    exec.RegisterImportHandler("DispatchMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        Msg m;
        uint32_t time = 0;
        if (!p || !e.ReadGuestU32(p, m.hwnd) || !e.ReadGuestU32(p + 4u, m.message) || !e.ReadGuestU32(p + 8u, m.wparam) ||
            !e.ReadGuestU32(p + 12u, m.lparam)) {
            cpu.regs[0] = 0u;
            return true;
        }
        e.ReadGuestU32(p + 16u, time);
        if (m.message == WM_TIMER && m.lparam) {
            e.CallGuest(m.lparam, {m.hwnd, WM_TIMER, m.wparam, time});
            return true;
        }
        SendOne(e, cpu, wm, m);
        return true;
    });

    // TranslateMessage(const MSG*): in Windows it posts WM_CHAR for a translated WM_KEYDOWN. Here the
    // host already posted the character (from the text the OS composed, in cp1252) right after the
    // key message, so this posts nothing and a character never arrives twice. Like Windows, it returns
    // nonzero for every key message (WM_KEYDOWN..WM_SYSKEYUP) and zero for anything else.
    exec.RegisterImportHandler("TranslateMessage", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0, message = 0;
        if (!e.Pop32(cpu, p)) return false;
        cpu.regs[0] = (p && e.ReadGuestU32(p + 4u, message) && message >= 0x0100u && message <= 0x0105u) ? 1u : 0u;
        return true;
    });

    // Keyboard state. GetKeyState is input-synchronized (advances as the guest retrieves key
    // messages); GetAsyncKeyState is the real-time table.
    exec.RegisterImportHandler("GetKeyState", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t vk = 0;
        if (!e.Pop32(cpu, vk)) return false;
        cpu.regs[0] = static_cast<uint32_t>(static_cast<uint16_t>(e.SyncKeyState(vk)));
        return true;
    });
    exec.RegisterImportHandler("GetAsyncKeyState", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t vk = 0;
        if (!e.Pop32(cpu, vk)) return false;
        cpu.regs[0] = static_cast<uint32_t>(static_cast<uint16_t>(e.AsyncKeyState(vk)));
        return true;
    });
    exec.RegisterImportHandler("GetKeyboardState", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        uint8_t st[256];
        e.SyncKeyboardState(st);
        if (p) e.WriteGuestBytes(p, st, sizeof(st));
        cpu.regs[0] = p ? 1u : 0u;
        return true;
    });
    // Focus and activation: the first window and "no window" while the host app is in background.
    for (const char* name : {"GetActiveWindow", "GetForegroundWindow"}) {
        exec.RegisterImportHandler(name, [wm](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            cpu.regs[0] = wm->ActiveWindow();
            return true;
        });
    }
    exec.RegisterImportHandler("GetFocus", [wm](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = wm->FocusWindow();
        return true;
    });
    // SetActiveWindow(hWnd) activates the top-level window of hWnd and returns the previously active one
    // (NULL: none). Activating another window sends the old one WM_NCACTIVATE(FALSE), WM_ACTIVATE
    // (WA_INACTIVE, lParam = the new window) and WM_KILLFOCUS, then the new one WM_NCACTIVATE(TRUE),
    // WM_ACTIVATE (WA_ACTIVE, lParam = the old one) and WM_SETFOCUS. Already active: no messages. While the
    // host app is in the background only the state changes (the host sends WM_ACTIVATEAPP).
    // SetFocus below still changes state only.
    exec.RegisterImportHandler("SetActiveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (!wm->Find(h)) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        const uint32_t target = RootOf(*wm, h);
        const uint32_t prev = wm->ActiveWindow();
        if (!wm->app_active) {
            wm->active_hwnd = wm->focus_hwnd = target;
            cpu.regs[0] = prev;
            return true;
        }
        if (prev == target) { cpu.regs[0] = prev; return true; }
        const uint32_t old_focus = wm->FocusWindow();
        wm->active_hwnd = wm->focus_hwnd = target;
        std::vector<Step> v;
        if (prev && wm->Find(prev)) {
            v.push_back(Send(prev, WM_NCACTIVATE, 0u, 0u));
            v.push_back(Send(prev, WM_ACTIVATE, 0u, target)); // WA_INACTIVE
            if (old_focus == prev) v.push_back(Send(prev, WM_KILLFOCUS, target, 0u));
        }
        v.push_back(Send(target, WM_NCACTIVATE, 1u, 0u));
        v.push_back(Send(target, WM_ACTIVATE, 1u, prev)); // WA_ACTIVE
        v.push_back(Send(target, WM_SETFOCUS, old_focus, 0u));
        Run(e, cpu, wm, std::move(v), [prev] { return prev; });
        return true;
    });
    exec.RegisterImportHandler("SetFocus", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = wm->FocusWindow();
        if (wm->Find(h)) wm->focus_hwnd = h;
        return true;
    });
    exec.RegisterImportHandler("SetForegroundWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (wm->Find(h)) { wm->active_hwnd = h; wm->focus_hwnd = h; }
        cpu.regs[0] = 1u;
        return true;
    });

    // Layout helpers for the guest's US keyboard (GetKeyboardLayout = 0x04090409).
    for (const char* name : {"MapVirtualKeyA", "MapVirtualKeyW"}) {
        exec.RegisterImportHandler(name, [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            cpu.regs[0] = win32kbd::MapVirtualKeyUs(a[0], a[1]);
            return true;
        });
    }
    for (const char* name : {"MapVirtualKeyExA", "MapVirtualKeyExW"}) {
        exec.RegisterImportHandler(name, [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[3]{};
            if (!PopN(cpu, e, a, 3)) return false;
            cpu.regs[0] = win32kbd::MapVirtualKeyUs(a[0], a[1]);
            return true;
        });
    }
    exec.RegisterImportHandler("VkKeyScanA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t ch = 0;
        if (!e.Pop32(cpu, ch)) return false;
        cpu.regs[0] = win32kbd::VkKeyScanUs(static_cast<uint8_t>(ch));
        return true;
    });
    // ToAscii(uVirtKey, uScanCode, lpKeyState, lpChar, uFlags): 1 char (low byte of *lpChar), or 0.
    exec.RegisterImportHandler("ToAscii", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        uint8_t st[256] = {};
        if (a[2]) e.ReadGuestBytes(a[2], st, sizeof(st));
        uint8_t ch = 0;
        const int n = win32kbd::ToAsciiUs(a[0], st, ch);
        if (n && a[3]) { const uint16_t w = ch; e.WriteGuestBytes(a[3], &w, 2); }
        cpu.regs[0] = static_cast<uint32_t>(n);
        return true;
    });

    // TrackMouseEvent(TRACKMOUSEEVENT{cbSize = 16, dwFlags, hwndTrack, dwHoverTime}). Windows tracks one
    // window per thread. TME_LEAVE posts WM_MOUSELEAVE once, when the pointer leaves the window (the host
    // reports it with PostHostWindowEvent(WM_MOUSELEAVE)); if the pointer is already out it is posted at
    // once. TME_CANCEL drops the request, TME_QUERY reports it. TME_HOVER/TME_NONCLIENT are recorded and
    // reported by TME_QUERY, but WM_MOUSEHOVER / WM_NCMOUSELEAVE are never generated.
    exec.RegisterImportHandler("TrackMouseEvent", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        uint32_t t[4]{};
        if (!p || !e.ReadGuestBytes(p, t, sizeof(t)) || t[0] != 16u) {
            SetLastError(kErrInvalidParameter);
            cpu.regs[0] = 0u;
            return true;
        }
        const uint32_t tid = e.CurrentThreadId();
        const uint32_t flags = t[1], hwnd = t[2];
        if (flags & kTmeQuery) {
            auto it = wm->tracks.find(tid);
            const bool mine = it != wm->tracks.end();
            const uint32_t out[4] = {16u, mine ? it->second.flags : 0u, mine ? it->second.hwnd : 0u, mine ? it->second.hover_ms : 0u};
            e.WriteGuestBytes(p, out, sizeof(out));
            cpu.regs[0] = 1u;
            return true;
        }
        if (!wm->Find(hwnd)) {
            SetLastError(kErrInvalidWindowHandle);
            cpu.regs[0] = 0u;
            return true;
        }
        if (flags & kTmeCancel) {
            auto it = wm->tracks.find(tid);
            if (it != wm->tracks.end() && it->second.hwnd == hwnd) {
                it->second.flags &= ~(flags & ~kTmeCancel);
                if (!(it->second.flags & (kTmeHover | kTmeLeave))) wm->tracks.erase(it);
            }
            cpu.regs[0] = 1u;
            return true;
        }
        MouseTrack& tr = wm->tracks[tid];
        if (tr.hwnd != hwnd) tr = MouseTrack{hwnd, 0u, 400u}; // a new window replaces the tracked one
        tr.flags |= flags & (kTmeHover | kTmeLeave | kTmeNonClient);
        if (flags & kTmeHover) tr.hover_ms = (t[3] == 0xFFFFFFFFu || t[3] == 0u) ? 400u : t[3];
        if ((flags & kTmeLeave) && !wm->mouse_inside) {
            Msg m{hwnd, WM_MOUSELEAVE, 0u, 0u}; // the pointer is already out of the window
            StampMsg(e, *wm, m);
            wm->posted[tid].push_back(m);
            tr.flags &= ~kTmeLeave;
            if (!(tr.flags & (kTmeHover | kTmeNonClient))) wm->tracks.erase(tid);
        }
        cpu.regs[0] = 1u;
        return true;
    });

    // ---- the rest of the window API ----
    exec.RegisterImportHandler("GetDesktopWindow", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = kDesktopHwnd;
        return true;
    });
    // IsIconic / IsZoomed: the window is in that state (FALSE for a window that does not exist).
    for (bool zoomed : {false, true}) {
        exec.RegisterImportHandler(zoomed ? "IsZoomed" : "IsIconic", [wm, zoomed](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t h = 0;
            if (!e.Pop32(cpu, h)) return false;
            Window* w = wm->Find(h);
            cpu.regs[0] = (w && w->state == (zoomed ? kStateMaximized : kStateMinimized)) ? 1u : 0u;
            return true;
        });
    }
    // GetWindowPlacement(hWnd, WINDOWPLACEMENT{length = 44, flags, showCmd, ptMinPosition, ptMaxPosition,
    // rcNormalPosition}). rcNormalPosition is the restored rectangle (in the parent's coordinates for a child).
    exec.RegisterImportHandler("GetWindowPlacement", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window* w = wm->Find(a[0]);
        uint32_t len = 0;
        if (!w) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        if (!a[1] || !e.ReadGuestU32(a[1], len) || len != 44u) { SetLastError(kErrInvalidParameter); cpu.regs[0] = 0u; return true; }
        const bool restored = w->state == kStateRestored;
        const int32_t rc[4] = {restored ? w->x : w->nx, restored ? w->y : w->ny,
                               (restored ? w->x : w->nx) + (restored ? w->w : w->nw),
                               (restored ? w->y : w->ny) + (restored ? w->h : w->nh)};
        const uint32_t out[11] = {44u, (w->state == kStateMinimized && w->restore_to_max) ? 2u : 0u, // WPF_RESTORETOMAXIMIZED
                                  w->state == kStateMinimized ? 2u : w->state == kStateMaximized ? 3u : 1u, // SW_SHOWMINIMIZED/MAXIMIZED/NORMAL
                                  0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                  static_cast<uint32_t>(rc[0]), static_cast<uint32_t>(rc[1]),
                                  static_cast<uint32_t>(rc[2]), static_cast<uint32_t>(rc[3])};
        e.WriteGuestBytes(a[1], out, sizeof(out));
        cpu.regs[0] = 1u;
        return true;
    });
    // GetAncestor(hWnd, gaFlags): GA_PARENT = 1 (the desktop for a top-level window), GA_ROOT = 2 (the
    // top-level window), GA_ROOTOWNER = 3 (follows owners too). NULL for the desktop or a bad handle.
    exec.RegisterImportHandler("GetAncestor", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window* w = wm->Find(a[0]);
        if (!w || a[1] < 1u || a[1] > 3u) {
            if (a[0] != kDesktopHwnd) SetLastError(a[1] >= 1u && a[1] <= 3u ? kErrInvalidWindowHandle : kErrInvalidParameter);
            cpu.regs[0] = 0u;
            return true;
        }
        if (a[1] == 1u) {
            cpu.regs[0] = (w->parent != 0 && (w->style & kWsChild) && wm->Find(w->parent)) ? w->parent : kDesktopHwnd;
        } else if (a[1] == 2u) {
            cpu.regs[0] = RootOf(*wm, a[0]);
        } else {
            uint32_t cur = a[0];
            for (int depth = 0; depth < 32; ++depth) {
                Window* c = wm->Find(cur);
                if (!c || c->parent == 0 || !wm->Find(c->parent)) break;
                cur = c->parent;
            }
            cpu.regs[0] = cur;
        }
        return true;
    });
    // RegisterWindowMessageA(lpString): one id in 0xC000..0xFFFF per name, ignoring case.
    exec.RegisterImportHandler("RegisterWindowMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t sp = 0;
        if (!e.Pop32(cpu, sp)) return false;
        std::string name = sp ? e.ReadGuestCString(sp, 300) : std::string();
        if (name.empty() || name.size() > 255u) { SetLastError(kErrInvalidParameter); cpu.regs[0] = 0u; return true; }
        for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        auto it = wm->registered_messages.find(name);
        if (it == wm->registered_messages.end()) {
            if (wm->next_registered_message > 0xFFFFu) { SetLastError(kErrNotEnoughMemory); cpu.regs[0] = 0u; return true; }
            it = wm->registered_messages.emplace(name, wm->next_registered_message++).first;
        }
        cpu.regs[0] = it->second;
        return true;
    });
    // GetClassInfoA(hInstance, lpClassName, LPWNDCLASSA): a class of that instance (or CS_GLOBALCLASS); fills the
    // WNDCLASS except lpszClassName, which Windows leaves alone, and returns the class atom.
    exec.RegisterImportHandler("GetClassInfoA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = wm->classes.find(ClassKey(e, a[1]));
        if (it == wm->classes.end() || !a[2] || !((it->second.hinstance == a[0]) || (it->second.style & kCsGlobalClass))) {
            SetLastError(kErrClassDoesNotExist);
            cpu.regs[0] = 0u;
            return true;
        }
        const WndClass& c = it->second;
        const uint32_t out[9] = {c.style, c.wndproc, c.class_extra, c.extra_bytes, c.hinstance, c.icon, c.cursor, c.background, c.menu_name};
        e.WriteGuestBytes(a[2], out, sizeof(out));
        cpu.regs[0] = c.atom;
        return true;
    });
    // Mouse capture: SetCapture returns the previous capture window (NULL: none) and the previous one gets
    // WM_CAPTURECHANGED (lParam = the new capture window); while it is set the host's mouse messages go to the
    // capturing window. The host pointer itself is not grabbed, and SetCursorPos is left to the UI shims
    // (the host has no way to move the pointer).
    exec.RegisterImportHandler("SetCapture", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (!wm->Find(h)) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        const uint32_t prev = wm->Find(wm->capture_hwnd) ? wm->capture_hwnd : 0u;
        wm->capture_hwnd = h;
        std::vector<Step> v;
        if (prev && prev != h) v.push_back(Send(prev, WM_CAPTURECHANGED, 0u, h));
        Run(e, cpu, wm, std::move(v), [prev] { return prev; });
        return true;
    });
    exec.RegisterImportHandler("ReleaseCapture", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        const uint32_t prev = wm->Find(wm->capture_hwnd) ? wm->capture_hwnd : 0u;
        wm->capture_hwnd = 0;
        std::vector<Step> v;
        if (prev) v.push_back(Send(prev, WM_CAPTURECHANGED, 0u, 0u));
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    exec.RegisterImportHandler("GetCapture", [wm](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = wm->Find(wm->capture_hwnd) ? wm->capture_hwnd : 0u;
        return true;
    });

    // SetTimer(hWnd, nIDEvent, uElapse, lpTimerFunc) / KillTimer(hWnd, uIDEvent)
    exec.RegisterImportHandler("SetTimer", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        const uint32_t id = a[0] ? a[1] : wm->next_timer_id++;
        for (auto it = wm->timers.begin(); it != wm->timers.end(); ++it) {
            if (it->hwnd == a[0] && it->id == id) { wm->timers.erase(it); break; }
        }
        Timer t;
        t.hwnd = a[0];
        t.id = id;
        t.proc = a[3];
        t.owner_tid = e.CurrentThreadId();
        t.interval_us = static_cast<uint64_t>(a[2] < 10u ? 10u : a[2]) * 1000u; // USER_TIMER_MINIMUM
        t.due_us = e.PeekVirtualMicros() + t.interval_us;
        wm->timers.push_back(t);
        if (TraceWnd()) std::fprintf(stderr, "[wnd] SetTimer hwnd=0x%x id=0x%x ms=%u proc=0x%08x\n", a[0], id, a[2], a[3]);
        cpu.regs[0] = id ? id : 1u;
        return true;
    });
    exec.RegisterImportHandler("KillTimer", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        bool found = false;
        for (auto it = wm->timers.begin(); it != wm->timers.end(); ++it) {
            if (it->hwnd == a[0] && it->id == a[1]) { wm->timers.erase(it); found = true; break; }
        }
        cpu.regs[0] = found ? 1u : 0u;
        return true;
    });
}

} // namespace macky
