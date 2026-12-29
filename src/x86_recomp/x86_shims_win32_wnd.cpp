// USER32 window manager for x86 guest code: window classes, windows with real window procedures,
// per-thread message queues, WM_PAINT, timers and DefWindowProc, over the model shared with the
// x64 executor (macky/win32_window.hpp, X86HybridExecutor::Windows()).
//
// Window procedures are guest code, so every "send" (SendMessage, UpdateWindow, ShowWindow,
// DispatchMessage, CallWindowProc) uses X86HybridExecutor::CallGuest: the import returns only
// after the guest procedure did. Several messages in a row (ShowWindow) chain those calls.
//
// Games built on a message loop often render inside WM_PAINT (InvalidateRect + UpdateWindow
// every tick); without a real wndproc dispatch they load forever without drawing a frame.
//
// The state (windows, their ShowWindow state, activation, focus, capture, TrackMouseEvent, queues,
// timers) lives in the shared model; this file moves arguments between the 32-bit guest stack and
// it, builds the message sequences Windows sends (Step lists) and runs them with CallGuest. The host
// window follows through HostWindowHooks (create / move / show / destroy / activate / title).

#include "x86_shims_win32_wnd.hpp"
#include "x86_shims_ui_system.hpp"

#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kFirstHwnd = 0x00010010u; // the first window keeps the hwnd older shims return
constexpr uint32_t kMainHdc = 0x00020010u;
constexpr uint32_t kCwUseDefault32 = 0x80000000u;
constexpr uint32_t kDesktopHwnd = 0x00010004u; // never collides with kFirstHwnd + n * 0x10

using win32wnd::HostWindowHooks;
using win32wnd::Message;
using win32wnd::Window;
using win32wnd::WindowManager;
using namespace win32wnd; // WM_*, WS_*, SWP_*, SIZE_*, TME_*, HT*, SC_*

constexpr uint32_t kGwlWndProc = 0xFFFFFFFCu, kGwlHInstance = 0xFFFFFFFAu, kGwlId = 0xFFFFFFF4u,
                   kGwlStyle = 0xFFFFFFF0u, kGwlExStyle = 0xFFFFFFECu, kGwlUserData = 0xFFFFFFEBu;
constexpr uint32_t kCsGlobalClass = 0x4000u;
constexpr uint32_t kErrAccessDenied = 5u, kErrNotEnoughMemory = 8u, kErrInvalidParameter = 87u,
                   kErrInvalidWindowHandle = 1400u, kErrClassDoesNotExist = 1411u;

using WmPtr = std::shared_ptr<WindowManager>;

// Before any window existed GetActiveWindow returned the first hwnd; kept for the old callers.
uint32_t ActiveOrFirst(WindowManager& wm) {
    if (!wm.AppActive()) return 0u;
    const uint64_t a = wm.ActiveWindow();
    return a ? static_cast<uint32_t>(a) : kFirstHwnd;
}
uint32_t FocusOrFirst(WindowManager& wm) {
    if (!wm.AppActive()) return 0u;
    const uint64_t f = wm.FocusWindow();
    return f ? static_cast<uint32_t>(f) : kFirstHwnd;
}

std::string ClassName(X86HybridExecutor& e, uint32_t name_or_atom, bool* is_atom) {
    *is_atom = name_or_atom <= 0xFFFFu;
    if (*is_atom) return std::to_string(name_or_atom);
    return e.ReadGuestCString(name_or_atom, 256);
}

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) {
        if (!e.Pop32(cpu, out[i])) return false;
    }
    return true;
}

Message Msg(uint32_t hwnd, uint32_t message, uint32_t wparam, uint32_t lparam) {
    Message m;
    m.hwnd = hwnd;
    m.message = message;
    m.wparam = wparam;
    m.lparam = lparam;
    return m;
}

// Desktop size for the desktop window, the maximized rectangle and GetWindowRect(GetDesktopWindow()):
// the virtual desktop every x86 screen API reports (GetSystemMetrics, SPI_GETWORKAREA,
// GetMonitorInfo; win32_system.hpp).
void DesktopSize(int32_t& w, int32_t& h) {
    uint32_t dw = 0, dh = 0;
    GetHostPrimaryDisplaySize(dw, dh);
    w = static_cast<int32_t>(dw ? dw : 1024u);
    h = static_cast<int32_t>(dh ? dh : 768u);
}

// Pointer in screen coordinates, real time as in Windows: the newest host mouse message (even one the
// guest has not read yet), else the last routed position; before the first mouse event, the center of
// the active window (where a game window that just opened has the pointer).
void CursorScreenPos(X86HybridExecutor& e, WindowManager& wm, int32_t& sx, int32_t& sy) {
    uint64_t lp = 0;
    if (e.HostInput().LastPendingMouse(&lp) && wm.HostMouseToScreen(lp, &sx, &sy)) return;
    if (e.HostInput().CursorKnown()) {
        e.HostInput().CursorPos(&sx, &sy);
        return;
    }
    Window w;
    if (wm.Snapshot(wm.ActiveWindow(), &w) || wm.Snapshot(kFirstHwnd, &w)) {
        int32_t ox = 0, oy = 0;
        wm.ScreenClientOrigin(w.hwnd, &ox, &oy);
        sx = ox + w.ClientW() / 2;
        sy = oy + w.ClientH() / 2;
    } else {
        sx = 512;
        sy = 384;
    }
}

// MSG.time and MSG.pt the way Windows fills them when a message is queued.
void Stamp(X86HybridExecutor& e, WindowManager& wm, Message& m) {
    m.time = static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u);
    CursorScreenPos(e, wm, m.pt_x, m.pt_y);
}

// MSG: hwnd, message, wParam, lParam, time, pt.x, pt.y.
void WriteMsg(X86HybridExecutor& e, uint32_t va, const Message& m) {
    if (!va) return;
    const uint32_t now = static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u);
    const uint32_t words[7] = {static_cast<uint32_t>(m.hwnd), m.message, static_cast<uint32_t>(m.wparam),
                               static_cast<uint32_t>(m.lparam), m.time ? m.time : now,
                               static_cast<uint32_t>(m.pt_x), static_cast<uint32_t>(m.pt_y)};
    e.WriteGuestBytes(va, words, sizeof(words));
}

// Calls the window procedure of `hwnd` with each message in turn, then sets EAX to `result`
// (or, with result_from_last, leaves the last procedure's return value).
void SendChain(X86HybridExecutor& e, HybridCpuState& cpu, WmPtr wm, uint32_t hwnd,
               std::shared_ptr<std::vector<Message>> msgs, size_t index, uint32_t result, bool result_from_last) {
    while (index < msgs->size()) {
        Window w;
        if (!wm->Snapshot(hwnd, &w)) break;
        if (!w.wndproc) { ++index; continue; }
        const Message m = (*msgs)[index];
        if (wm->Trace()) std::fprintf(stderr, "[wnd] send hwnd=0x%x msg=0x%x wp=0x%x lp=0x%x\n", hwnd, m.message,
                                      static_cast<uint32_t>(m.wparam), static_cast<uint32_t>(m.lparam));
        e.CallGuest(static_cast<uint32_t>(w.wndproc),
                    {hwnd, m.message, static_cast<uint32_t>(m.wparam), static_cast<uint32_t>(m.lparam)},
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

void SendOne(X86HybridExecutor& e, HybridCpuState& cpu, WmPtr wm, const Message& m) {
    auto msgs = std::make_shared<std::vector<Message>>(std::vector<Message>{m});
    SendChain(e, cpu, wm, static_cast<uint32_t>(m.hwnd), msgs, 0, 0, true);
}

// Next message for the calling thread. Host input is routed through the shared model; the game's
// host input filter (SetHostInputFilter) sees each input message once, right before the guest gets
// it, and a removed one also advances the executor's synchronized key table (GetKeyState).
bool NextMessage(X86HybridExecutor& e, WindowManager& wm, uint32_t tid, uint32_t hwnd_filter, uint32_t lo, uint32_t hi,
                 bool remove, Message& out) {
    // The host reads this counter to tell a guest that still pumps messages from a hung one.
    if (wm.HasVisibleWindow(tid)) e.NoteMessagePump();
    PollHostClipboard(e); // another Mac app copied: WM_DRAWCLIPBOARD to the viewer chain, as on Windows
    const uint64_t filter = hwnd_filter == 0xFFFFFFFFu ? ~0ull : hwnd_filter;
    WindowManager::InputFilter input_filter;
    if (e.HasHostInputFilter()) {
        input_filter = [&e](Message& m) {
            X86HybridExecutor::HostWindowEvent ev{m.message, static_cast<uint32_t>(m.wparam), static_cast<uint32_t>(m.lparam)};
            e.FilterHostInput(ev);
            m.message = ev.message;
            m.wparam = ev.wparam;
            m.lparam = ev.lparam;
        };
    }
    if (!wm.NextMessage(tid, filter, lo, hi, remove, e.PeekVirtualMicros(), &e.HostInput(), out,
                        input_filter ? &input_filter : nullptr))
        return false;
    if (remove && out.hw) e.AdvanceSyncKeys(out.message, static_cast<uint32_t>(out.wparam), static_cast<uint32_t>(out.lparam));
    return true;
}

// ---- host window -----------------------------------------------------------------------------
// The host's real window follows the guest's top-level windows that got a layer from
// HostWindowHooks::create (none without hooks: tests, headless).
void HostMove(WindowManager& wm, uint64_t hwnd) {
    Window w;
    if (!wm.Snapshot(hwnd, &w) || !w.layer) return;
    const HostWindowHooks hooks = wm.Hooks();
    if (hooks.move) hooks.move(hwnd, w.x, w.y, w.w, w.h, w.ClientW(), w.ClientH());
}
void HostShow(WindowManager& wm, uint64_t hwnd, bool visible) {
    Window w;
    if (!wm.Snapshot(hwnd, &w) || !w.layer) return;
    const HostWindowHooks hooks = wm.Hooks();
    if (hooks.show) hooks.show(hwnd, visible);
}
void HostActivate(WindowManager& wm, uint64_t hwnd) {
    Window w;
    if (!wm.Snapshot(hwnd, &w) || !w.layer) return;
    const HostWindowHooks hooks = wm.Hooks();
    if (hooks.activate) hooks.activate(hwnd);
}

// ---------------------------------------------------------------------------------------------
// Message sequences. Windows runs most window operations as a series of messages sent to the
// window procedure, each one seeing the state the previous ones left. A Step is one message (or
// bookkeeping that runs between two messages); RunSteps walks the list, calling the guest
// procedure through CallGuest, and the import returns only after the last step.
// ---------------------------------------------------------------------------------------------
using StepMake = std::function<bool(X86HybridExecutor&, Message&)>;
struct Step {
    StepMake make;                      // false: nothing to send (bookkeeping steps always return false)
    std::function<void(uint32_t)> done; // the procedure's result (0 when the window has none)
};
using StepList = std::shared_ptr<std::vector<Step>>;
using FinalFn = std::function<uint32_t()>;

void RunSteps(X86HybridExecutor& e, HybridCpuState& cpu, const WmPtr& wm, const StepList& steps, size_t i,
              const FinalFn& final_eax) {
    while (i < steps->size()) {
        const Step& st = (*steps)[i];
        Message m;
        if (!st.make || !st.make(e, m)) { ++i; continue; }
        Window w;
        if (!wm->Snapshot(m.hwnd, &w) || !w.wndproc) {
            if (st.done) st.done(0u);
            ++i;
            continue;
        }
        if (wm->Trace())
            std::fprintf(stderr, "[wnd] send hwnd=0x%x msg=0x%x wp=0x%x lp=0x%x\n", static_cast<uint32_t>(m.hwnd), m.message,
                         static_cast<uint32_t>(m.wparam), static_cast<uint32_t>(m.lparam));
        e.CallGuest(static_cast<uint32_t>(w.wndproc),
                    {static_cast<uint32_t>(m.hwnd), m.message, static_cast<uint32_t>(m.wparam), static_cast<uint32_t>(m.lparam)},
                    [wm, steps, i, final_eax](HybridCpuState& c, X86HybridExecutor& ex) {
                        const Step& cur = (*steps)[i];
                        if (cur.done) cur.done(c.regs[0]);
                        RunSteps(ex, c, wm, steps, i + 1, final_eax);
                    });
        return;
    }
    cpu.regs[0] = final_eax ? final_eax() : 0u;
}

void Run(X86HybridExecutor& e, HybridCpuState& cpu, const WmPtr& wm, std::vector<Step> steps, FinalFn final_eax) {
    RunSteps(e, cpu, wm, std::make_shared<std::vector<Step>>(std::move(steps)), 0, final_eax);
}

Step Act(std::function<void(X86HybridExecutor&)> fn) {
    return Step{[fn](X86HybridExecutor& e, Message&) { fn(e); return false; }, nullptr};
}
Step Send(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    return Step{[=](X86HybridExecutor&, Message& m) {
                    m = Msg(static_cast<uint32_t>(hwnd), msg, static_cast<uint32_t>(wp), static_cast<uint32_t>(lp));
                    return true;
                }, nullptr};
}
// Sends only if `cond()` holds when its turn comes.
Step SendIf(std::function<bool()> cond, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    return Step{[=](X86HybridExecutor&, Message& m) {
                    if (!cond()) return false;
                    m = Msg(static_cast<uint32_t>(hwnd), msg, static_cast<uint32_t>(wp), static_cast<uint32_t>(lp));
                    return true;
                }, nullptr};
}

// Screen origin of a window's client area (the desktop's is 0,0).
bool ScreenOrigin(WindowManager& wm, uint32_t hwnd, int32_t& ox, int32_t& oy) {
    if (hwnd == kDesktopHwnd) { ox = 0; oy = 0; return true; }
    return wm.ScreenClientOrigin(hwnd, &ox, &oy);
}

// ---- WM_WINDOWPOSCHANGING / WM_WINDOWPOSCHANGED ----------------------------------------------
// SetWindowPos, MoveWindow and the state changes of ShowWindow (minimize, maximize, restore) share
// one sequence: WM_WINDOWPOSCHANGING (unless SWP_NOSENDCHANGING; the procedure may edit the
// WINDOWPOS), the window takes its new rectangle (and the host window follows through
// HostWindowHooks move / show), then WM_WINDOWPOSCHANGED, whose DefWindowProc sends WM_SIZE and
// WM_MOVE.
struct PosCtx {
    uint32_t hwnd = 0, after = 0;
    int32_t x = 0, y = 0, cx = 0, cy = 0;
    uint32_t flags = 0;
    int new_state = -1; // state this change enters (ShowWindow), -1 for none
    uint32_t wp_va = 0; // guest WINDOWPOS (hwnd, after, x, y, cx, cy, flags)
    bool ok = false, send_changed = false;
};

void AppendPosSteps(std::vector<Step>& v, const WmPtr& wm, const std::shared_ptr<PosCtx>& c) {
    v.push_back(Act([wm, c](X86HybridExecutor& e) {
        if (!wm->Exists(c->hwnd)) return;
        c->wp_va = e.HeapAllocBlock(28u, true);
        if (!c->wp_va) return;
        const uint32_t wp[7] = {c->hwnd, c->after, static_cast<uint32_t>(c->x), static_cast<uint32_t>(c->y),
                                static_cast<uint32_t>(c->cx), static_cast<uint32_t>(c->cy), c->flags};
        e.WriteGuestBytes(c->wp_va, wp, sizeof(wp));
        c->ok = true;
    }));
    v.push_back(Step{[wm, c](X86HybridExecutor&, Message& m) {
                         if (!c->ok || (c->flags & SWP_NOSENDCHANGING) || !wm->Exists(c->hwnd)) return false;
                         m = Msg(c->hwnd, WM_WINDOWPOSCHANGING, 0u, c->wp_va);
                         return true;
                     }, nullptr});
    v.push_back(Act([wm, c](X86HybridExecutor& e) {
        if (!c->ok) return;
        uint32_t wp[7]{};
        e.ReadGuestBytes(c->wp_va, wp, sizeof(wp)); // the procedure may have edited it
        bool moved = false, hidden = false, minimized = false, unminimized = false;
        uint32_t out[7]{};
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(c->hwnd);
            if (!w) { c->ok = false; return; } // the procedure destroyed it
            uint32_t fl = wp[6];
            const int32_t ox = w->x, oy = w->y, ow = w->w, oh = w->h;
            const int32_t nx = (fl & SWP_NOMOVE) ? ox : static_cast<int32_t>(wp[2]);
            const int32_t ny = (fl & SWP_NOMOVE) ? oy : static_cast<int32_t>(wp[3]);
            const int32_t ncx = (fl & SWP_NOSIZE) ? ow : static_cast<int32_t>(wp[4]);
            const int32_t ncy = (fl & SWP_NOSIZE) ? oh : static_cast<int32_t>(wp[5]);
            if (nx == ox && ny == oy) fl |= SWP_NOMOVE;
            if (ncx == ow && ncy == oh) fl |= SWP_NOSIZE;
            const bool state_change = c->new_state >= 0 && c->new_state != w->state;
            if (state_change) {
                if (w->state == SIZE_RESTORED) { w->nx = ox; w->ny = oy; w->nw = ow; w->nh = oh; }
                w->restore_to_max = (c->new_state == SIZE_MINIMIZED && w->state == SIZE_MAXIMIZED);
                minimized = c->new_state == SIZE_MINIMIZED;
                unminimized = w->state == SIZE_MINIMIZED;
                w->state = c->new_state;
                w->style &= ~(WS_MINIMIZE | WS_MAXIMIZE);
                if (w->state == SIZE_MINIMIZED) w->style |= WS_MINIMIZE;
                if (w->state == SIZE_MAXIMIZED) w->style |= WS_MAXIMIZE;
                fl |= SWP_STATECHANGED;
            }
            if (!(fl & SWP_NOMOVE)) { w->x = nx; w->y = ny; }
            if (!(fl & SWP_NOSIZE)) { w->w = ncx; w->h = ncy; }
            moved = !((fl & SWP_NOMOVE) && (fl & SWP_NOSIZE));
            if ((fl & SWP_HIDEWINDOW) && w->visible) { w->visible = false; w->style &= ~WS_VISIBLE; hidden = true; }
            // The client area moves and resizes with the window (x86 windows have no frame), except on
            // a state change, where the client size always changes (an icon has none).
            fl &= ~(SWP_NOCLIENTSIZE | SWP_NOCLIENTMOVE);
            if ((fl & SWP_NOSIZE) && !state_change) fl |= SWP_NOCLIENTSIZE;
            if ((fl & SWP_NOMOVE) && !state_change) fl |= SWP_NOCLIENTMOVE;
            c->send_changed = !((fl & SWP_NOSIZE) && (fl & SWP_NOMOVE)) ||
                              (fl & (SWP_STATECHANGED | SWP_FRAMECHANGED | SWP_HIDEWINDOW | SWP_SHOWWINDOW));
            if ((!(fl & SWP_NOSIZE) || state_change) && w->visible && !(fl & SWP_NOREDRAW)) w->invalid = true;
            const uint32_t o[7] = {c->hwnd, wp[1], static_cast<uint32_t>(w->x), static_cast<uint32_t>(w->y),
                                   static_cast<uint32_t>(w->w), static_cast<uint32_t>(w->h), fl};
            std::memcpy(out, o, sizeof(out));
        }
        e.WriteGuestBytes(c->wp_va, out, sizeof(out));
        // The host window: an icon is hidden (show(false)), not moved to (-32000, -32000).
        if (minimized || hidden) {
            HostShow(*wm, c->hwnd, false);
        } else {
            if (moved) HostMove(*wm, c->hwnd);
            if (unminimized) HostShow(*wm, c->hwnd, true);
        }
    }));
    v.push_back(Step{[wm, c](X86HybridExecutor&, Message& m) {
                         if (!c->ok || !c->send_changed || !wm->Exists(c->hwnd)) return false;
                         m = Msg(c->hwnd, WM_WINDOWPOSCHANGED, 0u, c->wp_va);
                         return true;
                     }, nullptr});
    v.push_back(Act([c](X86HybridExecutor& e) {
        if (c->wp_va) { e.HeapFreeBlock(c->wp_va); c->wp_va = 0; }
    }));
}

// ---- activation ------------------------------------------------------------------------------
// The window becomes the active one: WM_ACTIVATEAPP if the application was inactive, WM_NCACTIVATE,
// WM_ACTIVATE (WA_ACTIVE) and WM_SETFOCUS.
void AppendActivateSteps(std::vector<Step>& v, const WmPtr& wm, uint32_t tid, uint32_t hwnd) {
    auto was_inactive = std::make_shared<bool>(false);
    auto need = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_inactive, need](X86HybridExecutor&) {
        *was_inactive = !wm->AppActive();
        *need = *was_inactive || wm->ActiveWindow() != hwnd; // already the active window: nothing to say
        wm->SetAppActive(true);
        wm->SetActive(hwnd);
        HostActivate(*wm, hwnd);
    }));
    auto if_need = [need] { return *need; };
    v.push_back(SendIf([was_inactive] { return *was_inactive; }, hwnd, WM_ACTIVATEAPP, 1u, tid));
    v.push_back(SendIf(if_need, hwnd, WM_NCACTIVATE, 1u, 0u));
    v.push_back(SendIf(if_need, hwnd, WM_ACTIVATE, 1u, 0u));
    v.push_back(SendIf(if_need, hwnd, WM_SETFOCUS, 0u, 0u));
}

// The active window is minimized: it stops being the active one and the application becomes inactive
// (the game's view; the host window itself is hidden through HostWindowHooks::show).
void AppendDeactivateSteps(std::vector<Step>& v, const WmPtr& wm, uint32_t tid, uint32_t hwnd) {
    auto was_active = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_active](X86HybridExecutor&) {
        *was_active = wm->AppActive() && wm->ActiveWindow() == hwnd;
    }));
    auto cond = [was_active] { return *was_active; };
    v.push_back(SendIf(cond, hwnd, WM_NCACTIVATE, 0u, 0u));
    v.push_back(SendIf(cond, hwnd, WM_ACTIVATE, 0x00010000u, 0u)); // WA_INACTIVE, minimized
    v.push_back(SendIf(cond, hwnd, WM_ACTIVATEAPP, 0u, tid));
    v.push_back(SendIf(cond, hwnd, WM_KILLFOCUS, 0u, 0u));
    v.push_back(Act([wm, was_active](X86HybridExecutor&) { if (*was_active) wm->SetAppActive(false); }));
}

// ---- ShowWindow ------------------------------------------------------------------------------
// Builds the steps of ShowWindow(hwnd, cmd). Returns false for an invalid window; `was` is whether it
// was visible before. Show and hide keep the messages the model defines (ShowMessages); minimize,
// maximize and restore go through WM_WINDOWPOSCHANGING/CHANGED (WM_SIZE with SIZE_MINIMIZED /
// MAXIMIZED / RESTORED) and the activation messages.
bool BuildShowSteps(const WmPtr& wm, uint32_t tid, uint32_t hwnd, uint32_t cmd, std::vector<Step>& v, bool& was) {
    Window snap;
    int target = -1;
    bool activate = false, plain_show = false, hide = false;
    {
        std::lock_guard<std::mutex> lock(wm->Mutex());
        Window* w = wm->FindLocked(hwnd);
        if (!w) return false;
        was = w->visible;
        if (cmd == 0u) { // SW_HIDE
            if (was) {
                w->visible = false;
                w->style &= ~WS_VISIBLE;
                hide = true;
            }
        } else {
            const bool minimize = cmd == 2u || cmd == 6u || cmd == 7u || cmd == 11u;
            const bool maximize = cmd == 3u;
            const bool restore = (cmd == 1u || cmd == 9u || cmd == 10u) && w->state != SIZE_RESTORED;
            activate = cmd != 4u && cmd != 6u && cmd != 7u && cmd != 8u; // NOACTIVATE / MINIMIZE / MINNOACTIVE / SHOWNA
            target = minimize ? SIZE_MINIMIZED
                              : maximize ? SIZE_MAXIMIZED
                                         : restore ? (w->restore_to_max && w->state == SIZE_MINIMIZED ? SIZE_MAXIMIZED
                                                                                                      : SIZE_RESTORED)
                                                   : -1;
            if (target == w->state) target = -1;
            if (!was) {
                w->visible = true;
                w->style |= WS_VISIBLE;
                w->invalid = true;
                plain_show = target < 0;
            }
        }
        snap = *w;
    }
    if (hide) {
        HostShow(*wm, hwnd, false);
        v.push_back(Send(hwnd, WM_SHOWWINDOW, 0u, 0u));
        return true;
    }
    if (cmd == 0u || (target < 0 && was)) return true;
    const bool top = snap.parent == 0 || !(snap.style & WS_CHILD);
    if (plain_show) { // a hidden window shown as it is
        if (activate && top) {
            wm->SetActive(hwnd);
            HostActivate(*wm, hwnd);
        }
        if (snap.state != SIZE_MINIMIZED) HostShow(*wm, hwnd, true);
        for (const Message& m : WindowManager::ShowMessages(snap, tid, activate && top, true))
            v.push_back(Send(hwnd, m.message, m.wparam, m.lparam));
        return true;
    }
    if (!was) v.push_back(Send(hwnd, WM_SHOWWINDOW, 1u, 0u));
    auto c = std::make_shared<PosCtx>();
    c->hwnd = hwnd;
    c->flags = SWP_NOZORDER | (activate ? 0u : SWP_NOACTIVATE);
    c->new_state = target;
    int32_t dw = 0, dh = 0;
    DesktopSize(dw, dh);
    const bool from_restored = snap.state == SIZE_RESTORED;
    if (target == SIZE_MINIMIZED) {
        c->x = kMinimizedPos; c->y = kMinimizedPos; c->cx = kMinimizedW; c->cy = kMinimizedH;
    } else if (target == SIZE_MAXIMIZED) {
        c->x = 0; c->y = 0; c->cx = dw; c->cy = dh;
    } else {
        c->x = from_restored ? snap.x : snap.nx;
        c->y = from_restored ? snap.y : snap.ny;
        c->cx = from_restored ? snap.w : snap.nw;
        c->cy = from_restored ? snap.h : snap.nh;
    }
    AppendPosSteps(v, wm, c);
    if (top) {
        if (target == SIZE_MINIMIZED) AppendDeactivateSteps(v, wm, tid, hwnd);
        else if (activate) AppendActivateSteps(v, wm, tid, hwnd);
    }
    return true;
}

// ---- DestroyWindow ---------------------------------------------------------------------------
// A visible window is hidden (WM_WINDOWPOSCHANGING/CHANGED), loses the activation and the focus,
// gets WM_DESTROY, then its children are destroyed the same way, and last it gets WM_NCDESTROY.
// The window stays valid (IsWindow) until the procedure returned from WM_NCDESTROY.
void AppendDestroySteps(std::vector<Step>& v, const WmPtr& wm, uint32_t tid, uint32_t hwnd, bool top) {
    bool visible = false;
    {
        std::lock_guard<std::mutex> lock(wm->Mutex());
        Window* w = wm->FindLocked(hwnd);
        if (!w || w->destroying) return;
        w->destroying = true;
        visible = w->visible;
    }
    if (top && visible) {
        auto c = std::make_shared<PosCtx>();
        c->hwnd = hwnd;
        c->flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW;
        AppendPosSteps(v, wm, c);
    }
    auto was_active = std::make_shared<bool>(false);
    auto had_focus = std::make_shared<bool>(false);
    v.push_back(Act([wm, hwnd, was_active, had_focus](X86HybridExecutor&) {
        *was_active = wm->AppActive() && wm->ActiveWindow() == hwnd;
        *had_focus = wm->AppActive() && wm->FocusWindow() == hwnd;
    }));
    auto active = [was_active] { return *was_active; };
    v.push_back(SendIf(active, hwnd, WM_NCACTIVATE, 0u, 0u));
    v.push_back(SendIf(active, hwnd, WM_ACTIVATE, 0u, 0u)); // WA_INACTIVE
    v.push_back(SendIf([had_focus] { return *had_focus; }, hwnd, WM_KILLFOCUS, 0u, 0u));
    v.push_back(Send(hwnd, WM_DESTROY, 0u, 0u));
    for (uint64_t k : wm->Children(hwnd)) AppendDestroySteps(v, wm, tid, static_cast<uint32_t>(k), false);
    v.push_back(Send(hwnd, WM_NCDESTROY, 0u, 0u));
    v.push_back(Act([wm, hwnd](X86HybridExecutor&) {
        Window w;
        if (wm->Snapshot(hwnd, &w) && w.layer) {
            const HostWindowHooks hooks = wm->Hooks();
            if (hooks.destroy) hooks.destroy(hwnd);
        }
        wm->RemoveWindow(hwnd); // also drops focus / activation / capture, timers, queued messages, tracking
        if (wm->Trace()) std::fprintf(stderr, "[wnd] DestroyWindow hwnd=0x%x\n", hwnd);
    }));
}

// ---- DefWindowProc ---------------------------------------------------------------------------
void DefProc(X86HybridExecutor& e, HybridCpuState& cpu, const WmPtr& wm, uint32_t hwnd, uint32_t msg, uint32_t wp,
             uint32_t lp) {
    Window w;
    const bool found = wm->Snapshot(hwnd, &w);
    const uint32_t tid = e.CurrentThreadId();
    switch (msg) {
        case WM_NCCREATE:
        case WM_ERASEBKGND:
        case WM_NCACTIVATE:
        case WM_QUERYENDSESSION:
        case WM_QUERYOPEN:
        case WM_NOTIFYFORMAT:  // NFR_ANSI = 1
        case WM_MOUSEACTIVATE: // MA_ACTIVATE = 1
            cpu.regs[0] = 1u;
            return;
        case WM_NCHITTEST: {
            // lParam is the pointer in screen coordinates: inside the window it is the client area (an
            // icon has only a caption), outside it is nowhere.
            int32_t ox = 0, oy = 0;
            if (!found || !ScreenOrigin(*wm, hwnd, ox, oy)) { cpu.regs[0] = HTNOWHERE; return; }
            const int32_t px = static_cast<int16_t>(lp & 0xFFFFu), py = static_cast<int16_t>(lp >> 16);
            if (w.state == SIZE_MINIMIZED) {
                const bool in_icon = px >= w.x && py >= w.y && px < w.x + w.w && py < w.y + w.h;
                cpu.regs[0] = in_icon ? HTCAPTION : HTNOWHERE;
                return;
            }
            const bool inside = px >= ox && py >= oy && px < ox + w.ClientW() && py < oy + w.ClientH();
            cpu.regs[0] = inside ? HTCLIENT : HTNOWHERE;
            return;
        }
        case WM_PAINT:
            wm->Validate(hwnd);
            cpu.regs[0] = 0u;
            return;
        case WM_CLOSE: {
            std::vector<Step> v;
            AppendDestroySteps(v, wm, tid, hwnd, true);
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SETTEXT: {
            std::u16string t;
            if (lp) for (char ch : e.ReadGuestCString(lp, 4096)) t.push_back(static_cast<char16_t>(static_cast<uint8_t>(ch)));
            bool layer = false;
            {
                std::lock_guard<std::mutex> lock(wm->Mutex());
                if (Window* p = wm->FindLocked(hwnd)) { p->title = t; layer = p->layer != nullptr; }
            }
            const HostWindowHooks hooks = wm->Hooks();
            if (layer && hooks.set_title) hooks.set_title(hwnd, win32wnd::Utf16ToUtf8(t));
            cpu.regs[0] = found ? 1u : 0u;
            return;
        }
        case WM_GETTEXTLENGTH:
            cpu.regs[0] = found ? static_cast<uint32_t>(w.title.size()) : 0u;
            return;
        case WM_GETTEXT: {
            if (!found || !lp || wp == 0) { cpu.regs[0] = 0u; return; }
            const size_t n = std::min<size_t>(w.title.size(), wp - 1u);
            std::string out(n, '\0'); // always NUL-terminated, truncated to the buffer
            for (size_t i = 0; i < n; ++i) out[i] = static_cast<char>(w.title[i] & 0xFF);
            e.WriteGuestBytes(lp, out.c_str(), n + 1u);
            cpu.regs[0] = static_cast<uint32_t>(n);
            return;
        }
        case WM_WINDOWPOSCHANGED: {
            // The default sends WM_SIZE and WM_MOVE for what changed in the client area.
            uint32_t pos[7]{};
            if (!found || !lp || !e.ReadGuestBytes(lp, pos, sizeof(pos))) { cpu.regs[0] = 0u; return; }
            const uint32_t fl = pos[6];
            std::vector<Step> v;
            if (!(fl & SWP_NOCLIENTSIZE)) {
                const bool icon = w.state == SIZE_MINIMIZED;
                const uint32_t cw = icon ? 0u : (pos[4] & 0xFFFFu), ch = icon ? 0u : (pos[5] & 0xFFFFu);
                v.push_back(Send(hwnd, WM_SIZE, static_cast<uint32_t>(w.state), (ch << 16) | cw));
            }
            if (!(fl & SWP_NOCLIENTMOVE)) v.push_back(Send(hwnd, WM_MOVE, 0u, ((pos[3] & 0xFFFFu) << 16) | (pos[2] & 0xFFFFu)));
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SYSCOMMAND: {
            const uint32_t sc = wp & 0xFFF0u;
            std::vector<Step> v;
            if (sc == SC_CLOSE) {
                v.push_back(Send(hwnd, WM_CLOSE, 0u, 0u));
            } else if (sc == SC_MINIMIZE || sc == SC_MAXIMIZE || sc == SC_RESTORE) {
                bool was = false;
                BuildShowSteps(wm, tid, hwnd, sc == SC_MINIMIZE ? 6u : sc == SC_MAXIMIZE ? 3u : 9u, v, was);
            }
            Run(e, cpu, wm, std::move(v), [] { return 0u; });
            return;
        }
        case WM_SETCURSOR: {
            // A child offers the cursor to its parent first; a nonzero answer ends the processing. The
            // class cursor is not applied here (the host owns the cursor, see host_cursor.hpp).
            if (found && (w.style & WS_CHILD) && w.parent != 0 && wm->Exists(w.parent)) {
                auto r = std::make_shared<uint32_t>(0);
                std::vector<Step> v;
                v.push_back(Step{[parent = w.parent, wp, lp](X86HybridExecutor&, Message& m) {
                                     m = Msg(static_cast<uint32_t>(parent), WM_SETCURSOR, wp, lp);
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

void FitFullscreenDeviceWindow(X86HybridExecutor& exec, const uint32_t* pp, uint32_t focus_hwnd) {
    if (pp[8] || !pp[0] || !pp[1]) return; // Windowed, BackBufferWidth, BackBufferHeight
    WindowManager& wm = exec.Windows();
    std::lock_guard<std::mutex> lock(wm.Mutex());
    Window* w = wm.FindLocked(pp[7] ? pp[7] : focus_hwnd); // hDeviceWindow
    if (!w) return;
    w->x = 0;
    w->y = 0;
    w->w = static_cast<int32_t>(pp[0]);
    w->h = static_cast<int32_t>(pp[1]);
}

void RegisterWindowShims(X86HybridExecutor& exec) {
    WmPtr wm = exec.WindowsShared();

    // RegisterClassA(const WNDCLASSA*): style, lpfnWndProc, cbClsExtra, cbWndExtra, hInstance,
    // hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName.
    // RegisterClassExA(const WNDCLASSEXA*): cbSize first, then the same fields (+ hIconSm).
    // Registering a name again replaces the class (what these games relied on before).
    for (bool ex : {false, true}) {
        exec.RegisterImportHandler(ex ? "RegisterClassExA" : "RegisterClassA", [wm, ex](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t p = 0;
            if (!e.Pop32(cpu, p)) return false;
            const uint32_t base = p + (ex ? 4u : 0u);
            uint32_t f[10]{};
            for (uint32_t i = 0; i < 10; ++i) e.ReadGuestU32(base + 4u * i, f[i]);
            win32wnd::WndClass c;
            c.style = f[0];
            c.wndproc = f[1];
            c.cls_extra = f[2];
            c.wnd_extra = f[3];
            c.hinstance = f[4];
            c.icon = f[5];
            c.cursor = f[6];
            c.background = f[7];
            c.menu_name = f[8];
            c.unicode = false;
            bool is_atom = false;
            const std::string n = ClassName(e, f[9], &is_atom);
            uint16_t atom = wm->RegisterClass(n, is_atom, c);
            if (!atom) {
                wm->UnregisterClass(n, is_atom);
                atom = wm->RegisterClass(n, is_atom, c);
            }
            cpu.regs[0] = atom;
            return true;
        });
    }
    exec.RegisterImportHandler("UnregisterClassA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        bool is_atom = false;
        const std::string n = ClassName(e, a[0], &is_atom);
        cpu.regs[0] = wm->UnregisterClass(n, is_atom) ? 1u : 0u;
        return true;
    });

    // CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight,
    //                 hWndParent, hMenu, hInstance, lpParam).
    // Creation messages are not sent: the window procedures seen so far only find their object
    // through GWL_USERDATA, which is set after CreateWindowEx returns. A top-level window asks the
    // host for its window (HostWindowHooks::create) when the host registered hooks.
    exec.RegisterImportHandler("CreateWindowExA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[12]{};
        if (!PopN(cpu, e, a, 12)) return false;
        Window w;
        bool is_atom = false;
        const std::string cname = ClassName(e, a[1], &is_atom);
        win32wnd::WndClass cls;
        if (wm->FindClass(cname, is_atom, &cls)) {
            w.wndproc = cls.wndproc;
            w.class_key = cls.key;
            w.class_cursor = cls.cursor;
        }
        w.client_is_window = true;
        w.unicode = false;
        w.ex_style = a[0];
        w.style = a[3];
        w.w = 1024;
        w.h = 768;
        if (a[4] != kCwUseDefault32) w.x = static_cast<int32_t>(a[4]);
        if (a[5] != kCwUseDefault32) w.y = static_cast<int32_t>(a[5]);
        if (a[6] != kCwUseDefault32) w.w = static_cast<int32_t>(a[6]);
        if (a[7] != kCwUseDefault32) w.h = static_cast<int32_t>(a[7]);
        w.parent = a[8];
        w.id = a[9];
        w.hinstance = a[10];
        w.owner_tid = e.CurrentThreadId();
        w.visible = (w.style & WS_VISIBLE) != 0;
        w.invalid = w.visible;
        const std::string title = a[2] ? e.ReadGuestCString(a[2]) : "";
        for (char ch : title) w.title.push_back(static_cast<char16_t>(static_cast<uint8_t>(ch)));
        const uint32_t hwnd = static_cast<uint32_t>(wm->CreateWindow(w));
        const HostWindowHooks hooks = wm->Hooks();
        if (hooks.create && (w.parent == 0 || !(w.style & WS_CHILD))) {
            win32wnd::HostWindowDesc d;
            d.hwnd = hwnd;
            d.title_utf8 = win32wnd::Utf16ToUtf8(w.title);
            d.class_utf8 = cname;
            d.x = w.x; d.y = w.y; d.width = w.w; d.height = w.h;
            d.client_width = w.ClientW(); d.client_height = w.ClientH();
            d.style = w.style; d.ex_style = w.ex_style; d.parent = w.parent;
            void* layer = hooks.create(d);
            std::lock_guard<std::mutex> lock(wm->Mutex());
            if (Window* p = wm->FindLocked(hwnd)) p->layer = layer;
        }
        const std::string shown = is_atom ? "#" + cname : cname;
        std::printf("[x86 CreateWindowExA] class='%s' title='%s' style=0x%x size=%dx%d wndproc=0x%08x -> hwnd=0x%08x\n",
                    shown.c_str(), title.c_str(), w.style, w.w, w.h, static_cast<uint32_t>(w.wndproc), hwnd);
        cpu.regs[0] = hwnd;
        return true;
    });
    // DestroyWindow(hWnd): see AppendDestroySteps. A thread cannot destroy another thread's window and
    // the desktop cannot be destroyed (ERROR_ACCESS_DENIED).
    exec.RegisterImportHandler("DestroyWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window w;
        if (h == kDesktopHwnd) { SetLastError(kErrAccessDenied); cpu.regs[0] = 0u; return true; }
        if (!wm->Snapshot(h, &w)) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        if (w.owner_tid != e.CurrentThreadId()) { SetLastError(kErrAccessDenied); cpu.regs[0] = 0u; return true; }
        if (w.destroying) { cpu.regs[0] = 1u; return true; }
        std::vector<Step> v;
        AppendDestroySteps(v, wm, e.CurrentThreadId(), h, true);
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    exec.RegisterImportHandler("IsWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = (h == kDesktopHwnd || wm->Exists(h)) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindowVisible", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window w;
        cpu.regs[0] = (h == kDesktopHwnd || (wm->Snapshot(h, &w) && w.visible)) ? 1u : 0u;
        return true;
    });

    // GetWindowLongA / SetWindowLongA (SetWindowLong returns the previous value). A byte offset
    // >= 0 reads / writes the window's extra bytes (grown on demand, as before the shared table).
    auto long_get = [](Window& w, uint32_t idx, uint32_t* v) -> bool {
        switch (idx) {
            case kGwlWndProc: *v = static_cast<uint32_t>(w.wndproc); return true;
            case kGwlHInstance: *v = static_cast<uint32_t>(w.hinstance); return true;
            case kGwlId: *v = static_cast<uint32_t>(w.id); return true;
            case kGwlStyle: *v = w.style; return true;
            case kGwlExStyle: *v = w.ex_style; return true;
            case kGwlUserData: *v = static_cast<uint32_t>(w.userdata); return true;
            default:
                if (idx >= 0x10000u) return false;
                *v = 0;
                if (idx + 4u <= w.extra.size()) std::memcpy(v, w.extra.data() + idx, 4);
                return true;
        }
    };
    auto long_set = [](Window& w, uint32_t idx, uint32_t v) {
        switch (idx) {
            case kGwlWndProc: w.wndproc = v; break;
            case kGwlHInstance: w.hinstance = v; break;
            case kGwlId: w.id = v; break;
            case kGwlStyle: w.style = v; if (v & WS_VISIBLE) w.visible = true; break;
            case kGwlExStyle: w.ex_style = v; break;
            case kGwlUserData: w.userdata = v; break;
            default:
                if (idx >= 0x10000u) return;
                if (w.extra.size() < idx + 4u) w.extra.resize(idx + 4u, 0);
                std::memcpy(w.extra.data() + idx, &v, 4);
        }
    };
    exec.RegisterImportHandler("GetWindowLongA", [wm, long_get](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        std::lock_guard<std::mutex> lock(wm->Mutex());
        Window* w = wm->FindLocked(a[0]);
        uint32_t v = 0;
        cpu.regs[0] = (w && long_get(*w, a[1], &v)) ? v : 0u;
        return true;
    });
    exec.RegisterImportHandler("SetWindowLongA", [wm, long_get, long_set](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        bool style_changed = false, layer = false;
        uint32_t style = 0, ex_style = 0;
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(a[0]);
            uint32_t prev = 0;
            const bool ok = w && long_get(*w, a[1], &prev);
            cpu.regs[0] = ok ? prev : 0u;
            if (ok) {
                long_set(*w, a[1], a[2]);
                style_changed = (a[1] == kGwlStyle || a[1] == kGwlExStyle) && prev != a[2];
                style = w->style;
                ex_style = w->ex_style;
                layer = w->layer != nullptr;
            }
        }
        if (style_changed && layer) {
            const HostWindowHooks hooks = wm->Hooks();
            if (hooks.set_style) hooks.set_style(a[0], style, ex_style);
        }
        if (wm->Trace()) std::fprintf(stderr, "[wnd] SetWindowLong hwnd=0x%x idx=%d val=0x%x\n", a[0], static_cast<int32_t>(a[1]), a[2]);
        return true;
    });

    // ShowWindow(hWnd, nCmdShow): returns whether the window was visible before (BuildShowSteps).
    exec.RegisterImportHandler("ShowWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        if (wm->Trace()) std::fprintf(stderr, "[wnd] ShowWindow hwnd=0x%x cmd=%u\n", a[0], a[1]);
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
    // SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags). Becoming visible / hidden keeps the
    // model's show messages (geometry first); any other change goes through WM_WINDOWPOSCHANGING /
    // WM_WINDOWPOSCHANGED (AppendPosSteps).
    exec.RegisterImportHandler("SetWindowPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[7]{};
        if (!PopN(cpu, e, a, 7)) return false;
        const uint32_t fl = a[6];
        std::vector<Step> v;
        enum { kNone, kShow, kHide } becomes = kNone;
        Window snap;
        bool activate = false;
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(a[0]);
            if (!w) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
            if (((fl & SWP_SHOWWINDOW) && !w->visible) || ((fl & SWP_HIDEWINDOW) && w->visible)) {
                if (!(fl & SWP_NOMOVE)) { w->x = static_cast<int32_t>(a[2]); w->y = static_cast<int32_t>(a[3]); }
                if (!(fl & SWP_NOSIZE)) { w->w = static_cast<int32_t>(a[4]); w->h = static_cast<int32_t>(a[5]); }
                becomes = ((fl & SWP_SHOWWINDOW) && !w->visible) ? kShow : kHide;
                w->visible = becomes == kShow;
                if (w->visible) { w->style |= WS_VISIBLE; w->invalid = true; }
                else w->style &= ~WS_VISIBLE;
                activate = becomes == kShow && !(fl & SWP_NOACTIVATE) && (w->parent == 0 || !(w->style & WS_CHILD));
            }
            snap = *w;
        }
        if (becomes == kShow) {
            if (activate) { wm->SetActive(a[0]); HostActivate(*wm, a[0]); }
            HostMove(*wm, a[0]);
            HostShow(*wm, a[0], true);
            for (const Message& m : WindowManager::ShowMessages(snap, e.CurrentThreadId(), activate, true))
                v.push_back(Send(a[0], m.message, m.wparam, m.lparam));
        } else if (becomes == kHide) {
            HostShow(*wm, a[0], false);
            v.push_back(Send(a[0], WM_SHOWWINDOW, 0u, 0u));
        } else {
            auto c = std::make_shared<PosCtx>();
            c->hwnd = a[0]; c->after = a[1];
            c->x = static_cast<int32_t>(a[2]); c->y = static_cast<int32_t>(a[3]);
            c->cx = static_cast<int32_t>(a[4]); c->cy = static_cast<int32_t>(a[5]);
            c->flags = fl & ~(SWP_SHOWWINDOW | SWP_HIDEWINDOW); // already in that state
            AppendPosSteps(v, wm, c);
        }
        if (wm->Trace())
            std::fprintf(stderr, "[wnd] SetWindowPos hwnd=0x%x %dx%d at %d,%d flags=0x%x\n", a[0], static_cast<int32_t>(a[4]),
                         static_cast<int32_t>(a[5]), static_cast<int32_t>(a[2]), static_cast<int32_t>(a[3]), fl);
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    // MoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint) is SetWindowPos(NOZORDER | NOACTIVATE) that also
    // repaints the window when bRepaint.
    exec.RegisterImportHandler("MoveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        if (!wm->Exists(a[0])) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        auto c = std::make_shared<PosCtx>();
        c->hwnd = a[0];
        c->x = static_cast<int32_t>(a[1]); c->y = static_cast<int32_t>(a[2]);
        c->cx = static_cast<int32_t>(a[3]); c->cy = static_cast<int32_t>(a[4]);
        c->flags = SWP_NOZORDER | SWP_NOACTIVATE | (a[5] ? 0u : SWP_NOREDRAW);
        std::vector<Step> v;
        AppendPosSteps(v, wm, c);
        const uint32_t h = a[0];
        const bool repaint = a[5] != 0;
        v.push_back(Act([wm, h, repaint](X86HybridExecutor&) {
            Window w;
            if (repaint && wm->Snapshot(h, &w) && w.visible) wm->Invalidate(h);
        }));
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    // The desktop is the virtual desktop (win32_system.hpp); an icon's client area is empty and its
    // window rectangle sits at (-32000, -32000).
    for (bool client : {false, true}) {
        exec.RegisterImportHandler(client ? "GetClientRect" : "GetWindowRect", [wm, client](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            Window w;
            const bool found = wm->Snapshot(a[0], &w);
            int32_t x = (found && !client) ? w.x : 0, y = (found && !client) ? w.y : 0;
            int32_t cw = found ? (client ? w.ClientW() : w.w) : 1024, ch = found ? (client ? w.ClientH() : w.h) : 768;
            if (a[0] == kDesktopHwnd) {
                x = 0; y = 0;
                DesktopSize(cw, ch);
            } else if (found && client && w.state == SIZE_MINIMIZED) {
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
    exec.RegisterImportHandler("GetCursorPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t pt = 0;
        if (!e.Pop32(cpu, pt)) return false;
        if (!pt) { cpu.regs[0] = 0u; return true; }
        int32_t r[2]{};
        CursorScreenPos(e, *wm, r[0], r[1]);
        e.WriteGuestBytes(pt, r, sizeof(r));
        cpu.regs[0] = 1u;
        return true;
    });
    for (bool to_screen : {true, false}) {
        exec.RegisterImportHandler(to_screen ? "ClientToScreen" : "ScreenToClient", [wm, to_screen](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t hwnd = 0, pt = 0;
            if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, pt)) return false;
            int32_t ox = 0, oy = 0, p[2]{};
            if (!pt || !ScreenOrigin(*wm, hwnd, ox, oy) || !e.ReadGuestBytes(pt, p, sizeof(p))) { cpu.regs[0] = 0u; return true; }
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
        wm->Invalidate(a[0]);
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("ValidateRect", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        wm->Validate(a[0]);
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("UpdateWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window w;
        if (!wm->Snapshot(h, &w)) { cpu.regs[0] = 0u; return true; }
        if (w.visible && w.invalid && w.wndproc) {
            auto msgs = std::make_shared<std::vector<Message>>(std::vector<Message>{Msg(h, WM_PAINT, 0u, 0u)});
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
        Window w;
        const bool found = wm->Snapshot(a[0], &w);
        if (found) wm->Validate(a[0]);
        if (a[1]) {
            std::vector<uint8_t> z(64, 0);
            e.WriteGuestBytes(a[1], z.data(), z.size());
            e.WriteGuestU32(a[1], kMainHdc);
            e.WriteGuestU32(a[1] + 16u, static_cast<uint32_t>(found ? w.ClientW() : 1024));
            e.WriteGuestU32(a[1] + 20u, static_cast<uint32_t>(found ? w.ClientH() : 768));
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

    // Sending: the window procedure runs before the call returns. The x86 executor runs its guest
    // threads cooperatively on one host thread, so a send to another thread's window runs here.
    exec.RegisterImportHandler("SendMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        SendOne(e, cpu, wm, Msg(a[0], a[1], a[2], a[3]));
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

    // Posting and the message loop. A posted message carries the time and pointer of when it was
    // posted (MSG.time / MSG.pt).
    exec.RegisterImportHandler("PostMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        Message m = Msg(a[0], a[1], a[2], a[3]);
        Stamp(e, *wm, m);
        if (!wm->PostToWindow(e.CurrentThreadId(), m)) { cpu.regs[0] = 0u; return true; }
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
    // PostQuitMessage: WM_QUIT comes once the queue has no posted message, WM_PAINT or due timer left
    // (the model's order, as Windows).
    exec.RegisterImportHandler("PostQuitMessage", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t code = 0;
        if (!e.Pop32(cpu, code)) return false;
        wm->PostQuit(e.CurrentThreadId(), code);
        cpu.regs[0] = 0u;
        return true;
    });
    // PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg)
    exec.RegisterImportHandler("PeekMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        Message m;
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
        Message m;
        const uint32_t tid = e.CurrentThreadId();
        if (!NextMessage(e, *wm, tid, a[1], a[2], a[3], true, m)) {
            e.BlockAndRetryImport(wm->NextTimerDue(tid));
            return true;
        }
        WriteMsg(e, a[0], m);
        cpu.regs[0] = (m.message == WM_QUIT) ? 0u : 1u;
        return true;
    });
    // WaitMessage: blocks the thread until its queue has something (or a timer is due).
    exec.RegisterImportHandler("WaitMessage", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        Message m;
        const uint32_t tid = e.CurrentThreadId();
        if (!NextMessage(e, *wm, tid, 0u, 0u, 0u, false, m)) {
            e.BlockAndRetryImport(wm->NextTimerDue(tid));
            return true;
        }
        cpu.regs[0] = 1u;
        return true;
    });
    // DispatchMessageA(const MSG*): runs the window procedure (or a WM_TIMER callback).
    exec.RegisterImportHandler("DispatchMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        uint32_t f[4] = {};
        uint32_t time = 0;
        if (!p || !e.ReadGuestU32(p, f[0]) || !e.ReadGuestU32(p + 4u, f[1]) || !e.ReadGuestU32(p + 8u, f[2]) ||
            !e.ReadGuestU32(p + 12u, f[3])) {
            cpu.regs[0] = 0u;
            return true;
        }
        e.ReadGuestU32(p + 16u, time);
        if (f[1] == WM_TIMER && f[3]) {
            e.CallGuest(f[3], {f[0], WM_TIMER, f[2], time});
            return true;
        }
        SendOne(e, cpu, wm, Msg(f[0], f[1], f[2], f[3]));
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
            cpu.regs[0] = ActiveOrFirst(*wm);
            return true;
        });
    }
    exec.RegisterImportHandler("GetFocus", [wm](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = FocusOrFirst(*wm);
        return true;
    });
    // SetActiveWindow(hWnd) activates the top-level window of hWnd and returns the previously active one
    // (NULL: none). Activating another window sends the old one WM_NCACTIVATE(FALSE), WM_ACTIVATE
    // (WA_INACTIVE, lParam = the new window) and WM_KILLFOCUS, then the new one WM_NCACTIVATE(TRUE),
    // WM_ACTIVATE (WA_ACTIVE, lParam = the old one) and WM_SETFOCUS. Already active: no messages. While the
    // host app is in the background only the state changes (the host sends WM_ACTIVATEAPP).
    exec.RegisterImportHandler("SetActiveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (!wm->Exists(h)) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        const uint32_t target = static_cast<uint32_t>(wm->TopLevelOf(h));
        const uint32_t prev = static_cast<uint32_t>(wm->ActiveWindow());
        if (!wm->AppActive()) {
            wm->SetActive(target);
            cpu.regs[0] = prev;
            return true;
        }
        if (prev == target) { cpu.regs[0] = prev; return true; }
        const uint32_t old_focus = static_cast<uint32_t>(wm->FocusWindow());
        wm->SetActive(target);
        HostActivate(*wm, target);
        std::vector<Step> v;
        if (prev && wm->Exists(prev)) {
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
    // SetFocus returns the previous focus window. State only: WM_KILLFOCUS / WM_SETFOCUS are not sent
    // here (they never were for x86). As in Windows, focusing a window activates its top-level window
    // (the model's SetFocus).
    exec.RegisterImportHandler("SetFocus", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = FocusOrFirst(*wm);
        if (h) wm->SetFocus(h);
        return true;
    });
    exec.RegisterImportHandler("SetForegroundWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (wm->Exists(h)) {
            wm->SetActive(h);
            HostActivate(*wm, h);
        }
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

    // TrackMouseEvent(TRACKMOUSEEVENT{cbSize = 16, dwFlags, hwndTrack, dwHoverTime}): the model's
    // per-thread tracking (WindowManager::TrackMouse). TME_LEAVE posts WM_MOUSELEAVE once, when the host
    // reports the pointer leaving (PostHostWindowEvent(WM_MOUSELEAVE)), or at once if it is already out.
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
        if (t[1] & TME_QUERY) {
            const WindowManager::MouseTrack tr = wm->QueryMouseTrack(tid);
            const uint32_t out[4] = {16u, tr.flags, static_cast<uint32_t>(tr.hwnd), tr.hwnd ? tr.hover_ms : 0u};
            e.WriteGuestBytes(p, out, sizeof(out));
            cpu.regs[0] = 1u;
            return true;
        }
        if (!wm->TrackMouse(tid, t[2], t[1], t[3], static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u))) {
            SetLastError(kErrInvalidWindowHandle);
            cpu.regs[0] = 0u;
            return true;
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
            Window w;
            cpu.regs[0] = (wm->Snapshot(h, &w) && w.state == (zoomed ? SIZE_MAXIMIZED : SIZE_MINIMIZED)) ? 1u : 0u;
            return true;
        });
    }
    // GetWindowPlacement(hWnd, WINDOWPLACEMENT{length = 44, flags, showCmd, ptMinPosition, ptMaxPosition,
    // rcNormalPosition}). rcNormalPosition is the restored rectangle (in the parent's coordinates for a child).
    exec.RegisterImportHandler("GetWindowPlacement", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window w;
        uint32_t len = 0;
        if (!wm->Snapshot(a[0], &w)) { SetLastError(kErrInvalidWindowHandle); cpu.regs[0] = 0u; return true; }
        if (!a[1] || !e.ReadGuestU32(a[1], len) || len != 44u) { SetLastError(kErrInvalidParameter); cpu.regs[0] = 0u; return true; }
        const bool restored = w.state == SIZE_RESTORED;
        const int32_t rx = restored ? w.x : w.nx, ry = restored ? w.y : w.ny;
        const int32_t rw = restored ? w.w : w.nw, rh = restored ? w.h : w.nh;
        const uint32_t show_cmd = w.state == SIZE_MINIMIZED ? 2u : w.state == SIZE_MAXIMIZED ? 3u : 1u;
        const uint32_t flags = (w.state == SIZE_MINIMIZED && w.restore_to_max) ? 2u : 0u; // WPF_RESTORETOMAXIMIZED
        const uint32_t out[11] = {44u, flags, show_cmd, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                  static_cast<uint32_t>(rx), static_cast<uint32_t>(ry),
                                  static_cast<uint32_t>(rx + rw), static_cast<uint32_t>(ry + rh)};
        e.WriteGuestBytes(a[1], out, sizeof(out));
        cpu.regs[0] = 1u;
        return true;
    });
    // GetAncestor(hWnd, gaFlags): GA_PARENT = 1 (the desktop for a top-level window), GA_ROOT = 2 (the
    // top-level window), GA_ROOTOWNER = 3 (follows owners too). NULL for the desktop or a bad handle.
    exec.RegisterImportHandler("GetAncestor", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window w;
        const bool found = wm->Snapshot(a[0], &w);
        if (!found || a[1] < 1u || a[1] > 3u) {
            if (a[0] != kDesktopHwnd) SetLastError(found ? kErrInvalidParameter : kErrInvalidWindowHandle);
            cpu.regs[0] = 0u;
            return true;
        }
        if (a[1] == 1u) {
            cpu.regs[0] = (w.parent != 0 && (w.style & WS_CHILD) && wm->Exists(w.parent)) ? static_cast<uint32_t>(w.parent)
                                                                                          : kDesktopHwnd;
        } else if (a[1] == 2u) {
            cpu.regs[0] = static_cast<uint32_t>(wm->TopLevelOf(a[0]));
        } else {
            uint64_t cur = a[0];
            for (int depth = 0; depth < 32; ++depth) {
                Window c;
                if (!wm->Snapshot(cur, &c) || c.parent == 0 || !wm->Exists(c.parent)) break;
                cur = c.parent;
            }
            cpu.regs[0] = static_cast<uint32_t>(cur);
        }
        return true;
    });
    // RegisterWindowMessageA(lpString): one id in 0xC000..0xFFFF per name, ignoring case.
    exec.RegisterImportHandler("RegisterWindowMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t sp = 0;
        if (!e.Pop32(cpu, sp)) return false;
        const std::string name = sp ? e.ReadGuestCString(sp, 300) : std::string();
        if (name.empty() || name.size() > 255u) { SetLastError(kErrInvalidParameter); cpu.regs[0] = 0u; return true; }
        const uint32_t id = wm->RegisterWindowMessage(name);
        if (!id) SetLastError(kErrNotEnoughMemory);
        cpu.regs[0] = id;
        return true;
    });
    // GetClassInfoA(hInstance, lpClassName, LPWNDCLASSA): a class of that instance (or CS_GLOBALCLASS); fills
    // the WNDCLASS except lpszClassName, which Windows leaves alone, and returns the class atom.
    exec.RegisterImportHandler("GetClassInfoA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        bool is_atom = false;
        const std::string n = ClassName(e, a[1], &is_atom);
        win32wnd::WndClass c;
        if (!wm->FindClass(n, is_atom, &c) || !a[2] || !(c.hinstance == a[0] || (c.style & kCsGlobalClass))) {
            SetLastError(kErrClassDoesNotExist);
            cpu.regs[0] = 0u;
            return true;
        }
        const uint32_t out[9] = {c.style, static_cast<uint32_t>(c.wndproc), c.cls_extra, c.wnd_extra,
                                 static_cast<uint32_t>(c.hinstance), static_cast<uint32_t>(c.icon),
                                 static_cast<uint32_t>(c.cursor), static_cast<uint32_t>(c.background),
                                 static_cast<uint32_t>(c.menu_name)};
        e.WriteGuestBytes(a[2], out, sizeof(out));
        cpu.regs[0] = c.atom;
        return true;
    });
    // Mouse capture: SetCapture returns the previous capture window (NULL: none) and the previous one gets
    // WM_CAPTURECHANGED (lParam = the new capture window); while it is set the host's mouse messages go to
    // the capturing window (the model's routing). The host pointer itself is not grabbed.
    exec.RegisterImportHandler("SetCapture", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        if (!wm->Exists(h)) { cpu.regs[0] = static_cast<uint32_t>(wm->Capture()); return true; }
        const uint32_t prev = static_cast<uint32_t>(wm->SetCapture(h));
        std::vector<Step> v;
        if (prev && prev != h) v.push_back(Send(prev, WM_CAPTURECHANGED, 0u, h));
        Run(e, cpu, wm, std::move(v), [prev] { return prev; });
        return true;
    });
    exec.RegisterImportHandler("ReleaseCapture", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        const uint32_t prev = static_cast<uint32_t>(wm->ReleaseCapture());
        std::vector<Step> v;
        if (prev) v.push_back(Send(prev, WM_CAPTURECHANGED, 0u, 0u));
        Run(e, cpu, wm, std::move(v), [] { return 1u; });
        return true;
    });
    exec.RegisterImportHandler("GetCapture", [wm](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = static_cast<uint32_t>(wm->Capture());
        return true;
    });

    // SetTimer(hWnd, nIDEvent, uElapse, lpTimerFunc) / KillTimer(hWnd, uIDEvent)
    exec.RegisterImportHandler("SetTimer", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        cpu.regs[0] = static_cast<uint32_t>(wm->SetTimer(e.CurrentThreadId(), a[0], a[1], a[2], a[3], e.PeekVirtualMicros()));
        return true;
    });
    exec.RegisterImportHandler("KillTimer", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        cpu.regs[0] = wm->KillTimer(a[0], a[1]) ? 1u : 0u;
        return true;
    });
}

} // namespace macky
