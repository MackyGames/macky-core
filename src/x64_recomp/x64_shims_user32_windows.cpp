// USER32 windows, messages, input, cursor, clipboard and MessageBox for PE32+ guests (see the
// header). The model (classes, HWNDs, per-thread queues, focus, host input, cursor, clipboard) is
// macky/win32_window.hpp, shared with the x86 executor; this file moves arguments between guest
// memory (Win64 ABI, UTF-16) and it, and runs window procedures with the synchronous CallGuest.
//
// Structure layouts are the x64 ones from winuser.h: MSG 48 bytes (hwnd 0, message 8, wParam 16,
// lParam 24, time 32, pt 36, lPrivate 44); WNDCLASSEXW 80 (lpfnWndProc 8, cbClsExtra 16,
// cbWndExtra 20, hInstance 24, hIcon 32, hCursor 40, hbrBackground 48, lpszMenuName 56,
// lpszClassName 64, hIconSm 72); WNDCLASSW 72 (same offsets, style at 0); CREATESTRUCTW 80
// (lpCreateParams 0, hInstance 8, hMenu 16, hwndParent 24, cy 32, cx 36, y 40, x 44, style 48,
// lpszName 56, lpszClass 64, dwExStyle 72); PAINTSTRUCT 72 (hdc 0, fErase 8, rcPaint 12);
// WINDOWPLACEMENT 44; INPUT 40 (type 0, union 8).

#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/host_dialog.hpp"
#include "macky/win32_keyboard.hpp"
#include "macky/win32_ui_system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace macky {

using namespace win32wnd;

// ---- X64Windowing ----------------------------------------------------------------------------------

void X64Windowing::SetHost(HostWindowHooks hooks) { windows.SetHooks(std::move(hooks)); }

void X64Windowing::SetKeyToggle(uint32_t vk, bool on) {
    input.SetToggle(vk, on);
    windows.SetSyncToggle(vk, on);
}

void X64Windowing::SetAppActive(bool active) { input.Post(WM_ACTIVATEAPP, active ? 1 : 0, 0); }

bool X64Windowing::WindowRect(uint64_t hwnd, int32_t r[4]) {
    Window w;
    if (!windows.Snapshot(hwnd, &w)) return false;
    r[0] = w.x;
    r[1] = w.y;
    r[2] = w.x + w.w;
    r[3] = w.y + w.h;
    return true;
}

bool X64Windowing::ClientScreenRect(uint64_t hwnd, int32_t r[4]) {
    Window w;
    if (!windows.Snapshot(hwnd, &w)) return false;
    w.ClientOrigin(&r[0], &r[1]);
    r[2] = r[0] + w.ClientW();
    r[3] = r[1] + w.ClientH();
    return true;
}

void X64Windowing::ResizeClient(uint64_t hwnd, int32_t cw, int32_t ch) {
    if (cw <= 0 || ch <= 0) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        resize_ = {hwnd, cw, ch};
        resize_pending_.store(true, std::memory_order_release);
    }
    windows.Wake();
}

bool X64Windowing::TakeHostResize(uint32_t tid, HostResize* out) {
    if (!resize_pending_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    Window w;
    const bool known = windows.Snapshot(resize_.hwnd, &w);
    if (known && w.owner_tid != tid) return false;
    if (!resize_pending_.exchange(false)) return false;
    *out = resize_;
    return known;
}

void X64Windowing::SetThreadsRunConcurrently(bool on) {
    std::lock_guard<std::mutex> lock(mu_);
    concurrent_ = on;
}
bool X64Windowing::ThreadsRunConcurrently() {
    std::lock_guard<std::mutex> lock(mu_);
    return concurrent_;
}

uint64_t X64Windowing::AddGetMessageHook(GetMessageHook hook) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t id = next_msg_hook_++;
    msg_hooks_.emplace_back(id, std::move(hook));
    return id;
}

void X64Windowing::RemoveGetMessageHook(uint64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    msg_hooks_.erase(std::remove_if(msg_hooks_.begin(), msg_hooks_.end(), [id](const auto& h) { return h.first == id; }),
                     msg_hooks_.end());
}

void X64Windowing::RunGetMessageHooks(X64HybridExecutor& e, uint32_t tid, const Message& m) {
    std::vector<GetMessageHook> hooks;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (msg_hooks_.empty()) return;
        for (const auto& h : msg_hooks_) hooks.push_back(h.second);
    }
    for (const auto& h : hooks) h(e, tid, m);   // outside the lock: a hook may add or remove hooks
}

namespace {

std::mutex g_of_mu;
std::map<const X64HybridExecutor*, std::weak_ptr<X64Windowing>> g_of;

using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint64_t kTebClientIdThread = 0x48;
constexpr uint32_t kErrorAccessDenied = 5, kErrorInvalidHandle = 6, kErrorInvalidParameter = 87,
                   kErrorInsufficientBuffer = 122, kErrorNoAccess = 998, kErrorInvalidWindowHandle = 1400,
                   kErrorInvalidMenuHandle = 1401, kErrorCannotFindWndClass = 1407, kErrorClassAlreadyExists = 1410,
                   kErrorInvalidIndex = 1413, kErrorClipboardNotOpen = 1418, kErrorControlIdNotFound = 1421,
                   kErrorInvalidThreadId = 1444, kErrorNoScrollbars = 1447, kErrorResourceTypeNotFound = 1813,
                   kErrorResourceNameNotFound = 1814, kErrorNoneMapped = 1332,
                   kErrorResourceDataNotFound = 1812, kErrorResourceLangNotFound = 1815, kErrorInvalidData = 13;
constexpr uint64_t kHdcBase = 0x0D000000u;
constexpr uint64_t kIconBase = 0x00C30000u;
constexpr uint64_t kWindowStation = 0x000000A0u;
constexpr uint32_t VK_F4 = 0x73;
constexpr int32_t GWLP_WNDPROC = -4, GWLP_HINSTANCE = -6, GWLP_HWNDPARENT = -8, GWLP_ID = -12, GWL_STYLE = -16,
                  GWL_EXSTYLE = -20, GWLP_USERDATA = -21;
constexpr uint32_t WS_EX_LAYERED = 0x00080000u;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

uint64_t Teb(const X64CpuState& cpu) { return cpu.gs_base ? cpu.gs_base : X64HybridExecutor::kTebVa; }
void SetLastError(X64CpuState& cpu, X64HybridExecutor& e, uint32_t code) { e.WriteU32(Teb(cpu) + kTebLastError, code); }

// GetCurrentThreadId of the calling guest thread: TEB.ClientId.UniqueThread.
uint32_t Tid(const X64CpuState& cpu, const X64HybridExecutor& e) {
    uint64_t t = 0;
    if (!e.ReadU64(Teb(cpu) + kTebClientIdThread, t) || t == 0) return X64HybridExecutor::kGuestThreadId;
    return static_cast<uint32_t>(t);
}

std::u16string ReadW(const X64HybridExecutor& e, uint64_t va, size_t max_len = 32768) {
    std::u16string s;
    for (size_t i = 0; va && i < max_len; ++i) {
        char16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(c);
    }
    return s;
}

// Copies s (truncated to cch - 1) plus NUL; returns the characters copied.
uint64_t WriteW(X64HybridExecutor& e, uint64_t va, const std::u16string& s, uint64_t cch) {
    if (!va || cch == 0) return 0;
    const size_t n = std::min<uint64_t>(s.size(), cch - 1);
    std::u16string t = s.substr(0, n);
    t.push_back(0);
    e.WriteMem(va, t.data(), 2 * t.size());
    return n;
}

// Class name argument: an atom (<= 0xFFFF) or a UTF-16 string.
std::string ClassArg(const X64HybridExecutor& e, uint64_t v, bool* is_atom) {
    *is_atom = v <= 0xFFFF;
    if (*is_atom) return std::to_string(v);
    return Utf16ToUtf8(ReadW(e, v, 256));
}

struct PrimaryRect {
    int32_t r[4] = {0, 0, 1920, 1080};
    PrimaryRect() {
        const auto outs = dxgi::EnumerateOutputs();
        if (!outs.empty()) {
            r[0] = outs.front().left;
            r[1] = outs.front().top;
            r[2] = outs.front().right;
            r[3] = outs.front().bottom;
        }
    }
};

// Per-executor state beyond the shared model.
struct State {
    std::shared_ptr<X64Windowing> w;
    std::mutex mu;
    std::set<std::string> logged;
    std::map<uint32_t, uint64_t> clip_handles;   // GetClipboardData blocks the clipboard owns
    struct LayeredAttrs { uint32_t key = 0, alpha = 0, flags = 0; };
    std::map<uint64_t, LayeredAttrs> layered;      // SetLayeredWindowAttributes
    std::unique_ptr<PrimaryRect> primary;
    // LoadIconW and LoadCursorW are LR_SHARED: the same module + name hands back the same handle.
    std::map<std::pair<uint64_t, std::string>, uint64_t> shared_icons;
    std::map<std::pair<uint64_t, std::string>, uint64_t> shared_cursors;

    void LogOnce(const std::string& what) {
        std::lock_guard<std::mutex> lock(mu);
        if (logged.insert(what).second) std::fprintf(stderr, "[x64 user32] %s\n", what.c_str());
    }
    void Primary(int32_t r[4]) {
        std::lock_guard<std::mutex> lock(mu);
        if (!primary) primary = std::make_unique<PrimaryRect>();
        std::memcpy(r, primary->r, 16);
    }
};

// One import call: the executor, the shared state, and whether a guest call stopped the run.
struct Ctx {
    X64HybridExecutor& e;
    X64CpuState& cpu;
    State& s;
    uint32_t tid;
    // The arguments, read at entry: a window procedure run through CallGuest clobbers RCX..R9.
    uint64_t args[12] = {};
    bool failed = false;
    WindowManager& wm() { return s.w->windows; }
};

uint64_t DefProc(Ctx& c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
uint64_t Send(Ctx& c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);
bool DestroyWindowImpl(Ctx& c, uint64_t hwnd);

uint64_t CallProc(Ctx& c, uint64_t proc, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    if (c.failed) return 0;
    if (!proc) return DefProc(c, hwnd, msg, wp, lp);
    if (c.wm().Trace())
        std::fprintf(stderr, "[wnd] send hwnd=0x%llx msg=0x%x wp=0x%llx lp=0x%llx\n", static_cast<unsigned long long>(hwnd), msg,
                     static_cast<unsigned long long>(wp), static_cast<unsigned long long>(lp));
    const uint64_t r = c.e.CallGuest(proc, {hwnd, msg, wp, lp});
    if (c.e.GuestCallFailed()) c.failed = true;
    return r;
}

// Runs the messages other threads sent to the calling thread's windows (before its posted ones).
void ProcessSent(Ctx& c) {
    while (!c.failed) {
        auto sm = c.wm().TakeSent(c.tid);
        if (!sm) return;
        Window w;
        const uint64_t r = c.wm().Snapshot(sm->msg.hwnd, &w)
                               ? CallProc(c, w.wndproc, sm->msg.hwnd, sm->msg.message, sm->msg.wparam, sm->msg.lparam)
                               : 0;
        sm->Complete(r);
    }
}

uint64_t Send(Ctx& c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    if (c.failed) return 0;
    Window w;
    if (!c.wm().Snapshot(hwnd, &w)) return 0;
    if (w.owner_tid != c.tid) {
        Message m;
        m.hwnd = hwnd;
        m.message = msg;
        m.wparam = wp;
        m.lparam = lp;
        auto sm = c.wm().QueueSent(w.owner_tid, m);
        if (!c.s.w->ThreadsRunConcurrently()) {
            c.s.LogOnce("SendMessage to a window of another thread (tid " + std::to_string(w.owner_tid) +
                        "): queued for its owner; without concurrent threads the sender cannot wait and gets 0");
            return 0;
        }
        uint64_t r = 0;
        for (;;) { // the owner answers from its own message loop: it needs the executor meanwhile
            bool answered = false;
            c.e.RunMaybeSlow([&] { answered = sm->Wait(5, &r); }, "SendMessage");
            if (answered) break;
            ProcessSent(c); // a thread waiting in SendMessage still answers the messages sent to it
            if (c.failed) return 0;
        }
        return r;
    }
    return CallProc(c, w.wndproc, hwnd, msg, wp, lp);
}

void SendShow(Ctx& c, const Window& w, bool activate, bool with_size) {
    for (const Message& m : WindowManager::ShowMessages(w, c.tid, activate, with_size)) {
        Send(c, w.hwnd, m.message, m.wparam, m.lparam);
        if (c.failed) return;
    }
}

// ShowWindow(hwnd, nCmdShow) body: returns whether the window was visible before.
bool ShowImpl(Ctx& c, uint64_t hwnd, uint32_t cmd) {
    const bool show = cmd != 0; // SW_HIDE
    const bool activate = cmd != 4 && cmd != 7 && cmd != 8; // SW_SHOWNOACTIVATE / SHOWMINNOACTIVE / SHOWNA
    bool was = false, with_size = false;
    Window snap;
    {
        std::lock_guard<std::mutex> lock(c.wm().Mutex());
        Window* w = c.wm().FindLocked(hwnd);
        if (!w) return false;
        was = w->visible;
        w->visible = show;
        if (show) w->style |= WS_VISIBLE; else w->style &= ~WS_VISIBLE;
        if (show && !was) w->invalid = true;
        with_size = show && !w->size_sent;
        if (with_size) w->size_sent = true;
        snap = *w;
    }
    const HostWindowHooks hooks = c.wm().Hooks();
    if (show != was && hooks.show && snap.layer) hooks.show(hwnd, show);
    if (show && !was) {
        if (activate && snap.parent == 0) {
            c.wm().SetActive(hwnd);
            if (hooks.activate && snap.layer) hooks.activate(hwnd);
        }
        SendShow(c, snap, activate, with_size);
    } else if (!show && was) {
        Send(c, hwnd, WM_SHOWWINDOW, 0, 0);
    }
    return was;
}

// Moves / resizes (screen pixels for top-level windows) and sends WM_MOVE / WM_SIZE.
void MoveImpl(Ctx& c, uint64_t hwnd, bool move, int32_t x, int32_t y, bool size, int32_t cx, int32_t cy, bool repaint) {
    Window snap;
    bool moved = false, resized = false;
    {
        std::lock_guard<std::mutex> lock(c.wm().Mutex());
        Window* w = c.wm().FindLocked(hwnd);
        if (!w) return;
        if (move && (w->x != x || w->y != y)) { w->x = x; w->y = y; moved = true; }
        if (size && (w->w != cx || w->h != cy)) { w->w = std::max(0, cx); w->h = std::max(0, cy); resized = true; }
        if ((resized || repaint) && w->visible) w->invalid = true;
        snap = *w;
    }
    if (!moved && !resized) return;
    const HostWindowHooks hooks = c.wm().Hooks();
    if (hooks.move && snap.layer) hooks.move(hwnd, snap.x, snap.y, snap.w, snap.h, snap.ClientW(), snap.ClientH());
    if (moved) {
        int32_t ox, oy;
        snap.ClientOrigin(&ox, &oy);
        Send(c, hwnd, WM_MOVE, 0, WindowManager::SizeLParam(ox, oy));
    }
    if (resized) Send(c, hwnd, WM_SIZE, 0, WindowManager::SizeLParam(snap.ClientW(), snap.ClientH()));
}

bool DestroyWindowImpl(Ctx& c, uint64_t hwnd) {
    Window w;
    if (!c.wm().Snapshot(hwnd, &w)) {
        SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
        return false;
    }
    if (w.owner_tid != c.tid) {
        SetLastError(c.cpu, c.e, kErrorAccessDenied); // another thread's window
        return false;
    }
    const HostWindowHooks hooks = c.wm().Hooks();
    if (w.visible && hooks.show && w.layer) hooks.show(hwnd, false);
    Send(c, hwnd, WM_DESTROY, 0, 0);
    for (uint64_t child : c.wm().Children(hwnd)) {
        if (c.failed) break;
        DestroyWindowImpl(c, child);
    }
    Send(c, hwnd, WM_NCDESTROY, 0, 0);
    if (hooks.destroy && w.layer) hooks.destroy(hwnd);
    c.wm().RemoveWindow(hwnd);
    if (c.wm().Trace()) std::fprintf(stderr, "[wnd] DestroyWindow hwnd=0x%llx\n", static_cast<unsigned long long>(hwnd));
    return true;
}

void SetTitle(Ctx& c, uint64_t hwnd, const std::u16string& t) {
    bool has_layer = false;
    {
        std::lock_guard<std::mutex> lock(c.wm().Mutex());
        Window* w = c.wm().FindLocked(hwnd);
        if (!w) return;
        w->title = t;
        has_layer = w->layer != nullptr;
    }
    const HostWindowHooks hooks = c.wm().Hooks();
    if (hooks.set_title && has_layer) hooks.set_title(hwnd, Utf16ToUtf8(t));
}

// DefWindowProcW: what the defaults of a window class do (winuser.h DefWindowProc remarks).
uint64_t DefProc(Ctx& c, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    switch (msg) {
        case WM_NCCREATE: {
            uint64_t name = 0;
            if (lp && c.e.ReadU64(lp + 56, name) && name) SetTitle(c, hwnd, ReadW(c.e, name, 4096));
            return 1;
        }
        case WM_CLOSE: DestroyWindowImpl(c, hwnd); return 0;
        case WM_PAINT: c.wm().Validate(hwnd); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_NCACTIVATE: return 1;
        case WM_NCHITTEST: return HTCLIENT;
        case WM_MOUSEACTIVATE: return 1; // MA_ACTIVATE
        case WM_SETCURSOR: {
            Window w;
            if ((lp & 0xFFFF) == HTCLIENT && c.wm().Snapshot(hwnd, &w) && w.class_cursor) {
                c.s.w->cursor.Set(w.class_cursor);
                return 1;
            }
            return 0;
        }
        case WM_ACTIVATE:
            if ((wp & 0xFFFF) != 0) c.wm().SetFocus(hwnd);
            return 0;
        case WM_SETTEXT: SetTitle(c, hwnd, ReadW(c.e, lp, 4096)); return 1;
        case WM_GETTEXT: {
            Window w;
            return c.wm().Snapshot(hwnd, &w) ? WriteW(c.e, lp, w.title, wp) : 0;
        }
        case WM_GETTEXTLENGTH: {
            Window w;
            return c.wm().Snapshot(hwnd, &w) ? w.title.size() : 0;
        }
        case WM_SYSCOMMAND:
            if ((wp & 0xFFF0) == SC_CLOSE) Send(c, hwnd, WM_CLOSE, 0, 0);
            return 0;
        case WM_SYSKEYDOWN:
            if (wp == VK_F4 && (lp & (1ull << 29))) { // Alt+F4
                Message m;
                m.hwnd = hwnd;
                m.message = WM_SYSCOMMAND;
                m.wparam = SC_CLOSE;
                c.wm().PostToWindow(c.tid, m);
            }
            return 0;
        default: return 0;
    }
}

void WriteMsg(X64HybridExecutor& e, uint64_t va, const Message& m, uint32_t time) {
    if (!va) return;
    uint8_t b[48] = {};
    std::memcpy(b + 0, &m.hwnd, 8);
    std::memcpy(b + 8, &m.message, 4);
    std::memcpy(b + 16, &m.wparam, 8);
    std::memcpy(b + 24, &m.lparam, 8);
    std::memcpy(b + 32, &time, 4);
    std::memcpy(b + 36, &m.pt_x, 4);
    std::memcpy(b + 40, &m.pt_y, 4);
    e.WriteMem(va, b, sizeof(b));
}

// WM_DRAWCLIPBOARD goes to the first viewer of the chain (each viewer forwards it to the next one).
void NotifyClipboardViewers(Ctx& c) {
    const std::vector<uint64_t> v = c.s.w->clipboard.Viewers();
    if (v.empty()) return;
    Message m;
    m.hwnd = v.front();
    m.message = WM_DRAWCLIPBOARD;
    m.time = static_cast<uint32_t>(c.e.VirtualMicros() / 1000);
    c.s.w->input.CursorPos(&m.pt_x, &m.pt_y);
    c.wm().PostToWindow(c.tid, m);
}

// Another Mac app copied since the guest last looked: the viewer chain hears of it, as on Windows.
// Reads the host counter at most every Clipboard::kHostPollMs and only while a viewer exists.
void PollHostClipboard(Ctx& c) {
    Clipboard& cb = c.s.w->clipboard;
    if (cb.Viewers().empty()) return;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    if (!cb.HostPollDue(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count()))) return;
    if (cb.TakeHostChange(c.wm().Hooks())) NotifyClipboardViewers(c);
}

// X64Windowing::ResizeClient, on the thread that owns the window.
void ApplyHostResize(Ctx& c) {
    X64Windowing::HostResize r;
    if (!c.s.w->TakeHostResize(c.tid, &r)) return;
    {
        std::lock_guard<std::mutex> lock(c.wm().Mutex());
        Window* w = c.wm().FindLocked(r.hwnd);
        if (!w || (w->ClientW() == r.cw && w->ClientH() == r.ch)) return;
        w->w += r.cw - w->ClientW();
        w->h += r.ch - w->ClientH();
        if (w->visible) w->invalid = true;
    }
    Send(c, r.hwnd, WM_ENTERSIZEMOVE, 0, 0);
    Send(c, r.hwnd, WM_SIZE, 0, WindowManager::SizeLParam(r.cw, r.ch));
    Send(c, r.hwnd, WM_EXITSIZEMOVE, 0, 0);
}

bool Next(Ctx& c, uint64_t filter, uint32_t lo, uint32_t hi, bool remove, Message& m) {
    PollHostClipboard(c);
    ApplyHostResize(c);
    // The host reads this counter to tell a guest that still pumps messages from a hung one.
    if (c.wm().HasVisibleWindow(c.tid)) c.s.w->NoteMessagePump();
    // WM_MOUSELEAVE reaches a window only while TrackMouseEvent asked for it (the model's tracking).
    return c.wm().NextMessage(c.tid, filter, lo, hi, remove, c.e.VirtualMicros(), &c.s.w->input, m);
}

// A hardware mouse message leaving the queue (PeekMessage PM_REMOVE / GetMessage): as on Windows, the window
// under the pointer is hit-tested and picks the cursor first, WM_NCHITTEST (screen point) and then WM_SETCURSOR
// (wParam = that window, LOWORD(lParam) = the hit code, HIWORD(lParam) = the mouse message), unless a window
// captured the mouse (Microsoft Learn, WM_SETCURSOR and WM_NCHITTEST). Wheel messages do not move the pointer.
void SendCursorMessages(Ctx& c, const Message& m) {
    if (!m.hw || m.message < WM_MOUSEMOVE || m.message > 0x020D || m.message == WM_MOUSEWHEEL) return;
    if (c.wm().Capture()) return;
    const uint64_t pt = (static_cast<uint64_t>(static_cast<uint16_t>(m.pt_y)) << 16) | static_cast<uint16_t>(m.pt_x);
    const uint64_t ht = Send(c, m.hwnd, WM_NCHITTEST, 0, pt);
    if (c.failed) return;
    Send(c, m.hwnd, WM_SETCURSOR, m.hwnd, (static_cast<uint64_t>(m.message) << 16) | (ht & 0xFFFF));
}

uint64_t FilterArg(uint64_t h) { return (h == ~0ull || h == 0xFFFFFFFFull) ? ~0ull : h; }

// GWL indices as the LONG / LONG_PTR the guest passes.
int32_t Index(uint64_t v) { return static_cast<int32_t>(static_cast<uint32_t>(v)); }

// ---- SID helpers (advapi32) -----------------------------------------------------------------------

// The one local user (GetUserName "macky"): S-1-5-21-0-0-0-1000, as an unjoined machine's first user.
std::vector<uint8_t> UserSid() {
    std::vector<uint8_t> sid = {1, 5, 0, 0, 0, 0, 0, 5};
    for (uint32_t sub : {21u, 0u, 0u, 0u, 1000u})
        for (int i = 0; i < 4; ++i) sid.push_back(static_cast<uint8_t>(sub >> (8 * i)));
    return sid;
}

// The class name of a window of the model, or of the two fixed windows (desktop "#32769", shell "Progman").
bool WindowClassName(Ctx& c, uint64_t hwnd, std::string* out) {
    if (hwnd == X64Windowing::kDesktopHwnd) { *out = "#32769"; return true; }
    if (hwnd == X64Windowing::kShellHwnd) { *out = "Progman"; return true; }
    Window w;
    if (!c.wm().Snapshot(hwnd, &w)) return false;
    WndClass k;
    *out = c.wm().FindClass(w.class_key, false, &k) && !k.name_utf8.empty() ? k.name_utf8 : w.class_key;
    return true;
}

// Title of the two fixed windows: Progman is "Program Manager", the desktop has none.
bool FixedWindowText(uint64_t hwnd, std::u16string* out) {
    if (hwnd == X64Windowing::kShellHwnd) { *out = u"Program Manager"; return true; }
    if (hwnd == X64Windowing::kDesktopHwnd) { out->clear(); return true; }
    return false;
}

// Top-level windows, topmost first: the model keeps them bottom to top (BringToTop moves one last); Progman is below all.
std::vector<uint64_t> TopLevelZOrder(Ctx& c) {
    std::vector<uint64_t> v = c.wm().TopLevelWindows();
    std::reverse(v.begin(), v.end());
    v.push_back(X64Windowing::kShellHwnd);
    return v;
}

// Children of `parent`, topmost first (a later sibling is above an earlier one); the shell window has none.
std::vector<uint64_t> ChildrenZOrder(Ctx& c, uint64_t parent) {
    std::vector<uint64_t> v;
    if (parent != X64Windowing::kShellHwnd) v = c.wm().Children(parent);
    std::reverse(v.begin(), v.end());
    return v;
}

// Calls fn(hwnd, lparam) for each window of `list` (and with `descend` for each one's children, depth first) while it
// returns nonzero; a window destroyed meanwhile is skipped. False when a callback returned FALSE, when the guest call failed
// or when the list was empty; true only when at least one window was enumerated and all callbacks returned TRUE.
bool EnumWindowList(Ctx& c, const std::vector<uint64_t>& list, uint64_t fn, uint64_t lparam, bool descend) {
    bool any = false;
    std::function<bool(const std::vector<uint64_t>&)> walk = [&](const std::vector<uint64_t>& v) {
        for (uint64_t h : v) {
            if (h != X64Windowing::kShellHwnd && !c.wm().Exists(h)) continue;
            any = true;
            const uint64_t r = c.e.CallGuest(fn, {h, lparam});
            if (c.e.GuestCallFailed()) { c.failed = true; return false; }
            if ((r & 0xFFFFFFFFull) == 0) return false;
            if (descend && h != X64Windowing::kShellHwnd && !walk(ChildrenZOrder(c, h))) return false;
        }
        return true;
    };
    return walk(list) && any;
}



// ---- PE resources of a module mapped in guest memory (FindResourceW / LoadResource) -------------
// hModule is the image base: IMAGE_DOS_HEADER, IMAGE_NT_HEADERS (PE32 or PE32+), data directory 2
// (IMAGE_DIRECTORY_ENTRY_RESOURCE), then the type / name / language tree of
// IMAGE_RESOURCE_DIRECTORY (16 bytes + 8-byte entries; high bit of Name = string offset, of
// OffsetToData = subdirectory) ending in an IMAGE_RESOURCE_DATA_ENTRY (RVA, Size).
// A name is a MAKEINTRESOURCE id (<= 0xFFFF), "#<decimal>" (an id, as FindResource parses it) or a
// string compared without case. Language: neutral, then en-US, then the first (one language is
// what game executables carry; AoMRT_s.exe has 0x0409 only).
struct ResName {
    bool is_id = true;
    uint32_t id = 0;
    std::u16string upper;
};

char16_t UpperW(char16_t ch) { return (ch >= u'a' && ch <= u'z') ? static_cast<char16_t>(ch - 32) : ch; }

ResName ResNameArg(const X64HybridExecutor& e, uint64_t v) {
    ResName n;
    if (v <= 0xFFFF) { n.id = static_cast<uint32_t>(v); return n; }
    std::u16string str = ReadW(e, v, 256);
    if (!str.empty() && str[0] == u'#') {
        uint32_t id = 0;
        for (size_t i = 1; i < str.size() && str[i] >= u'0' && str[i] <= u'9'; ++i) id = id * 10u + (str[i] - u'0');
        n.id = id & 0xFFFFu;
        return n;
    }
    n.is_id = false;
    for (char16_t ch : str) n.upper.push_back(UpperW(ch));
    return n;
}

std::string ResNameKey(const ResName& n) {
    return n.is_id ? "#" + std::to_string(n.id) : Utf16ToUtf8(n.upper);
}

// Entry of directory `dir` (offset in the resource section) matching `name`; *sub = its OffsetToData.
bool FindResEntry(const X64HybridExecutor& e, uint64_t rsrc, uint32_t dir, const ResName& name, uint32_t* sub) {
    uint16_t named = 0, ids = 0;
    if (!e.ReadMem(rsrc + dir + 12, &named, 2) || !e.ReadMem(rsrc + dir + 14, &ids, 2)) return false;
    for (uint32_t i = 0; i < static_cast<uint32_t>(named) + ids; ++i) {
        uint32_t nm = 0, od = 0;
        if (!e.ReadU32(rsrc + dir + 16 + 8 * i, nm) || !e.ReadU32(rsrc + dir + 20 + 8 * i, od)) return false;
        bool match = false;
        if (nm & 0x80000000u) {
            if (name.is_id) continue;
            const uint64_t q = rsrc + (nm & 0x7FFFFFFFu);
            uint16_t len = 0;
            if (!e.ReadMem(q, &len, 2) || len != name.upper.size()) continue;
            std::u16string str(len, 0);
            if (len && !e.ReadMem(q + 2, str.data(), 2u * len)) continue;
            match = true;
            for (size_t k = 0; k < str.size() && match; ++k) match = UpperW(str[k]) == name.upper[k];
        } else {
            match = name.is_id && nm == name.id;
        }
        if (match) { *sub = od; return true; }
    }
    return false;
}

// FindResourceW + LoadResource + SizeofResource. 0 on success, else the Win32 error code.
uint32_t FindModuleResource(const X64HybridExecutor& e, uint64_t base, uint32_t type, const ResName& name,
                            uint64_t* data_va, uint32_t* size) {
    uint16_t mz = 0;
    uint32_t lfanew = 0, pe = 0;
    if (!e.ReadMem(base, &mz, 2) || mz != 0x5A4D || !e.ReadU32(base + 0x3C, lfanew) || !e.ReadU32(base + lfanew, pe) ||
        pe != 0x00004550u)
        return kErrorResourceDataNotFound;
    const uint64_t opt = base + lfanew + 24;
    uint16_t magic = 0;
    if (!e.ReadMem(opt, &magic, 2) || (magic != 0x20B && magic != 0x10B)) return kErrorResourceDataNotFound;
    const uint64_t dd = opt + (magic == 0x20B ? 112 : 96);
    uint32_t num_dirs = 0, rva = 0, rsize = 0;
    if (!e.ReadU32(opt + (magic == 0x20B ? 108 : 92), num_dirs) || num_dirs < 3 || !e.ReadU32(dd + 16, rva) ||
        !e.ReadU32(dd + 20, rsize) || rva == 0 || rsize == 0)
        return kErrorResourceDataNotFound;
    const uint64_t rsrc = base + rva;
    ResName t;
    t.id = type;
    uint32_t od = 0;
    if (!FindResEntry(e, rsrc, 0, t, &od) || !(od & 0x80000000u)) return kErrorResourceTypeNotFound;
    const uint32_t names = od & 0x7FFFFFFFu;
    if (!FindResEntry(e, rsrc, names, name, &od) || !(od & 0x80000000u)) return kErrorResourceNameNotFound;
    const uint32_t langs = od & 0x7FFFFFFFu;
    uint32_t leaf = 0;
    bool found = false;
    for (uint32_t lang : {0u, 0x0409u}) {
        ResName l;
        l.id = lang;
        if (FindResEntry(e, rsrc, langs, l, &leaf)) { found = true; break; }
    }
    if (!found) {   // the first language
        uint16_t named = 0, ids = 0;
        e.ReadMem(rsrc + langs + 12, &named, 2);
        e.ReadMem(rsrc + langs + 14, &ids, 2);
        if (named + ids == 0 || !e.ReadU32(rsrc + langs + 20, leaf)) return kErrorResourceLangNotFound;
    }
    if (leaf & 0x80000000u) return kErrorResourceDataNotFound;
    uint32_t data_rva = 0, data_size = 0;
    if (!e.ReadU32(rsrc + leaf, data_rva) || !e.ReadU32(rsrc + leaf + 4, data_size)) return kErrorResourceDataNotFound;
    *data_va = base + data_rva;
    *size = data_size;
    return 0;
}

// LookupIconIdFromDirectoryEx(GRPICONDIR, fIcon, cx, cy, LR_DEFAULTCOLOR): the entry whose size
// is closest to cx x cy (|dw| + |dh|; for icons type 1 width/height 0 mean 256; for cursors type 2
// wWidth/wHeight are 16-bit and wHeight is doubled for XOR + AND masks), then the one whose color
// depth is closest to the screen's (32 bits). Wine user32/cursoricon.c CURSORICON_FindBestIcon
// (LR_DEFAULTSIZE: SM_CXICON x SM_CYICON / SM_CXCURSOR x SM_CYCURSOR) and CURSORICON_GetResIconEntry.
// 0: none.
uint16_t BestIconId(const std::vector<uint8_t>& dir, bool is_icon, uint32_t cx, uint32_t cy) {
    if (dir.size() < 6) return 0;
    const uint16_t type = static_cast<uint16_t>(dir[2] | (dir[3] << 8));
    const uint16_t count = static_cast<uint16_t>(dir[4] | (dir[5] << 8));
    const uint16_t expected_type = is_icon ? 1u : 2u;
    if (type != expected_type || count == 0 || dir.size() < 6u + 14u * count) return 0;
    auto entry = [&](uint32_t i, uint32_t* w, uint32_t* h, uint32_t* bits, uint16_t* id) {
        const uint8_t* p = dir.data() + 6 + 14 * i;
        *bits = static_cast<uint32_t>(p[6] | (p[7] << 8));
        if (is_icon) {
            *w = p[0] ? p[0] : 256u;
            *h = p[1] ? p[1] : 256u;
            if (*bits == 0 && p[2]) {   // wBitCount 0: from bColorCount
                *bits = 1;
                while ((1u << *bits) < p[2]) ++*bits;
            }
        } else {
            *w = static_cast<uint32_t>(p[0] | (p[1] << 8));
            *h = static_cast<uint32_t>(p[2] | (p[3] << 8)) / 2u;
        }
        *id = static_cast<uint16_t>(p[12] | (p[13] << 8));
    };
    auto diff = [](uint32_t a, uint32_t b) { return a > b ? a - b : b - a; };
    uint32_t best_size = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t w, h, bits;
        uint16_t id;
        entry(i, &w, &h, &bits, &id);
        best_size = std::min(best_size, diff(w, cx) + diff(h, cy));
    }
    uint32_t best_color = UINT32_MAX;
    uint16_t best = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t w, h, bits;
        uint16_t id;
        entry(i, &w, &h, &bits, &id);
        if (diff(w, cx) + diff(h, cy) != best_size) continue;
        if (diff(bits, 32) < best_color) { best_color = diff(bits, 32); best = id; }
    }
    return best;
}

} // namespace

std::shared_ptr<X64Windowing> X64WindowingOf(const X64HybridExecutor& ex) {
    std::lock_guard<std::mutex> lock(g_of_mu);
    auto it = g_of.find(&ex);
    return it == g_of.end() ? nullptr : it->second.lock();
}

std::shared_ptr<X64Windowing> RegisterX64User32WindowShims(X64HybridExecutor& ex) {
    auto st = std::make_shared<State>();
    st->w = std::make_shared<X64Windowing>();
    st->w->SetThreadsRunConcurrently(ex.ThreadMode() == X64ThreadMode::Concurrent);
    {
        std::lock_guard<std::mutex> lock(g_of_mu);
        g_of[&ex] = st->w;
    }
    std::weak_ptr<X64Windowing> weak = st->w;
    st->w->input.SetWake([weak] {
        if (auto w = weak.lock()) w->windows.Wake();
    });

    using H = std::function<bool(Ctx&)>;
    auto reg = [&ex, st](const char* name, H body, const char* dll = "user32.dll") {
        X64HybridExecutor::ImportHandler h = [st, body](X64CpuState& cpu, X64HybridExecutor& e) {
            Ctx c{e, cpu, *st, Tid(cpu, e)};
            for (int i = 0; i < 12; ++i) c.args[i] = e.Arg(i);
            const bool ok = body(c);
            return ok && !c.failed;
        };
        ex.RegisterImport(name, h);
        ex.RegisterImport(std::string(dll) + "!" + name, h);
    };
    auto A = [](Ctx& c, int i) { return c.args[i]; };

    // ---- classes ----
    // ATOM RegisterClassExW(const WNDCLASSEXW*) / RegisterClassW(const WNDCLASSW*)
    auto register_class = [A](bool ex_form) {
        return [A, ex_form](Ctx& c) {
            const uint64_t p = A(c, 0);
            uint32_t cb = 0, style = 0, cls_extra = 0, wnd_extra = 0;
            uint64_t proc = 0, inst = 0, icon = 0, cursor = 0, brush = 0, name = 0;
            if (!p || (ex_form && (!c.e.ReadU32(p, cb) || cb != 80))) {
                SetLastError(c.cpu, c.e, kErrorInvalidParameter);
                Ret(c.cpu, 0);
                return true;
            }
            c.e.ReadU32(p + (ex_form ? 4 : 0), style);
            c.e.ReadU64(p + 8, proc);
            c.e.ReadU32(p + 16, cls_extra);
            c.e.ReadU32(p + 20, wnd_extra);
            c.e.ReadU64(p + 24, inst);
            c.e.ReadU64(p + 32, icon);
            c.e.ReadU64(p + 40, cursor);
            c.e.ReadU64(p + 48, brush);
            c.e.ReadU64(p + 64, name);
            WndClass k;
            k.style = style;
            k.wndproc = proc;
            k.cls_extra = cls_extra;
            k.wnd_extra = std::min<uint32_t>(wnd_extra, 40000);
            k.hinstance = inst;
            k.icon = icon;
            k.cursor = cursor;
            k.background = brush;
            bool is_atom = false;
            const std::string n = ClassArg(c.e, name, &is_atom);
            const uint16_t atom = c.wm().RegisterClass(n, is_atom, k);
            if (!atom) SetLastError(c.cpu, c.e, kErrorClassAlreadyExists);
            Ret(c.cpu, atom);
            return true;
        };
    };
    reg("RegisterClassExW", register_class(true));
    reg("RegisterClassW", register_class(false));
    reg("UnregisterClassW", [A](Ctx& c) {
        bool is_atom = false;
        const std::string n = ClassArg(c.e, A(c, 0), &is_atom);
        const bool ok = c.wm().UnregisterClass(n, is_atom);
        if (!ok) SetLastError(c.cpu, c.e, kErrorCannotFindWndClass);
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });

    // ---- windows ----
    // HWND CreateWindowExW(dwExStyle, lpClassName, lpWindowName, dwStyle, X, Y, nWidth, nHeight,
    //                      hWndParent, hMenu, hInstance, lpParam)
    reg("CreateWindowExW", [A](Ctx& c) {
        bool is_atom = false;
        const std::string cname = ClassArg(c.e, A(c, 1), &is_atom);
        WndClass cls;
        if (!c.wm().FindClass(cname, is_atom, &cls)) {
            SetLastError(c.cpu, c.e, kErrorCannotFindWndClass);
            Ret(c.cpu, 0);
            return true;
        }
        Window w;
        w.wndproc = cls.wndproc;
        w.class_key = cls.key;
        w.class_cursor = cls.cursor;
        w.extra.assign(cls.wnd_extra, 0);
        w.ex_style = static_cast<uint32_t>(A(c, 0));
        w.style = static_cast<uint32_t>(A(c, 3)) & ~WS_VISIBLE; // shown after WM_CREATE
        const bool want_visible = (static_cast<uint32_t>(A(c, 3)) & WS_VISIBLE) != 0;
        const auto x = static_cast<int32_t>(A(c, 4)), y = static_cast<int32_t>(A(c, 5));
        const auto cx = static_cast<int32_t>(A(c, 6)), cy = static_cast<int32_t>(A(c, 7));
        int32_t pr[4];
        c.s.Primary(pr);
        // CW_USEDEFAULT: the primary monitor's origin and 3/4 of its size.
        w.x = x == kCwUseDefault ? pr[0] : x;
        w.y = x == kCwUseDefault ? pr[1] : y;
        w.w = cx == kCwUseDefault ? (pr[2] - pr[0]) * 3 / 4 : cx;
        w.h = cx == kCwUseDefault ? (pr[3] - pr[1]) * 3 / 4 : cy;
        w.parent = A(c, 8);
        if (w.parent && !(w.style & WS_CHILD)) { w.owner = w.parent; w.parent = 0; } // owned popup
        w.id = A(c, 9);
        w.hinstance = A(c, 10);
        w.owner_tid = c.tid;
        w.unicode = true;
        if (w.parent && !c.wm().Exists(w.parent)) {
            SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
            Ret(c.cpu, 0);
            return true;
        }
        const uint64_t name_va = A(c, 2);
        w.title = (name_va && name_va > 0xFFFF) ? ReadW(c.e, name_va, 4096) : std::u16string();
        const uint64_t hwnd = c.wm().CreateWindow(w);
        std::fprintf(stderr, "[x64 CreateWindowExW] class='%s' title='%s' style=0x%x ex=0x%x %dx%d at %d,%d -> hwnd=0x%llx\n",
                     cls.name_utf8.c_str(), Utf16ToUtf8(w.title).c_str(), static_cast<uint32_t>(A(c, 3)), w.ex_style, w.w,
                     w.h, w.x, w.y, static_cast<unsigned long long>(hwnd));

        // The host's window (top-level only), before the procedure sees the window.
        const HostWindowHooks hooks = c.wm().Hooks();
        if (!(w.style & WS_CHILD) && hooks.create) {
            HostWindowDesc d;
            d.hwnd = hwnd;
            d.title_utf8 = Utf16ToUtf8(w.title);
            d.class_utf8 = cls.name_utf8;
            d.x = w.x; d.y = w.y; d.width = w.w; d.height = w.h;
            d.client_width = w.ClientW();
            d.client_height = w.ClientH();
            d.style = w.style; d.ex_style = w.ex_style; d.parent = w.owner;
            void* layer = hooks.create(d);
            std::lock_guard<std::mutex> lock(c.wm().Mutex());
            if (Window* p = c.wm().FindLocked(hwnd)) p->layer = layer;
        }

        // WM_NCCREATE / WM_CREATE with a CREATESTRUCTW in guest memory (freed afterwards).
        const uint64_t cs = c.e.HeapAlloc(80, true);
        if (cs) {
            c.e.WriteU64(cs + 0, A(c, 11));
            c.e.WriteU64(cs + 8, w.hinstance);
            c.e.WriteU64(cs + 16, w.id);
            c.e.WriteU64(cs + 24, A(c, 8));
            c.e.WriteU32(cs + 32, static_cast<uint32_t>(w.h));
            c.e.WriteU32(cs + 36, static_cast<uint32_t>(w.w));
            c.e.WriteU32(cs + 40, static_cast<uint32_t>(w.y));
            c.e.WriteU32(cs + 44, static_cast<uint32_t>(w.x));
            c.e.WriteU32(cs + 48, static_cast<uint32_t>(A(c, 3)));
            c.e.WriteU64(cs + 56, name_va);
            c.e.WriteU64(cs + 64, A(c, 1));
            c.e.WriteU32(cs + 72, w.ex_style);
        }
        bool ok = Send(c, hwnd, WM_NCCREATE, 0, cs) != 0;
        if (ok && !c.failed) ok = static_cast<int64_t>(Send(c, hwnd, WM_CREATE, 0, cs)) != -1;
        if (cs) c.e.HeapFree(cs);
        if (c.failed) return false;
        if (!ok || !c.wm().Exists(hwnd)) {
            if (c.wm().Exists(hwnd)) DestroyWindowImpl(c, hwnd);
            Ret(c.cpu, 0);
            return true;
        }
        // WM_SIZE + WM_MOVE, then the WS_VISIBLE show.
        Window snap;
        if (c.wm().Snapshot(hwnd, &snap)) {
            {
                std::lock_guard<std::mutex> lock(c.wm().Mutex());
                if (Window* p = c.wm().FindLocked(hwnd)) p->size_sent = true;
            }
            Send(c, hwnd, WM_SIZE, 0, WindowManager::SizeLParam(snap.ClientW(), snap.ClientH()));
            int32_t ox, oy;
            snap.ClientOrigin(&ox, &oy);
            Send(c, hwnd, WM_MOVE, 0, WindowManager::SizeLParam(ox, oy));
        }
        if (want_visible && c.wm().Exists(hwnd)) ShowImpl(c, hwnd, 5); // SW_SHOW
        Ret(c.cpu, c.wm().Exists(hwnd) ? hwnd : 0);
        return true;
    });
    reg("DestroyWindow", [A](Ctx& c) {
        Ret(c.cpu, DestroyWindowImpl(c, A(c, 0)) ? 1 : 0);
        return true;
    });
    reg("DefWindowProcW", [A](Ctx& c) {
        Ret(c.cpu, DefProc(c, A(c, 0), static_cast<uint32_t>(A(c, 1)), A(c, 2), A(c, 3)));
        return true;
    });
    reg("ShowWindow", [A](Ctx& c) {
        if (!c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        Ret(c.cpu, ShowImpl(c, A(c, 0), static_cast<uint32_t>(A(c, 1))) ? 1 : 0);
        return true;
    });
    reg("UpdateWindow", [A](Ctx& c) {
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        if (w.visible && w.invalid) Send(c, w.hwnd, WM_PAINT, 0, 0);
        Ret(c.cpu, 1);
        return true;
    });
    reg("InvalidateRect", [A](Ctx& c) {
        if (A(c, 0) && !c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        c.wm().Invalidate(A(c, 0));
        Ret(c.cpu, 1);
        return true;
    });
    // HDC BeginPaint(HWND, LPPAINTSTRUCT): validates the window; rcPaint = the client area.
    reg("BeginPaint", [A](Ctx& c) {
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { Ret(c.cpu, 0); return true; }
        c.wm().Validate(w.hwnd);
        const uint64_t hdc = kHdcBase | (w.hwnd & 0xFFFFFF);
        if (const uint64_t ps = A(c, 1)) {
            uint8_t b[72] = {};
            std::memcpy(b, &hdc, 8);
            const uint32_t erase = 1;
            std::memcpy(b + 8, &erase, 4);
            const int32_t rc[4] = {0, 0, w.ClientW(), w.ClientH()};
            std::memcpy(b + 12, rc, 16);
            c.e.WriteMem(ps, b, sizeof(b));
        }
        Ret(c.cpu, hdc);
        return true;
    });
    reg("EndPaint", [](Ctx& c) { Ret(c.cpu, 1); return true; });
    // HDC GetDC(HWND): a DC handle per window (GDI drawing is not modelled; D3D presents).
    reg("GetDC", [A](Ctx& c) {
        if (A(c, 0) && !c.wm().Exists(A(c, 0))) { Ret(c.cpu, 0); return true; }
        Ret(c.cpu, kHdcBase | (A(c, 0) & 0xFFFFFF) | (A(c, 0) ? 0 : 1));
        return true;
    });
    reg("ReleaseDC", [](Ctx& c) { Ret(c.cpu, 1); return true; });
    // BOOL MoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint)
    reg("MoveWindow", [A](Ctx& c) {
        if (!c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        MoveImpl(c, A(c, 0), true, static_cast<int32_t>(A(c, 1)), static_cast<int32_t>(A(c, 2)), true,
                 static_cast<int32_t>(A(c, 3)), static_cast<int32_t>(A(c, 4)), A(c, 5) != 0);
        Ret(c.cpu, 1);
        return true;
    });
    // BOOL SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags)
    reg("SetWindowPos", [A](Ctx& c) {
        const uint64_t h = A(c, 0);
        if (!c.wm().Exists(h)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        const auto flags = static_cast<uint32_t>(A(c, 6));
        if (!(flags & SWP_NOZORDER)) c.wm().BringToTop(h);
        MoveImpl(c, h, !(flags & SWP_NOMOVE), static_cast<int32_t>(A(c, 2)), static_cast<int32_t>(A(c, 3)), !(flags & SWP_NOSIZE),
                 static_cast<int32_t>(A(c, 4)), static_cast<int32_t>(A(c, 5)), false);
        if (flags & SWP_SHOWWINDOW) ShowImpl(c, h, (flags & SWP_NOACTIVATE) ? 8 : 5);
        else if (flags & SWP_HIDEWINDOW) ShowImpl(c, h, 0);
        else if (!(flags & SWP_NOACTIVATE) && !(flags & SWP_NOZORDER)) c.wm().SetActive(h);
        Ret(c.cpu, 1);
        return true;
    });

    // LONG_PTR GetWindowLongPtrW / SetWindowLongPtrW, LONG GetWindowLongW / SetWindowLongW
    auto window_long = [A](bool set, bool ptr) {
        return [A, set, ptr](Ctx& c) {
            const uint64_t h = A(c, 0);
            const int32_t idx = Index(A(c, 1));
            const uint64_t v = ptr ? A(c, 2) : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(A(c, 2))));
            uint64_t prev = 0;
            bool ok = true, style_changed = false;
            Window snap;
            {
                std::lock_guard<std::mutex> lock(c.wm().Mutex());
                Window* w = c.wm().FindLocked(h);
                if (!w && (h == X64Windowing::kShellHwnd || h == X64Windowing::kDesktopHwnd)) {
                    // A window of the shell process: its style is readable, the rest is not (another process) and nothing
                    // can be changed (ERROR_ACCESS_DENIED). Progman and the desktop are WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS |
                    // WS_CLIPCHILDREN with no extended style, id, user data or owner.
                    if (set || idx == GWLP_WNDPROC) { SetLastError(c.cpu, c.e, kErrorAccessDenied); Ret(c.cpu, 0); return true; }
                    if (idx != GWL_STYLE && idx != GWL_EXSTYLE && idx != GWLP_ID && idx != GWLP_USERDATA && idx != GWLP_HINSTANCE &&
                        idx != GWLP_HWNDPARENT) {
                        SetLastError(c.cpu, c.e, kErrorInvalidIndex);
                        Ret(c.cpu, 0);
                        return true;
                    }
                    SetLastError(c.cpu, c.e, 0);
                    Ret(c.cpu, idx == GWL_STYLE ? 0x96000000ull : 0);
                    return true;
                }
                if (!w) {
                    SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
                    Ret(c.cpu, 0);
                    return true;
                }
                switch (idx) {
                    case GWLP_WNDPROC: prev = w->wndproc; if (set) w->wndproc = v; break;
                    case GWLP_HINSTANCE: prev = w->hinstance; if (set) w->hinstance = v; break;
                    case GWLP_HWNDPARENT: prev = w->parent ? w->parent : w->owner; if (set) w->owner = v; break;
                    case GWLP_ID: prev = w->id; if (set) w->id = v; break;
                    case GWL_STYLE:
                        prev = w->style;
                        if (set) { w->style = static_cast<uint32_t>(v); w->visible = (w->style & WS_VISIBLE) != 0; style_changed = true; }
                        break;
                    case GWL_EXSTYLE: prev = w->ex_style; if (set) { w->ex_style = static_cast<uint32_t>(v); style_changed = true; } break;
                    case GWLP_USERDATA: prev = w->userdata; if (set) w->userdata = v; break;
                    default: {
                        const size_t n = ptr ? 8 : 4;
                        if (idx < 0 || static_cast<size_t>(idx) + n > w->extra.size()) { ok = false; break; }
                        std::memcpy(&prev, w->extra.data() + idx, n);
                        if (set) std::memcpy(w->extra.data() + idx, &v, n);
                    }
                }
                snap = *w;
            }
            if (!ok) {
                SetLastError(c.cpu, c.e, kErrorInvalidIndex);
                Ret(c.cpu, 0);
                return true;
            }
            if (style_changed) {
                const HostWindowHooks hooks = c.wm().Hooks();
                if (hooks.set_style && snap.layer) hooks.set_style(h, snap.style, snap.ex_style);
            }
            SetLastError(c.cpu, c.e, 0); // a previous value of 0 is told apart from failure this way
            Ret(c.cpu, ptr ? prev : (prev & 0xFFFFFFFFull));
            return true;
        };
    };
    reg("GetWindowLongPtrW", window_long(false, true));
    reg("SetWindowLongPtrW", window_long(true, true));
    reg("GetWindowLongW", window_long(false, false));
    reg("SetWindowLongW", window_long(true, false));
    // The ANSI entries differ only in how messages are translated for the window procedure; the stored values are the same.
    reg("GetWindowLongPtrA", window_long(false, true));
    reg("SetWindowLongPtrA", window_long(true, true));
    reg("GetWindowLongA", window_long(false, false));
    reg("SetWindowLongA", window_long(true, false));

    // BOOL GetWindowPlacement(HWND, WINDOWPLACEMENT*): length, flags, showCmd, ptMinPosition,
    // ptMaxPosition, rcNormalPosition (screen = workspace here: no taskbar).
    reg("GetWindowPlacement", [A](Ctx& c) {
        Window w;
        const uint64_t p = A(c, 1);
        if (!c.wm().Snapshot(A(c, 0), &w) || !p) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        const int32_t v[11] = {44, 0, 1 /*SW_SHOWNORMAL*/, -1, -1, -1, -1, w.x, w.y, w.x + w.w, w.y + w.h};
        c.e.WriteMem(p, v, sizeof(v));
        Ret(c.cpu, 1);
        return true;
    });
    reg("SetWindowPlacement", [A](Ctx& c) {
        int32_t v[11] = {};
        const uint64_t h = A(c, 0);
        if (!c.wm().Exists(h) || !A(c, 1) || !c.e.ReadMem(A(c, 1), v, sizeof(v))) {
            SetLastError(c.cpu, c.e, kErrorInvalidParameter);
            Ret(c.cpu, 0);
            return true;
        }
        MoveImpl(c, h, true, v[7], v[8], true, v[9] - v[7], v[10] - v[8], false);
        ShowImpl(c, h, static_cast<uint32_t>(v[2]));
        Ret(c.cpu, 1);
        return true;
    });
    // int GetWindowTextW(hWnd, lpString, nMaxCount) / BOOL SetWindowTextW(hWnd, lpString): through
    // WM_GETTEXT / WM_SETTEXT, as for a window of this process.
    reg("GetWindowTextW", [A](Ctx& c) {
        std::u16string fixed;
        if (FixedWindowText(A(c, 0), &fixed)) { // a window of the shell process: its title is read directly
            const auto max = static_cast<int32_t>(A(c, 2));
            Ret(c.cpu, max > 0 ? WriteW(c.e, A(c, 1), fixed, static_cast<uint64_t>(max)) : 0);
            return true;
        }
        if (!c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        const auto max = static_cast<int32_t>(A(c, 2));
        Ret(c.cpu, max > 0 ? Send(c, A(c, 0), WM_GETTEXT, static_cast<uint64_t>(max), A(c, 1)) : 0);
        return true;
    });
    reg("SetWindowTextW", [A](Ctx& c) {
        if (!c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        Send(c, A(c, 0), WM_SETTEXT, 0, A(c, 1));
        Ret(c.cpu, 1);
        return true;
    });
    reg("IsWindow", [A](Ctx& c) { Ret(c.cpu, c.wm().Exists(A(c, 0)) ? 1 : 0); return true; });
    reg("IsWindowUnicode", [A](Ctx& c) {
        Window w;
        Ret(c.cpu, c.wm().Snapshot(A(c, 0), &w) && w.unicode ? 1 : 0);
        return true;
    });
    reg("IsChild", [A](Ctx& c) {
        uint64_t h = A(c, 1);
        for (int i = 0; i < 64 && h; ++i) {
            Window w;
            if (!c.wm().Snapshot(h, &w) || !(w.style & WS_CHILD)) break;
            if (w.parent == A(c, 0)) { Ret(c.cpu, 1); return true; }
            h = w.parent;
        }
        Ret(c.cpu, 0);
        return true;
    });
    // ---- window queries (AoMRT_s.exe's anti-tamper thread 0x1020 resolves GetShellWindow, GetWindowThreadProcessId,
    // IsWindowVisible, GetParent... by name hash from the user32 export table) ----
    // HWND GetShellWindow(): the desktop shell's window (Progman); a fixed handle of the shell process.
    reg("GetShellWindow", [](Ctx& c) { Ret(c.cpu, X64Windowing::kShellHwnd); return true; });
    // DWORD GetWindowThreadProcessId(HWND, LPDWORD pid): the creating thread (and process) of the window. The desktop and the
    // shell window belong to the shell process (explorer), not to the guest. An invalid handle returns 0 and leaves *pid alone.
    reg("GetWindowThreadProcessId", [A](Ctx& c) {
        const uint64_t hwnd = A(c, 0);
        uint32_t tid = 0, pid = 0;
        if (hwnd == X64Windowing::kShellHwnd || hwnd == X64Windowing::kDesktopHwnd) {
            tid = X64Windowing::kShellThreadId;
            pid = X64Windowing::kShellProcessId;
        } else {
            Window w;
            if (!c.wm().Snapshot(hwnd, &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
            tid = w.owner_tid ? w.owner_tid : X64HybridExecutor::kGuestThreadId;
            pid = X64HybridExecutor::kGuestProcessId;
        }
        if (A(c, 1)) c.e.WriteU32(A(c, 1), pid);
        Ret(c.cpu, tid);
        return true;
    });
    // BOOL IsWindowVisible(HWND): WS_VISIBLE on the window and on every ancestor (the desktop and the shell window are visible).
    reg("IsWindowVisible", [A](Ctx& c) {
        uint64_t h = A(c, 0);
        if (h == X64Windowing::kShellHwnd || h == X64Windowing::kDesktopHwnd) { Ret(c.cpu, 1); return true; }
        bool vis = false;
        for (int i = 0; i < 64 && h; ++i) {
            Window w;
            if (!c.wm().Snapshot(h, &w)) { vis = false; break; }
            vis = w.visible;
            if (!vis || !(w.style & WS_CHILD)) break;
            h = w.parent;
        }
        Ret(c.cpu, vis ? 1 : 0);
        return true;
    });
    // BOOL IsWindowEnabled(HWND) / IsZoomed(HWND)
    reg("IsWindowEnabled", [A](Ctx& c) {
        Window w;
        Ret(c.cpu, c.wm().Snapshot(A(c, 0), &w) && w.enabled ? 1 : 0);
        return true;
    });
    reg("IsZoomed", [A](Ctx& c) { // ShowWindow does not track maximize here, so WS_MAXIMIZE (SetWindowLong) counts too
        Window w;
        Ret(c.cpu, c.wm().Snapshot(A(c, 0), &w) && (w.state == SIZE_MAXIMIZED || (w.style & WS_MAXIMIZE)) ? 1 : 0);
        return true;
    });
    // HWND GetParent(HWND): the parent of a child window, the owner of a popup; NULL for any other top-level window.
    reg("GetParent", [A](Ctx& c) {
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) {
            if (A(c, 0) == X64Windowing::kShellHwnd || A(c, 0) == X64Windowing::kDesktopHwnd) { Ret(c.cpu, 0); return true; }
            SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
            Ret(c.cpu, 0);
            return true;
        }
        Ret(c.cpu, (w.style & WS_CHILD) ? w.parent : (w.style & WS_POPUP) ? w.owner : 0);
        return true;
    });
    // HWND GetAncestor(HWND, UINT): GA_PARENT (1, the desktop for a top-level window), GA_ROOT (2), GA_ROOTOWNER (3).
    reg("GetAncestor", [A](Ctx& c) {
        Window w;
        const uint32_t flag = static_cast<uint32_t>(A(c, 1));
        if (!c.wm().Snapshot(A(c, 0), &w) || flag < 1 || flag > 3) { Ret(c.cpu, 0); return true; }
        uint64_t h = A(c, 0);
        if (flag == 1) { Ret(c.cpu, (w.style & WS_CHILD) ? w.parent : X64Windowing::kDesktopHwnd); return true; }
        for (int i = 0; i < 64; ++i) { // GA_ROOT follows child parents; GA_ROOTOWNER follows owners too
            Window cur;
            if (!c.wm().Snapshot(h, &cur)) break;
            const uint64_t up = (cur.style & WS_CHILD) ? cur.parent : flag == 3 ? cur.owner : 0;
            if (!up || !c.wm().Exists(up)) break;
            h = up;
        }
        Ret(c.cpu, h);
        return true;
    });
    // HWND GetWindow(HWND, UINT): GW_HWNDFIRST 0, GW_HWNDLAST 1, GW_HWNDNEXT 2, GW_HWNDPREV 3, GW_OWNER 4, GW_CHILD 5.
    // Siblings in creation order (the window model keeps no separate z-order for them).
    reg("GetWindow", [A](Ctx& c) {
        Window w;
        const uint32_t cmd = static_cast<uint32_t>(A(c, 1));
        if (!c.wm().Snapshot(A(c, 0), &w) || cmd > 5) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        if (cmd == 4) { Ret(c.cpu, w.owner); return true; }
        if (cmd == 5) {
            const auto kids = c.wm().Children(A(c, 0));
            Ret(c.cpu, kids.empty() ? 0 : kids.front());
            return true;
        }
        const std::vector<uint64_t> sib = (w.style & WS_CHILD) ? c.wm().Children(w.parent) : c.wm().TopLevelWindows();
        const auto it = std::find(sib.begin(), sib.end(), A(c, 0));
        uint64_t r = 0;
        if (it != sib.end()) {
            if (cmd == 0) r = sib.front();
            else if (cmd == 1) r = sib.back();
            else if (cmd == 2) r = std::next(it) == sib.end() ? 0 : *std::next(it);
            else r = it == sib.begin() ? 0 : *std::prev(it);
        }
        Ret(c.cpu, r);
        return true;
    });
    // HWND GetTopWindow(HWND): the first child of the window (GetWindow GW_CHILD), or with NULL the first top-level
    // window. A window without children returns NULL; an invalid handle also sets ERROR_INVALID_WINDOW_HANDLE.
    reg("GetTopWindow", [A](Ctx& c) {
        if (A(c, 0) == 0) {
            const auto tops = c.wm().TopLevelWindows();
            Ret(c.cpu, tops.empty() ? 0 : tops.front());
            return true;
        }
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        const auto kids = c.wm().Children(A(c, 0));
        Ret(c.cpu, kids.empty() ? 0 : kids.front());
        return true;
    });
    // ---- window enumeration and class names (AoMRT_s.exe's anti-tamper thread 0x1028 resolves EnumWindows by the FNV-1a hash
    // 0xd2be6263b1398dbd from the user32 export table and tail-jumps to it: a miss is rip 0) ----
    // int GetClassNameW/A(HWND, LPWSTR/LPSTR, int nMaxCount): the registered class name (the desktop is "#32769", the
    // shell window "Progman"), truncated to nMaxCount - 1 characters plus NUL; returns the characters copied. An invalid
    // handle leaves ERROR_INVALID_WINDOW_HANDLE and returns 0.
    auto class_name = [A](bool wide) {
        return [A, wide](Ctx& c) {
            std::string name;
            if (!WindowClassName(c, A(c, 0), &name)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
            const auto max = static_cast<int32_t>(A(c, 2));
            if (max <= 0 || !A(c, 1)) { Ret(c.cpu, 0); return true; }
            if (wide) {
                Ret(c.cpu, WriteW(c.e, A(c, 1), Utf8ToUtf16(name), static_cast<uint64_t>(max)));
            } else {
                if (name.size() > static_cast<size_t>(max - 1)) name.resize(static_cast<size_t>(max - 1));
                c.e.WriteMem(A(c, 1), name.c_str(), name.size() + 1);
                Ret(c.cpu, name.size());
            }
            return true;
        };
    };
    reg("GetClassNameW", class_name(true));
    reg("GetClassNameA", class_name(false));
    // BOOL EnumWindows(WNDENUMPROC, LPARAM): every top-level window, topmost first (the guest's windows, then the shell's
    // Progman at the bottom), as BOOL CALLBACK(HWND, LPARAM) until one returns FALSE (the result is then FALSE too). The
    // list is a snapshot; a window destroyed by an earlier callback is skipped. NULL callback: ERROR_INVALID_PARAMETER.
    reg("EnumWindows", [A](Ctx& c) {
        if (!A(c, 0)) { SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true; }
        Ret(c.cpu, EnumWindowList(c, TopLevelZOrder(c), A(c, 0), A(c, 1), false) ? 1 : 0);
        return true;
    });
    // BOOL EnumChildWindows(HWND parent, WNDENUMPROC, LPARAM): the children of `parent` and, depth first, their own
    // children (topmost sibling first). A NULL or desktop parent is EnumWindows. The result is FALSE when a callback
    // stopped it and also when there was nothing to enumerate (ERROR_SUCCESS then).
    reg("EnumChildWindows", [A](Ctx& c) {
        const uint64_t parent = A(c, 0);
        if (!A(c, 1)) { SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true; }
        if (!parent || parent == X64Windowing::kDesktopHwnd) {
            Ret(c.cpu, EnumWindowList(c, TopLevelZOrder(c), A(c, 1), A(c, 2), false) ? 1 : 0);
            return true;
        }
        if (parent != X64Windowing::kShellHwnd && !c.wm().Exists(parent)) {
            SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
            Ret(c.cpu, 0);
            return true;
        }
        Ret(c.cpu, EnumWindowList(c, ChildrenZOrder(c, parent), A(c, 1), A(c, 2), true) ? 1 : 0);
        return true;
    });
    // BOOL EnumThreadWindows(DWORD tid, WNDENUMPROC, LPARAM): the non-child windows created by that thread (the shell's
    // thread owns Progman). FALSE when a callback stopped it and when the thread owns none; tid 0 is
    // ERROR_INVALID_THREAD_ID.
    reg("EnumThreadWindows", [A](Ctx& c) {
        const auto tid = static_cast<uint32_t>(A(c, 0));
        if (!A(c, 1)) { SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true; }
        if (tid == 0) { SetLastError(c.cpu, c.e, kErrorInvalidThreadId); Ret(c.cpu, 0); return true; }
        std::vector<uint64_t> mine;
        for (uint64_t h : TopLevelZOrder(c)) {
            uint32_t owner = X64Windowing::kShellThreadId;
            if (h != X64Windowing::kShellHwnd) {
                Window w;
                if (!c.wm().Snapshot(h, &w)) continue;
                owner = w.owner_tid ? w.owner_tid : X64HybridExecutor::kGuestThreadId;
            }
            if (owner == tid) mine.push_back(h);
        }
        Ret(c.cpu, EnumWindowList(c, mine, A(c, 1), A(c, 2), false) ? 1 : 0);
        return true;
    });
    // int GetWindowTextLengthW/A(HWND) and int GetWindowTextA(HWND, LPSTR, int): through the title of the window model
    // (A: the title as UTF-8 bytes, always NUL-terminated within nMaxCount).
    reg("GetWindowTextLengthW", [A](Ctx& c) {
        std::u16string fixed;
        if (FixedWindowText(A(c, 0), &fixed)) { Ret(c.cpu, fixed.size()); return true; }
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        Ret(c.cpu, w.title.size());
        return true;
    });
    reg("GetWindowTextLengthA", [A](Ctx& c) {
        std::u16string fixed;
        if (FixedWindowText(A(c, 0), &fixed)) { Ret(c.cpu, Utf16ToUtf8(fixed).size()); return true; }
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        Ret(c.cpu, Utf16ToUtf8(w.title).size());
        return true;
    });
    reg("GetWindowTextA", [A](Ctx& c) {
        Window w;
        const auto max = static_cast<int32_t>(A(c, 2));
        const bool fixed = FixedWindowText(A(c, 0), &w.title);
        if (!fixed && !c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        if (max <= 0 || !A(c, 1)) { Ret(c.cpu, 0); return true; }
        std::string t = Utf16ToUtf8(w.title);
        if (t.size() > static_cast<size_t>(max - 1)) t.resize(static_cast<size_t>(max - 1));
        c.e.WriteMem(A(c, 1), t.c_str(), t.size() + 1);
        Ret(c.cpu, t.size());
        return true;
    });
    // LRESULT CallWindowProcW/A(WNDPROC prev, HWND, UINT, WPARAM, LPARAM): runs the previous window procedure (a guest
    // function) on the message; a NULL procedure does nothing and returns 0.
    auto call_window_proc = [A](Ctx& c) {
        if (!A(c, 0)) { Ret(c.cpu, 0); return true; }
        Ret(c.cpu, CallProc(c, A(c, 0), A(c, 1), static_cast<uint32_t>(A(c, 2)), A(c, 3), A(c, 4)));
        return true;
    };
    reg("CallWindowProcW", call_window_proc);
    reg("CallWindowProcA", call_window_proc);
    // BOOL EnableWindow(hWnd, bEnable): nonzero when the window was disabled before.
    reg("EnableWindow", [A](Ctx& c) {
        bool was_disabled = false, changed = false;
        const bool en = A(c, 1) != 0;
        {
            std::lock_guard<std::mutex> lock(c.wm().Mutex());
            Window* w = c.wm().FindLocked(A(c, 0));
            if (!w) { Ret(c.cpu, 0); return true; }
            was_disabled = !w->enabled;
            changed = w->enabled != en;
            w->enabled = en;
            if (en) w->style &= ~WS_DISABLED; else w->style |= WS_DISABLED;
        }
        if (changed) Send(c, A(c, 0), WM_ENABLE, en ? 1 : 0, 0);
        Ret(c.cpu, was_disabled ? 1 : 0);
        return true;
    });
    reg("BringWindowToTop", [A](Ctx& c) {
        if (!c.wm().Exists(A(c, 0))) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        c.wm().BringToTop(A(c, 0));
        c.wm().SetActive(A(c, 0));
        Ret(c.cpu, 1);
        return true;
    });
    // HWND FindWindowW(lpClassName, lpWindowName): top-level windows of this process.
    reg("FindWindowW", [A](Ctx& c) {
        std::string key;
        if (A(c, 0)) {
            bool is_atom = false;
            const std::string n = ClassArg(c.e, A(c, 0), &is_atom);
            key = WindowManager::ClassKey(n, is_atom);
        }
        std::u16string title;
        if (A(c, 1)) title = ReadW(c.e, A(c, 1), 4096);
        const uint64_t h = c.wm().FindWindowByName(key, A(c, 1) ? &title : nullptr);
        if (!h) SetLastError(c.cpu, c.e, 2); // ERROR_FILE_NOT_FOUND, as FindWindow leaves it
        Ret(c.cpu, h);
        return true;
    });
    // BOOL FlashWindowEx(PFLASHWINFO): the Dock is not bounced; returns "was not active" (0).
    reg("FlashWindowEx", [](Ctx& c) { Ret(c.cpu, 0); return true; });
    reg("GetLastActivePopup", [A](Ctx& c) { Ret(c.cpu, c.wm().Exists(A(c, 0)) ? A(c, 0) : 0); return true; });
    reg("GetMenu", [](Ctx& c) { Ret(c.cpu, 0); return true; }); // no window has a menu bar
    reg("DestroyMenu", [](Ctx& c) {
        SetLastError(c.cpu, c.e, kErrorInvalidMenuHandle); // no menus are ever created
        Ret(c.cpu, 0);
        return true;
    });
    reg("GetScrollPos", [](Ctx& c) {
        SetLastError(c.cpu, c.e, kErrorNoScrollbars);
        Ret(c.cpu, 0);
        return true;
    });
    // BOOL SetLayeredWindowAttributes(hwnd, crKey, bAlpha, dwFlags): needs WS_EX_LAYERED.
    reg("SetLayeredWindowAttributes", [A](Ctx& c) {
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w) || !(w.ex_style & WS_EX_LAYERED)) {
            SetLastError(c.cpu, c.e, kErrorInvalidParameter);
            Ret(c.cpu, 0);
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            c.s.layered[w.hwnd] = {static_cast<uint32_t>(A(c, 1)), static_cast<uint32_t>(A(c, 2) & 0xFF), static_cast<uint32_t>(A(c, 3))};
        }
        Ret(c.cpu, 1);
        return true;
    });
    // BOOL GetLayeredWindowAttributes(HWND, COLORREF* crKey, BYTE* bAlpha, DWORD* dwFlags): what SetLayeredWindowAttributes
    // stored. FALSE with ERROR_INVALID_PARAMETER when the window is not layered or nothing was set (also the shell's windows).
    reg("GetLayeredWindowAttributes", [A](Ctx& c) {
        Window w;
        const bool fixed = A(c, 0) == X64Windowing::kShellHwnd || A(c, 0) == X64Windowing::kDesktopHwnd;
        if (!fixed && !c.wm().Snapshot(A(c, 0), &w)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        State::LayeredAttrs a;
        bool have = false;
        if (!fixed && (w.ex_style & WS_EX_LAYERED)) {
            std::lock_guard<std::mutex> lock(c.s.mu);
            const auto it = c.s.layered.find(w.hwnd);
            if (it != c.s.layered.end()) { a = it->second; have = true; }
        }
        if (!have) { SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true; }
        if (A(c, 1)) c.e.WriteU32(A(c, 1), a.key);
        if (A(c, 2)) c.e.WriteMem(A(c, 2), &a.alpha, 1);
        if (A(c, 3)) c.e.WriteU32(A(c, 3), a.flags);
        Ret(c.cpu, 1);
        return true;
    });
    // HWND WindowFromPoint(POINT): the POINT arrives by value in RCX (x low, y high).
    reg("WindowFromPoint", [A](Ctx& c) {
        const uint64_t p = A(c, 0);
        Ret(c.cpu, c.wm().WindowFromPoint(static_cast<int32_t>(p & 0xFFFFFFFF), static_cast<int32_t>(p >> 32)));
        return true;
    });

    // ---- activation, focus, capture ----
    reg("GetActiveWindow", [](Ctx& c) { Ret(c.cpu, c.wm().ActiveWindow()); return true; });
    reg("GetForegroundWindow", [](Ctx& c) { Ret(c.cpu, c.wm().ActiveWindow()); return true; });
    reg("SetForegroundWindow", [A](Ctx& c) {
        Window w;
        if (!c.wm().Snapshot(A(c, 0), &w)) { Ret(c.cpu, 0); return true; }
        c.wm().SetActive(w.hwnd);
        const HostWindowHooks hooks = c.wm().Hooks();
        if (hooks.activate && w.layer) hooks.activate(w.hwnd);
        Ret(c.cpu, 1);
        return true;
    });
    reg("GetFocus", [](Ctx& c) { Ret(c.cpu, c.wm().FocusWindow()); return true; });
    // HWND SetFocus(hWnd): WM_KILLFOCUS to the old window, WM_SETFOCUS to the new one.
    reg("SetFocus", [A](Ctx& c) {
        const uint64_t h = A(c, 0);
        if (h && !c.wm().Exists(h)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        const uint64_t prev = c.wm().SetFocus(h);
        if (prev != h) {
            if (prev) Send(c, prev, WM_KILLFOCUS, h, 0);
            if (h) Send(c, h, WM_SETFOCUS, prev, 0);
        }
        Ret(c.cpu, prev);
        return true;
    });
    reg("GetCapture", [](Ctx& c) { Ret(c.cpu, c.wm().Capture()); return true; });
    reg("SetCapture", [A](Ctx& c) {
        const uint64_t prev = c.wm().SetCapture(A(c, 0));
        if (prev && prev != A(c, 0)) Send(c, prev, WM_CAPTURECHANGED, 0, A(c, 0));
        Ret(c.cpu, prev);
        return true;
    });
    reg("ReleaseCapture", [](Ctx& c) {
        const uint64_t prev = c.wm().ReleaseCapture();
        if (prev) Send(c, prev, WM_CAPTURECHANGED, 0, 0);
        Ret(c.cpu, 1);
        return true;
    });

    // ---- message loop ----
    // BOOL PeekMessageW(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg)
    reg("PeekMessageW", [A](Ctx& c) {
        ProcessSent(c);
        if (c.failed) return false;
        Message m;
        const bool remove = (A(c, 4) & PM_REMOVE) != 0;
        if (!Next(c, FilterArg(A(c, 1)), static_cast<uint32_t>(A(c, 2)), static_cast<uint32_t>(A(c, 3)), remove, m)) {
            Ret(c.cpu, 0);
            return true;
        }
        if (remove) {
            SendCursorMessages(c, m);
            if (c.failed) return false;
            c.s.w->RunGetMessageHooks(c.e, c.tid, m);
        }
        WriteMsg(c.e, A(c, 0), m, static_cast<uint32_t>(c.e.VirtualMicros() / 1000));
        Ret(c.cpu, 1);
        return true;
    });
    // BOOL GetMessageW(lpMsg, hWnd, min, max): 0 for WM_QUIT, -1 for an invalid window. With
    // nothing queued: a due timer advances the guest clock (as a timed-out wait does); a host
    // window or concurrent threads can still post, so the thread waits for them; otherwise the
    // thread would wait forever and the run stops saying so.
    reg("GetMessageW", [A](Ctx& c) {
        const uint64_t filter = FilterArg(A(c, 1));
        if (filter && filter != ~0ull && !c.wm().Exists(filter)) {
            SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
            Ret(c.cpu, ~0ull);
            return true;
        }
        for (;;) {
            ProcessSent(c);
            if (c.failed) return false;
            Message m;
            if (Next(c, filter, static_cast<uint32_t>(A(c, 2)), static_cast<uint32_t>(A(c, 3)), true, m)) {
                SendCursorMessages(c, m);
                if (c.failed) return false;
                c.s.w->RunGetMessageHooks(c.e, c.tid, m);
                WriteMsg(c.e, A(c, 0), m, static_cast<uint32_t>(c.e.VirtualMicros() / 1000));
                Ret(c.cpu, m.message == WM_QUIT ? 0 : 1);
                return true;
            }
            const uint64_t due = c.wm().NextTimerDue(c.tid);
            if (due != UINT64_MAX) {
                // kDeterministic jumps to the timer; kWallSync sleeps on the host instead of spinning.
                if (due > c.e.VirtualMicros()) c.e.IdleUntil(due);
                continue;
            }
            if (c.e.StopRequested()) { // the host wants the run over: do not wait for messages that never come
                c.e.StopRun(X64StopReason::HostStop, "GetMessageW: stop requested by the host");
                Ret(c.cpu, 0);
                return true;
            }
            if (c.wm().Hooks().create || c.s.w->ThreadsRunConcurrently()) {
                if (c.e.ThreadMode() == X64ThreadMode::Concurrent) c.e.RunMaybeSlow([&] { c.wm().WaitForWork(c.tid, 50); }, "GetMessageW");
                else c.wm().WaitForWork(c.tid, 50);
                continue;
            }
            c.e.StopRun(X64StopReason::ShimFailed,
                        "GetMessageW: empty queue with no host, no timers and no other threads (would wait forever)");
            Ret(c.cpu, 0);
            return true;
        }
    });
    // LRESULT DispatchMessageW(const MSG*): the window procedure, or a WM_TIMER callback.
    reg("DispatchMessageW", [A](Ctx& c) {
        const uint64_t p = A(c, 0);
        uint64_t hwnd = 0, wp = 0, lp = 0;
        uint32_t msg = 0, time = 0;
        if (!p || !c.e.ReadU64(p, hwnd) || !c.e.ReadU32(p + 8, msg) || !c.e.ReadU64(p + 16, wp) || !c.e.ReadU64(p + 24, lp)) {
            Ret(c.cpu, 0);
            return true;
        }
        c.e.ReadU32(p + 32, time);
        if (msg == WM_TIMER && lp) {
            const uint64_t r = c.e.CallGuest(lp, {hwnd, WM_TIMER, wp, time});
            if (c.e.GuestCallFailed()) return false;
            Ret(c.cpu, r);
            return true;
        }
        Window w;
        if (!hwnd || !c.wm().Snapshot(hwnd, &w)) { Ret(c.cpu, 0); return true; }
        Ret(c.cpu, CallProc(c, w.wndproc, hwnd, msg, wp, lp));
        return true;
    });
    // BOOL TranslateMessage(const MSG*): the host already posts WM_CHAR from the text the OS
    // composed (macky/win32_keyboard.hpp), so nothing is posted here; nonzero for key messages.
    reg("TranslateMessage", [A](Ctx& c) {
        uint32_t msg = 0;
        Ret(c.cpu, A(c, 0) && c.e.ReadU32(A(c, 0) + 8, msg) && msg >= WM_KEYDOWN && msg <= WM_SYSKEYUP ? 1 : 0);
        return true;
    });
    auto post = [A](Ctx& c) {
        Message m;
        m.hwnd = A(c, 0);
        m.message = static_cast<uint32_t>(A(c, 1));
        m.wparam = A(c, 2);
        m.lparam = A(c, 3);
        m.time = static_cast<uint32_t>(c.e.VirtualMicros() / 1000);
        if (m.hwnd == 0xFFFF) { // HWND_BROADCAST: every top-level window
            for (uint64_t h : c.wm().TopLevelWindows()) { m.hwnd = h; c.wm().PostToWindow(c.tid, m); }
            Ret(c.cpu, 1);
            return true;
        }
        if (!c.wm().PostToWindow(c.tid, m)) { SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle); Ret(c.cpu, 0); return true; }
        Ret(c.cpu, 1);
        return true;
    };
    reg("PostMessageW", post);
    reg("PostMessageA", post);
    // BOOL PostThreadMessageW(idThread, Msg, wParam, lParam): fails for a thread without a queue
    // (a thread gets one with its first message call, e.g. PeekMessage).
    reg("PostThreadMessageW", [A](Ctx& c) {
        Message m;
        m.message = static_cast<uint32_t>(A(c, 1));
        m.wparam = A(c, 2);
        m.lparam = A(c, 3);
        m.time = static_cast<uint32_t>(c.e.VirtualMicros() / 1000);
        const bool ok = c.wm().PostToThread(static_cast<uint32_t>(A(c, 0)), m, false);
        if (!ok) SetLastError(c.cpu, c.e, kErrorInvalidThreadId);
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });
    reg("PostQuitMessage", [A](Ctx& c) {
        c.wm().PostQuit(c.tid, A(c, 0) & 0xFFFFFFFF);
        Ret(c.cpu, 0);
        return true;
    });
    auto send = [A](Ctx& c) {
        Ret(c.cpu, Send(c, A(c, 0), static_cast<uint32_t>(A(c, 1)), A(c, 2), A(c, 3)));
        return true;
    };
    reg("SendMessageW", send);
    reg("SendMessageA", send);

    // ---- dialog boxes from templates: not modelled, they fail as for a missing template ----
    auto pending = [](const char* what, uint64_t ret, uint32_t err) {
        return [what, ret, err](Ctx& c) {
            c.s.LogOnce(std::string("pending: ") + what);
            if (err) SetLastError(c.cpu, c.e, err);
            Ret(c.cpu, ret);
            return true;
        };
    };
    reg("DialogBoxParamW", pending("DialogBoxParamW (dialog templates)", ~0ull, kErrorResourceNameNotFound));
    // The pending line names the dialog (caption of the DLGTEMPLATE / DLGTEMPLATEEX) and the caller, so a run shows which
    // dialog the guest wanted.
    reg("DialogBoxIndirectParamW", [](Ctx& c) {
        const uint64_t t = c.e.Arg(1);
        std::u16string caption;
        uint16_t w0 = 0, w1 = 0;
        if (t && c.e.ReadMem(t, &w0, 2) && c.e.ReadMem(t + 2, &w1, 2)) {
            uint64_t p = (w0 == 1 && w1 == 0xFFFF) ? t + 26 : t + 18; // past the fixed header of DLGTEMPLATEEX / DLGTEMPLATE
            for (int field = 0; field < 2; ++field) {                  // menu, class: sz_Or_Ord
                uint16_t v = 0;
                c.e.ReadMem(p, &v, 2);
                if (v == 0xFFFF) { p += 4; continue; }
                while (c.e.ReadMem(p, &v, 2) && v) p += 2;
                p += 2;
            }
            for (uint16_t v = 0; caption.size() < 120 && c.e.ReadMem(p, &v, 2) && v; p += 2) caption.push_back(v);
        }
        uint64_t ret_addr = 0;
        c.e.ReadU64(c.cpu.gpr[X64CpuState::RSP], ret_addr);
        std::string cap8;
        for (char16_t ch : caption) cap8.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        char buf[64];
        std::snprintf(buf, sizeof(buf), "\" from 0x%llx", static_cast<unsigned long long>(ret_addr));
        c.s.LogOnce("pending: DialogBoxIndirectParamW (dialog templates) \"" + cap8 + buf);
        SetLastError(c.cpu, c.e, kErrorInvalidParameter);
        Ret(c.cpu, ~0ull);
        return true;
    });
    reg("EndDialog", pending("EndDialog", 0, kErrorInvalidWindowHandle));
    reg("GetDlgItem", pending("GetDlgItem", 0, kErrorControlIdNotFound));
    reg("SetDlgItemTextW", pending("SetDlgItemTextW", 0, kErrorControlIdNotFound));
    reg("SendDlgItemMessageW", pending("SendDlgItemMessageW", 0, kErrorControlIdNotFound));

    // ---- keyboard and mouse ----
    reg("GetAsyncKeyState", [A](Ctx& c) {
        Ret(c.cpu, static_cast<uint16_t>(c.s.w->input.AsyncKeyState(static_cast<uint32_t>(A(c, 0)) & 0xFF)));
        return true;
    });
    reg("GetKeyState", [A](Ctx& c) {
        Ret(c.cpu, static_cast<uint16_t>(c.wm().SyncKeyState(c.tid, static_cast<uint32_t>(A(c, 0)) & 0xFF)));
        return true;
    });
    auto map_vk = [A](Ctx& c) {
        Ret(c.cpu, win32kbd::MapVirtualKeyUs(static_cast<uint32_t>(A(c, 0)), static_cast<uint32_t>(A(c, 1))));
        return true;
    };
    reg("MapVirtualKeyW", map_vk);
    reg("MapVirtualKeyA", map_vk);
    // int GetKeyNameTextW(lParam, lpString, cchSize): bits 16-23 scancode, 24 extended.
    reg("GetKeyNameTextW", [A](Ctx& c) {
        const uint64_t lp = A(c, 0);
        const uint32_t dik = static_cast<uint32_t>((lp >> 16) & 0xFF) | (((lp >> 24) & 1) ? 0x80u : 0u);
        const std::string n = win32kbd::KeyNameUs(dik);
        const auto cch = static_cast<int32_t>(A(c, 2));
        Ret(c.cpu, cch > 0 ? WriteW(c.e, A(c, 1), Utf8ToUtf16(n), static_cast<uint64_t>(cch)) : 0);
        return true;
    });
    // US layout, the one win32_keyboard models (as x86's GetKeyboardLayout).
    reg("GetKeyboardLayout", [](Ctx& c) { Ret(c.cpu, 0x04090409u); return true; });
    reg("GetKeyboardLayoutList", [A](Ctx& c) {
        const auto n = static_cast<int32_t>(A(c, 0));
        if (n > 0 && A(c, 1)) c.e.WriteU64(A(c, 1), 0x04090409u);
        Ret(c.cpu, 1);
        return true;
    });
    // UINT SendInput(cInputs, pInputs, cbSize): keyboard and mouse input go through the same path
    // as the host's (HostInput), to the focus / active window.
    reg("SendInput", [A](Ctx& c) {
        const auto n = static_cast<uint32_t>(A(c, 0));
        const uint64_t p = A(c, 1);
        if (static_cast<uint32_t>(A(c, 2)) != 40 || !p) { SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true; }
        uint32_t done = 0;
        for (uint32_t i = 0; i < n && i < 4096; ++i) {
            uint8_t b[40] = {};
            if (!c.e.ReadMem(p + 40ull * i, b, 40)) break;
            uint32_t type = 0;
            std::memcpy(&type, b, 4);
            if (type == 1) { // INPUT_KEYBOARD: wVk, wScan, dwFlags
                uint16_t vk = 0, scan = 0;
                uint32_t flags = 0;
                std::memcpy(&vk, b + 8, 2);
                std::memcpy(&scan, b + 10, 2);
                std::memcpy(&flags, b + 12, 4);
                const bool up = flags & 2, ext = flags & 1;
                if (flags & 4) { // KEYEVENTF_UNICODE: the character itself
                    if (!up) c.s.w->input.Post(WM_CHAR, scan, 1);
                } else {
                    if (!vk) vk = static_cast<uint16_t>(win32kbd::MapVirtualKeyUs(scan, 1));
                    if (!scan) scan = static_cast<uint16_t>(win32kbd::MapVirtualKeyUs(vk, 0));
                    const bool was_down = c.s.w->input.AsyncKeyState(vk) < 0;
                    const bool alt = c.s.w->input.AsyncKeyState(win32kbd::VK_MENU) < 0;
                    const bool ctrl = c.s.w->input.AsyncKeyState(win32kbd::VK_CONTROL) < 0;
                    const bool sys = (alt && !ctrl) || vk == win32kbd::VK_MENU || vk == win32kbd::VK_F10;
                    const uint32_t msg = up ? (sys ? WM_SYSKEYUP : WM_KEYUP) : (sys ? WM_SYSKEYDOWN : WM_KEYDOWN);
                    c.s.w->input.Post(msg, vk, win32kbd::MakeKeyLParam(1, static_cast<uint8_t>(scan), ext, alt, up || was_down, up));
                }
            } else if (type == 0) { // INPUT_MOUSE: dx, dy, mouseData, dwFlags
                int32_t dx = 0, dy = 0;
                uint32_t data = 0, flags = 0;
                std::memcpy(&dx, b + 8, 4);
                std::memcpy(&dy, b + 12, 4);
                std::memcpy(&data, b + 16, 4);
                std::memcpy(&flags, b + 20, 4);
                int32_t x, y;
                c.s.w->input.CursorPos(&x, &y);
                if (flags & 1) { // MOUSEEVENTF_MOVE
                    if (flags & 0x8000) { // ABSOLUTE: 0..65535 over the primary monitor
                        int32_t pr[4];
                        c.s.Primary(pr);
                        x = pr[0] + static_cast<int32_t>(static_cast<int64_t>(dx) * (pr[2] - pr[0]) / 65536);
                        y = pr[1] + static_cast<int32_t>(static_cast<int64_t>(dy) * (pr[3] - pr[1]) / 65536);
                    } else {
                        x += dx;
                        y += dy;
                    }
                    c.s.w->input.SetCursorPos(x, y);
                }
                uint64_t target = c.wm().Capture();
                if (!target) target = c.wm().ActiveWindow();
                int32_t cr[4] = {};
                c.s.w->ClientScreenRect(target, cr);
                const uint64_t lp = WindowManager::SizeLParam(x - cr[0], y - cr[1]);
                auto post_mouse = [&](uint32_t m, uint64_t wp) { c.s.w->input.Post(m, wp, lp); };
                if (flags & 1) post_mouse(WM_MOUSEMOVE, 0);
                if (flags & 0x02) post_mouse(WM_LBUTTONDOWN, 1);
                if (flags & 0x04) post_mouse(WM_LBUTTONUP, 0);
                if (flags & 0x08) post_mouse(WM_RBUTTONDOWN, 2);
                if (flags & 0x10) post_mouse(WM_RBUTTONUP, 0);
                if (flags & 0x20) post_mouse(WM_MBUTTONDOWN, 0x10);
                if (flags & 0x40) post_mouse(WM_MBUTTONUP, 0);
                if (flags & 0x800) c.s.w->input.Post(WM_MOUSEWHEEL, static_cast<uint64_t>(data & 0xFFFF) << 16,
                                                     WindowManager::SizeLParam(x, y));
            }
            ++done;
        }
        Ret(c.cpu, done);
        return true;
    });
    // BOOL TrackMouseEvent(LPTRACKMOUSEEVENT): cbSize, dwFlags, hwndTrack, dwHoverTime.
    reg("TrackMouseEvent", [A](Ctx& c) {
        const uint64_t p = A(c, 0);
        uint32_t cb = 0, flags = 0;
        uint64_t hwnd = 0;
        if (!p || !c.e.ReadU32(p, cb) || cb != 24 || !c.e.ReadU32(p + 4, flags) || !c.e.ReadU64(p + 8, hwnd)) {
            SetLastError(c.cpu, c.e, kErrorInvalidParameter);
            Ret(c.cpu, 0);
            return true;
        }
        // One tracked window per thread, in the model shared with the x86 executor (WindowManager::TrackMouse).
        if (flags & TME_QUERY) {
            const WindowManager::MouseTrack tr = c.wm().QueryMouseTrack(c.tid);
            c.e.WriteU32(p + 4, tr.flags);
            c.e.WriteU64(p + 8, tr.hwnd);
            c.e.WriteU32(p + 16, tr.hwnd ? tr.hover_ms : 0u);
        } else {
            uint32_t hover = 0;
            c.e.ReadU32(p + 16, hover);
            if (!c.wm().TrackMouse(c.tid, hwnd, flags, hover, static_cast<uint32_t>(c.e.VirtualMicros() / 1000u))) {
                SetLastError(c.cpu, c.e, kErrorInvalidWindowHandle);
                Ret(c.cpu, 0);
                return true;
            }
        }
        Ret(c.cpu, 1);
        return true;
    });
    reg("GetDoubleClickTime", [](Ctx& c) { Ret(c.cpu, 500); return true; });  // Windows default
    reg("GetCaretBlinkTime", [](Ctx& c) { Ret(c.cpu, 530); return true; });   // Windows default
    reg("MessageBeep", [](Ctx& c) { Ret(c.cpu, 1); return true; });

    // ---- cursor ----
    reg("GetCursorPos", [A](Ctx& c) {
        if (!A(c, 0)) { SetLastError(c.cpu, c.e, kErrorNoAccess); Ret(c.cpu, 0); return true; }
        int32_t p[2];
        c.s.w->input.CursorPos(&p[0], &p[1]);
        int32_t clip[4];
        if (c.s.w->cursor.Clip(clip)) {
            p[0] = std::clamp(p[0], clip[0], std::max(clip[0], clip[2] - 1));
            p[1] = std::clamp(p[1], clip[1], std::max(clip[1], clip[3] - 1));
        }
        c.e.WriteMem(A(c, 0), p, 8);
        Ret(c.cpu, 1);
        return true;
    });
    reg("SetCursorPos", [A](Ctx& c) {
        auto x = static_cast<int32_t>(A(c, 0)), y = static_cast<int32_t>(A(c, 1));
        int32_t clip[4];
        if (c.s.w->cursor.Clip(clip)) {
            x = std::clamp(x, clip[0], std::max(clip[0], clip[2] - 1));
            y = std::clamp(y, clip[1], std::max(clip[1], clip[3] - 1));
        }
        c.s.w->input.SetCursorPos(x, y);
        const HostWindowHooks hooks = c.wm().Hooks();
        if (hooks.set_cursor_pos) hooks.set_cursor_pos(x, y);
        Ret(c.cpu, 1);
        return true;
    });
    // BOOL ClipCursor(const RECT*): NULL frees the cursor.
    reg("ClipCursor", [A](Ctx& c) {
        int32_t r[4] = {};
        const bool clipped = A(c, 0) != 0;
        if (clipped && !c.e.ReadMem(A(c, 0), r, 16)) { SetLastError(c.cpu, c.e, kErrorNoAccess); Ret(c.cpu, 0); return true; }
        c.s.w->cursor.SetClip(clipped, r);
        const HostWindowHooks hooks = c.wm().Hooks();
        if (hooks.clip_cursor) hooks.clip_cursor(clipped, r[0], r[1], r[2], r[3]);
        Ret(c.cpu, 1);
        return true;
    });
    reg("ShowCursor", [A](Ctx& c) {
        Ret(c.cpu, static_cast<uint64_t>(static_cast<int64_t>(c.s.w->cursor.Show(static_cast<uint32_t>(A(c, 0)) != 0))));
        return true;
    });
    // HCURSOR LoadCursorW(hInstance, lpCursorName): system cursors (hInstance NULL, IDC_*);
    // otherwise the module's own cursor, as Windows does it: FindResource(RT_GROUP_CURSOR = 12,
    // name), LookupIconIdFromDirectoryEx at SM_CXCURSOR x SM_CYCURSOR (32 x 32),
    // FindResource(RT_CURSOR = 1, that id) and CreateIconFromResourceEx (LOCALHEADER hotspot + DIB
    // or PNG image), shared (LR_SHARED: the same HCURSOR for the same module and name).
    reg("LoadCursorW", [A](Ctx& c) {
        if (A(c, 0) == 0) {
            const uint64_t h = A(c, 1) <= 0xFFFF ? c.s.w->cursor.LoadSystem(static_cast<uint32_t>(A(c, 1))) : 0;
            if (!h) SetLastError(c.cpu, c.e, kErrorResourceNameNotFound);
            Ret(c.cpu, h);
            return true;
        }
        const ResName name = ResNameArg(c.e, A(c, 1));
        const auto key = std::make_pair(A(c, 0), ResNameKey(name));
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            auto it = c.s.shared_cursors.find(key);
            if (it != c.s.shared_cursors.end()) { Ret(c.cpu, it->second); return true; }
        }
        auto fail = [&c](uint32_t err) {
            SetLastError(c.cpu, c.e, err);
            Ret(c.cpu, 0);
            return true;
        };
        uint64_t va = 0;
        uint32_t size = 0;
        uint32_t err = FindModuleResource(c.e, A(c, 0), 12, name, &va, &size);
        if (err) return fail(err);
        std::vector<uint8_t> dir(std::min<uint32_t>(size, 6u + 14u * 0xFFFFu));
        if (dir.empty() || !c.e.ReadMem(va, dir.data(), dir.size())) return fail(kErrorResourceDataNotFound);
        ResName cursor_res;
        cursor_res.id = BestIconId(dir, /*is_icon=*/false, 32, 32);
        if (!cursor_res.id) return fail(kErrorResourceNameNotFound);
        err = FindModuleResource(c.e, A(c, 0), 1, cursor_res, &va, &size);
        if (err) return fail(err);
        std::vector<uint8_t> bits(std::min<uint32_t>(size, 4u << 20));
        auto cur = std::make_shared<DecodedWinCursor>();
        if (bits.empty() || !c.e.ReadMem(va, bits.data(), bits.size()) ||
            !DecodeIconResource(bits.data(), bits.size(), /*is_icon=*/false, *cur)) {
            c.s.LogOnce("pending: LoadCursorW cursor image format not decoded (interlaced PNG?)");
            return fail(kErrorInvalidData);
        }
        const uint64_t h = c.s.w->cursor.AddImage(std::move(cur));
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            c.s.shared_cursors.emplace(key, h);
        }
        Ret(c.cpu, h);
        return true;
    });
    // HICON LoadIconW(hInstance, lpIconName): system icons IDI_APPLICATION..IDI_SHIELD (32512..32518)
    // for a NULL hInstance; otherwise the module's own icon, as Windows does it: FindResource
    // (RT_GROUP_ICON = 14, name), LookupIconIdFromDirectoryEx at SM_CXICON x SM_CYICON (32 x 32),
    // FindResource(RT_ICON = 3, that id) and CreateIconFromResourceEx (DIB or PNG image), shared
    // (LR_SHARED: the same HICON for the same module and name). The image keeps its stored size
    // (Windows would scale a non-32 x 32 pick to 32 x 32 when drawing it). A macOS window has no
    // title bar icon (the Dock shows the .app's), so the icon is not handed to the host window.
    reg("LoadIconW", [A](Ctx& c) {
        if (A(c, 0) == 0) {
            const bool sys = A(c, 1) >= 32512 && A(c, 1) <= 32518;
            if (!sys) SetLastError(c.cpu, c.e, kErrorResourceNameNotFound);
            Ret(c.cpu, sys ? kIconBase + A(c, 1) : 0);
            return true;
        }
        const ResName name = ResNameArg(c.e, A(c, 1));
        const auto key = std::make_pair(A(c, 0), ResNameKey(name));
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            auto it = c.s.shared_icons.find(key);
            if (it != c.s.shared_icons.end()) { Ret(c.cpu, it->second); return true; }
        }
        auto fail = [&c](uint32_t err) {
            SetLastError(c.cpu, c.e, err);
            Ret(c.cpu, 0);
            return true;
        };
        uint64_t va = 0;
        uint32_t size = 0;
        uint32_t err = FindModuleResource(c.e, A(c, 0), 14, name, &va, &size);
        if (err) return fail(err);
        std::vector<uint8_t> dir(std::min<uint32_t>(size, 6u + 14u * 0xFFFFu));
        if (dir.empty() || !c.e.ReadMem(va, dir.data(), dir.size())) return fail(kErrorResourceDataNotFound);
        ResName icon;
        icon.id = BestIconId(dir, /*is_icon=*/true, 32, 32);
        if (!icon.id) return fail(kErrorResourceNameNotFound);
        err = FindModuleResource(c.e, A(c, 0), 3, icon, &va, &size);
        if (err) return fail(err);
        std::vector<uint8_t> bits(std::min<uint32_t>(size, 4u << 20));
        auto cur = std::make_shared<DecodedWinCursor>();
        if (bits.empty() || !c.e.ReadMem(va, bits.data(), bits.size()) ||
            !DecodeIconResource(bits.data(), bits.size(), true, *cur)) {
            c.s.LogOnce("pending: LoadIconW icon image format not decoded (interlaced PNG?)");
            return fail(kErrorInvalidData);
        }
        const uint64_t h = c.s.w->cursor.AddImage(std::move(cur));
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            c.s.shared_icons.emplace(key, h);
        }
        Ret(c.cpu, h);
        return true;
    });
    // gdi32 (stock objects, palettes, bitmaps, DCs, blits, text state) lives in x64_shims_gdi32.cpp.
    reg("SetCursor", [A](Ctx& c) { Ret(c.cpu, c.s.w->cursor.Set(A(c, 0))); return true; });
    reg("DestroyCursor", [A](Ctx& c) {
        const bool ok = c.s.w->cursor.Destroy(A(c, 0));
        if (!ok) SetLastError(c.cpu, c.e, kErrorInvalidHandle);
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });
    // HICON CreateIconFromResourceEx(presbits, dwResSize, fIcon, dwVer, cxDesired, cyDesired, Flags)
    reg("CreateIconFromResourceEx", [A](Ctx& c) {
        const auto n = static_cast<uint32_t>(A(c, 1));
        std::vector<uint8_t> bits(std::min<uint32_t>(n, 4u << 20));
        auto cur = std::make_shared<DecodedWinCursor>();
        if (!A(c, 0) || bits.empty() || !c.e.ReadMem(A(c, 0), bits.data(), bits.size()) ||
            !DecodeIconResource(bits.data(), bits.size(), A(c, 2) != 0, *cur)) {
            c.s.LogOnce("CreateIconFromResourceEx: unsupported resource (PNG?)");
            SetLastError(c.cpu, c.e, kErrorInvalidParameter);
            Ret(c.cpu, 0);
            return true;
        }
        Ret(c.cpu, c.s.w->cursor.AddImage(std::move(cur)));
        return true;
    });

    // ---- clipboard ----
    reg("OpenClipboard", [A](Ctx& c) {
        const bool ok = c.s.w->clipboard.Open(A(c, 0), c.tid);
        if (!ok) SetLastError(c.cpu, c.e, kErrorAccessDenied);
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });
    reg("CloseClipboard", [](Ctx& c) {
        bool changed = false;
        const bool ok = c.s.w->clipboard.Close(c.tid, &changed);
        if (!ok) SetLastError(c.cpu, c.e, kErrorClipboardNotOpen);
        else if (changed) NotifyClipboardViewers(c); // the guest's own copy reaches its viewers at CloseClipboard
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });
    // HWND SetClipboardViewer(hWndNewViewer): the next viewer of the chain (0 for the first), which the
    // game forwards to. The new viewer gets a WM_DRAWCLIPBOARD at once.
    reg("SetClipboardViewer", [A](Ctx& c) {
        const uint64_t next = c.s.w->clipboard.AddViewer(A(c, 0));
        c.s.w->clipboard.NoteHostChange(c.wm().Hooks()); // this message covers what the pasteboard holds now
        NotifyClipboardViewers(c);
        Ret(c.cpu, next);
        return true;
    });
    reg("ChangeClipboardChain", [A](Ctx& c) {
        Ret(c.cpu, c.s.w->clipboard.RemoveViewer(A(c, 0)) ? 1 : 0);
        return true;
    });
    reg("EmptyClipboard", [](Ctx& c) {
        const bool ok = c.s.w->clipboard.Empty(c.tid);
        if (!ok) { SetLastError(c.cpu, c.e, kErrorClipboardNotOpen); Ret(c.cpu, 0); return true; }
        const HostWindowHooks hooks = c.wm().Hooks();
        c.s.w->clipboard.SetText(u"", hooks);
        Ret(c.cpu, 1);
        return true;
    });
    reg("IsClipboardFormatAvailable", [A](Ctx& c) {
        const auto f = static_cast<uint32_t>(A(c, 0));
        const bool text = f == Clipboard::CF_UNICODETEXT || f == Clipboard::CF_TEXT || f == Clipboard::CF_OEMTEXT;
        std::u16string t;
        const bool ok = text ? (c.s.w->clipboard.GetText(&t, c.wm().Hooks()) && !t.empty()) : c.s.w->clipboard.HasFormat(f);
        Ret(c.cpu, ok ? 1 : 0);
        return true;
    });
    // HANDLE GetClipboardData(uFormat): a block the clipboard owns (valid until it changes).
    reg("GetClipboardData", [A](Ctx& c) {
        if (!c.s.w->clipboard.IsOpenBy(c.tid)) { SetLastError(c.cpu, c.e, kErrorClipboardNotOpen); Ret(c.cpu, 0); return true; }
        const auto f = static_cast<uint32_t>(A(c, 0));
        std::vector<uint8_t> bytes;
        if (f == Clipboard::CF_UNICODETEXT || f == Clipboard::CF_TEXT || f == Clipboard::CF_OEMTEXT) {
            std::u16string t;
            if (!c.s.w->clipboard.GetText(&t, c.wm().Hooks()) || t.empty()) { Ret(c.cpu, 0); return true; }
            if (f == Clipboard::CF_UNICODETEXT) {
                t.push_back(0);
                bytes.assign(reinterpret_cast<const uint8_t*>(t.data()), reinterpret_cast<const uint8_t*>(t.data() + t.size()));
            } else {
                for (char16_t ch : t) {
                    uint8_t b = '?';
                    if (!win32kbd::Utf16ToCp1252(ch, b)) b = '?';
                    bytes.push_back(b);
                }
                bytes.push_back(0);
            }
        } else if (!c.s.w->clipboard.GetData(f, &bytes)) {
            Ret(c.cpu, 0);
            return true;
        }
        const uint64_t h = c.e.HeapAlloc(std::max<size_t>(bytes.size(), 1), true);
        if (h && !bytes.empty()) c.e.WriteMem(h, bytes.data(), bytes.size());
        {
            std::lock_guard<std::mutex> lock(c.s.mu);
            auto it = c.s.clip_handles.find(f);
            if (it != c.s.clip_handles.end()) c.e.HeapFree(it->second);
            c.s.clip_handles[f] = h;
        }
        Ret(c.cpu, h);
        return true;
    });
    // HANDLE SetClipboardData(uFormat, hMem): the clipboard takes the block (freed here after the copy).
    reg("SetClipboardData", [A](Ctx& c) {
        if (!c.s.w->clipboard.IsOpenBy(c.tid)) { SetLastError(c.cpu, c.e, kErrorClipboardNotOpen); Ret(c.cpu, 0); return true; }
        const auto f = static_cast<uint32_t>(A(c, 0));
        const uint64_t h = A(c, 1);
        const uint64_t size = h ? c.e.HeapSize(h) : ~0ull;
        if (!h || size == ~0ull) { SetLastError(c.cpu, c.e, kErrorInvalidHandle); Ret(c.cpu, 0); return true; }
        std::vector<uint8_t> bytes(std::min<uint64_t>(size, 64ull << 20));
        if (!bytes.empty()) c.e.ReadMem(h, bytes.data(), bytes.size());
        bool ok = true;
        if (f == Clipboard::CF_UNICODETEXT) {
            std::u16string t;
            for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
                const char16_t ch = static_cast<char16_t>(bytes[i] | (bytes[i + 1] << 8));
                if (!ch) break;
                t.push_back(ch);
            }
            ok = c.s.w->clipboard.SetText(t, c.wm().Hooks());
        } else if (f == Clipboard::CF_TEXT || f == Clipboard::CF_OEMTEXT) {
            std::u16string t;
            for (uint8_t b : bytes) {
                if (!b) break;
                t.push_back(static_cast<char16_t>(win32kbd::Cp1252ToUtf16(b)));
            }
            ok = c.s.w->clipboard.SetText(t, c.wm().Hooks());
        } else {
            c.s.w->clipboard.SetData(f, std::move(bytes));
        }
        c.e.HeapFree(h);
        Ret(c.cpu, ok ? h : 0);
        return true;
    });

    // ---- kernel32 global memory (clipboard blocks): fixed blocks, the handle is the pointer ----
    auto kreg = [&reg](const char* name, H body) { reg(name, std::move(body), "kernel32.dll"); };
    kreg("GlobalAlloc", [A](Ctx& c) {
        const uint64_t p = c.e.HeapAlloc(std::max<uint64_t>(A(c, 1), 1), (A(c, 0) & 0x40) != 0); // GMEM_ZEROINIT
        if (!p) SetLastError(c.cpu, c.e, 8); // ERROR_NOT_ENOUGH_MEMORY
        Ret(c.cpu, p);
        return true;
    });
    kreg("GlobalLock", [A](Ctx& c) {
        const bool live = A(c, 0) && c.e.HeapSize(A(c, 0)) != ~0ull;
        if (!live) SetLastError(c.cpu, c.e, kErrorInvalidHandle);
        Ret(c.cpu, live ? A(c, 0) : 0);
        return true;
    });
    kreg("GlobalUnlock", [](Ctx& c) {
        SetLastError(c.cpu, c.e, 0); // NO_ERROR: the block is unlocked (lock count 0)
        Ret(c.cpu, 0);
        return true;
    });
    kreg("GlobalFree", [A](Ctx& c) {
        const uint64_t p = A(c, 0);
        const bool ok = !p || c.e.HeapFree(p);
        if (!ok) SetLastError(c.cpu, c.e, kErrorInvalidHandle);
        Ret(c.cpu, ok ? 0 : p);
        return true;
    });
    kreg("GlobalSize", [A](Ctx& c) {
        const uint64_t s = A(c, 0) ? c.e.HeapSize(A(c, 0)) : ~0ull;
        Ret(c.cpu, s == ~0ull ? 0 : s);
        return true;
    });
    kreg("GlobalReAlloc", [A](Ctx& c) {
        const uint64_t p = c.e.HeapReAlloc(A(c, 0), std::max<uint64_t>(A(c, 1), 1), (A(c, 2) & 0x40) != 0);
        if (!p) SetLastError(c.cpu, c.e, 8);
        Ret(c.cpu, p);
        return true;
    });

    // ---- MessageBox (host_dialog: NSAlert, or MACKY_MSGBOX for tests and unattended runs) ----
    reg("MessageBoxW", [A](Ctx& c) {
        const std::string text = Utf16ToUtf8(ReadW(c.e, A(c, 1))), cap = Utf16ToUtf8(ReadW(c.e, A(c, 2)));
        const auto type = static_cast<uint32_t>(A(c, 3));
        uint64_t ret = 0;   // the caller, for tracing who raised the dialog
        c.e.ReadU64(c.cpu.gpr[X64CpuState::RSP], ret);
        std::fprintf(stderr, "[x64 MessageBoxW] %s: %s (uType 0x%x, returns to 0x%llx)\n", cap.c_str(), text.c_str(), type,
                     static_cast<unsigned long long>(ret));
        Ret(c.cpu, static_cast<uint32_t>(HostMessageBox(text, cap, type)));
        return true;
    });
    reg("MessageBoxA", [A](Ctx& c) {
        const std::string text = AnsiToUtf8(A(c, 1) ? c.e.ReadCString(A(c, 1), 65536) : "");
        const std::string cap = AnsiToUtf8(A(c, 2) ? c.e.ReadCString(A(c, 2), 4096) : "");
        const auto type = static_cast<uint32_t>(A(c, 3));
        uint64_t ret = 0;   // the caller, for tracing who raised the dialog
        c.e.ReadU64(c.cpu.gpr[X64CpuState::RSP], ret);
        std::fprintf(stderr, "[x64 MessageBoxA] %s: %s (uType 0x%x, returns to 0x%llx)\n", cap.c_str(), text.c_str(), type,
                     static_cast<unsigned long long>(ret));
        Ret(c.cpu, static_cast<uint32_t>(HostMessageBox(text, cap, type)));
        return true;
    });

    // ---- system parameters, window station ----
    // BOOL SystemParametersInfoW(uiAction, uiParam, pvParam, fWinIni)
    reg("SystemParametersInfoW", [A](Ctx& c) {
        // The table shared with the x86 executor (GuestSystemParametersInfo, win32_ui_system.hpp); the
        // work area is the primary output this executor reports (dxgi::EnumerateOutputs).
        const auto action = static_cast<uint32_t>(A(c, 0));
        int32_t work[4];
        c.s.Primary(work);
        SpiMemory mem;
        mem.read = [&c](uint64_t va, void* out, size_t n) { return c.e.ReadMem(va, out, n); };
        mem.write = [&c](uint64_t va, const void* in, size_t n) { return c.e.WriteMem(va, in, n); };
        const SpiResult r = GuestSystemParametersInfo(action, static_cast<uint32_t>(A(c, 1)), A(c, 2), mem, work, true);
        if (r.unknown) {
            char b[16];
            std::snprintf(b, sizeof(b), "%x", action);
            c.s.LogOnce(std::string("pending: SystemParametersInfoW action 0x") + b);
        }
        if (!r.ok) SetLastError(c.cpu, c.e, r.error ? r.error : kErrorInvalidParameter);
        Ret(c.cpu, r.ok ? 1 : 0);
        return true;
    });
    reg("GetProcessWindowStation", [](Ctx& c) { Ret(c.cpu, kWindowStation); return true; });
    // BOOL GetUserObjectInformationW(hObj, nIndex, pvInfo, nLength, lpnLengthNeeded): the
    // interactive station "WinSta0" (WSF_VISIBLE), what an application started by a user sees.
    reg("GetUserObjectInformationW", [A](Ctx& c) {
        if (A(c, 0) != kWindowStation) { SetLastError(c.cpu, c.e, kErrorInvalidHandle); Ret(c.cpu, 0); return true; }
        const auto index = static_cast<uint32_t>(A(c, 1));
        std::vector<uint8_t> out;
        auto str = [&](const char16_t* s) {
            const std::u16string t = std::u16string(s) + u'\0';
            out.assign(reinterpret_cast<const uint8_t*>(t.data()), reinterpret_cast<const uint8_t*>(t.data() + t.size()));
        };
        switch (index) {
            case 1: out = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0}; break; // UOI_FLAGS: fInherit, fReserved, WSF_VISIBLE
            case 2: str(u"WinSta0"); break;                              // UOI_NAME
            case 3: str(u"WindowStation"); break;                        // UOI_TYPE
            case 4: break;                                               // UOI_USER_SID: none
            default: SetLastError(c.cpu, c.e, kErrorInvalidParameter); Ret(c.cpu, 0); return true;
        }
        if (A(c, 4)) c.e.WriteU32(A(c, 4), static_cast<uint32_t>(out.size()));
        if (static_cast<uint32_t>(A(c, 3)) < out.size() || (!out.empty() && !A(c, 2))) {
            SetLastError(c.cpu, c.e, kErrorInsufficientBuffer);
            Ret(c.cpu, 0);
            return true;
        }
        if (!out.empty()) c.e.WriteMem(A(c, 2), out.data(), out.size());
        Ret(c.cpu, 1);
        return true;
    });

    // ---- advapi32: the local account ----
    // BOOL LookupAccountNameW(lpSystemName, lpAccountName, Sid, cbSid*, ReferencedDomainName,
    //                         cchReferencedDomainName*, peUse*): only this machine's user, "macky"
    //   (GetUserName) or "MACKY-MAC\macky" (GetComputerName as the x86 shim reports it).
    auto areg = [&reg](const char* name, H body) { reg(name, std::move(body), "advapi32.dll"); };
    areg("LookupAccountNameW", [A](Ctx& c) {
        std::u16string name = ReadW(c.e, A(c, 1), 512);
        for (char16_t& ch : name) if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch - u'A' + u'a');
        if (A(c, 0) && !ReadW(c.e, A(c, 0), 256).empty()) { SetLastError(c.cpu, c.e, kErrorNoneMapped); Ret(c.cpu, 0); return true; }
        if (name != u"macky" && name != u"macky-mac\\macky") { SetLastError(c.cpu, c.e, kErrorNoneMapped); Ret(c.cpu, 0); return true; }
        const std::vector<uint8_t> sid = UserSid();
        const std::u16string domain = u"MACKY-MAC";
        uint32_t cb = 0, cch = 0;
        if (!A(c, 3) || !A(c, 5) || !c.e.ReadU32(A(c, 3), cb) || !c.e.ReadU32(A(c, 5), cch)) {
            SetLastError(c.cpu, c.e, kErrorInvalidParameter);
            Ret(c.cpu, 0);
            return true;
        }
        const bool fits = cb >= sid.size() && A(c, 2) && cch > domain.size() && A(c, 4);
        c.e.WriteU32(A(c, 3), static_cast<uint32_t>(sid.size()));
        if (!fits) {
            c.e.WriteU32(A(c, 5), static_cast<uint32_t>(domain.size() + 1));
            SetLastError(c.cpu, c.e, kErrorInsufficientBuffer);
            Ret(c.cpu, 0);
            return true;
        }
        c.e.WriteMem(A(c, 2), sid.data(), sid.size());
        WriteW(c.e, A(c, 4), domain, cch);
        c.e.WriteU32(A(c, 5), static_cast<uint32_t>(domain.size()));
        if (A(c, 6)) c.e.WriteU32(A(c, 6), 1); // SidTypeUser
        Ret(c.cpu, 1);
        return true;
    });
    // BOOL ConvertSidToStringSidW(PSID, LPWSTR*): "S-1-<authority>-<sub>..." in a LocalAlloc block.
    areg("ConvertSidToStringSidW", [A](Ctx& c) {
        uint8_t hdr[8] = {};
        if (!A(c, 0) || !A(c, 1) || !c.e.ReadMem(A(c, 0), hdr, 8) || hdr[0] != 1 || hdr[1] > 15) {
            SetLastError(c.cpu, c.e, 1337); // ERROR_INVALID_SID
            Ret(c.cpu, 0);
            return true;
        }
        uint64_t auth = 0;
        for (int i = 2; i < 8; ++i) auth = (auth << 8) | hdr[i];
        std::string s = "S-1-";
        if (auth >= (1ull << 32)) {
            char b[24];
            std::snprintf(b, sizeof(b), "0x%012llX", static_cast<unsigned long long>(auth));
            s += b;
        } else {
            s += std::to_string(auth);
        }
        for (uint8_t i = 0; i < hdr[1]; ++i) {
            uint32_t sub = 0;
            if (!c.e.ReadU32(A(c, 0) + 8 + 4ull * i, sub)) { SetLastError(c.cpu, c.e, 1337); Ret(c.cpu, 0); return true; }
            s += "-" + std::to_string(sub);
        }
        const std::u16string w = Utf8ToUtf16(s) + u'\0';
        const uint64_t p = c.e.HeapAlloc(2 * w.size(), false); // LocalAlloc block (LocalFree frees it)
        if (!p) { SetLastError(c.cpu, c.e, 8); Ret(c.cpu, 0); return true; }
        c.e.WriteMem(p, w.data(), 2 * w.size());
        c.e.WriteU64(A(c, 1), p);
        Ret(c.cpu, 1);
        return true;
    });

    return st->w;
}

} // namespace macky
