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

#include <cstdio>
#include <cstdlib>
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
constexpr uint32_t WM_MOVE = 0x0003, WM_SIZE = 0x0005, WM_ACTIVATE = 0x0006, WM_SETFOCUS = 0x0007,
                   WM_PAINT = 0x000F, WM_CLOSE = 0x0010, WM_QUIT = 0x0012, WM_ERASEBKGND = 0x0014,
                   WM_SHOWWINDOW = 0x0018, WM_ACTIVATEAPP = 0x001C, WM_NCCREATE = 0x0081,
                   WM_NCHITTEST = 0x0084, WM_NCACTIVATE = 0x0086, WM_TIMER = 0x0113;
constexpr uint32_t kGwlWndProc = 0xFFFFFFFCu, kGwlHInstance = 0xFFFFFFFAu, kGwlId = 0xFFFFFFF4u,
                   kGwlStyle = 0xFFFFFFF0u, kGwlExStyle = 0xFFFFFFECu, kGwlUserData = 0xFFFFFFEBu;
constexpr uint32_t kWsVisible = 0x10000000u;
constexpr uint32_t kSwpNoSize = 0x0001u, kSwpNoMove = 0x0002u, kSwpShowWindow = 0x0040u, kSwpHideWindow = 0x0080u;

bool TraceWnd() {
    static const bool on = std::getenv("MACKY_TRACE_WND") != nullptr;
    return on;
}

struct WndClass {
    uint32_t wndproc = 0;
    uint32_t style = 0;
    uint32_t extra_bytes = 0;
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
    std::map<uint32_t, uint32_t> extra; // SetWindowLong with a byte offset >= 0
};

struct Msg {
    uint32_t hwnd = 0, message = 0, wparam = 0, lparam = 0;
    bool hw = false; // came from the host's input (advances GetKeyState when retrieved), not PostMessage
    bool filtered = false; // the game's host input filter already saw it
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

void WriteMsg(X86HybridExecutor& e, uint32_t va, const Msg& m) {
    if (!va) return;
    const uint32_t words[7] = {m.hwnd, m.message, m.wparam, m.lparam,
                               static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u), 0u, 0u};
    e.WriteGuestBytes(va, words, sizeof(words));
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
    v.push_back({w.hwnd, WM_SIZE, 0u, (static_cast<uint32_t>(w.h & 0xFFFF) << 16) | static_cast<uint32_t>(w.w & 0xFFFF)});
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
            // the first visible window as before.
            uint32_t key_target = wm.FocusWindow();
            if (key_target == 0 || !wm.Find(key_target)) key_target = target_hwnd;
            for (const auto& ev : host_ev) {
                const bool is_key = ev.message >= WM_KEYDOWN && ev.message <= WM_SYSCHAR;
                if (ev.message == WM_ACTIVATEAPP) wm.app_active = ev.wparam != 0;
                Msg m{is_key ? key_target : target_hwnd, ev.message, ev.wparam, ev.lparam};
                m.hw = true;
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
        const Msg m{h, WM_PAINT, 0u, 0u};
        if (!MatchesFilter(m, hwnd_filter, lo, hi)) continue;
        out = m;
        return true;
    }
    const uint64_t now = e.PeekVirtualMicros();
    for (Timer& t : wm.timers) {
        if (t.owner_tid != tid || now < t.due_us) continue;
        const Msg m{t.hwnd, WM_TIMER, t.id, t.proc};
        if (!MatchesFilter(m, hwnd_filter, lo, hi)) continue;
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
            e.ReadGuestU32(base + 12u, c.extra_bytes);
            e.ReadGuestU32(base + 36u, name);
            const uint32_t atom = wm->next_atom++;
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
        std::printf("[x86 CreateWindowExA] class='%s' title='%s' style=0x%x size=%dx%d wndproc=0x%08x -> hwnd=0x%08x\n",
                    cls_name.c_str(), title.c_str(), w.style, w.w, w.h, w.wndproc, w.hwnd);
        wm->windows[w.hwnd] = w;
        cpu.regs[0] = w.hwnd;
        return true;
    });
    exec.RegisterImportHandler("DestroyWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window* w = wm->Find(h);
        if (w) w->destroyed = true;
        cpu.regs[0] = w ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = wm->Find(h) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindowVisible", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window* w = wm->Find(h);
        cpu.regs[0] = (w && w->visible) ? 1u : 0u;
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

    // ShowWindow(hWnd, nCmdShow): returns whether the window was visible before.
    exec.RegisterImportHandler("ShowWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Window* w = wm->Find(a[0]);
        if (!w) { cpu.regs[0] = 0u; return true; }
        const bool was = w->visible;
        const bool show = a[1] != 0u; // SW_HIDE = 0
        const bool activate = a[1] != 4u && a[1] != 7u && a[1] != 8u; // SW_SHOWNOACTIVATE/MINNOACTIVE/SHOWNA
        if (TraceWnd()) std::fprintf(stderr, "[wnd] ShowWindow hwnd=0x%x cmd=%u (was %d)\n", a[0], a[1], was);
        w->visible = show;
        if (show) w->style |= kWsVisible; else w->style &= ~kWsVisible;
        if (show && !was) {
            w->invalid = true;
            if (activate && w->parent == 0) wm->active_hwnd = wm->focus_hwnd = a[0];
            auto msgs = std::make_shared<std::vector<Msg>>(ShowMessages(*w, e.CurrentThreadId(), activate));
            SendChain(e, cpu, wm, a[0], msgs, 0, 0u, false);
        } else if (!show && was) {
            auto msgs = std::make_shared<std::vector<Msg>>(std::vector<Msg>{{a[0], WM_SHOWWINDOW, 0u, 0u}});
            SendChain(e, cpu, wm, a[0], msgs, 0, 1u, false);
        } else {
            cpu.regs[0] = was ? 1u : 0u;
        }
        return true;
    });
    // SetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags)
    exec.RegisterImportHandler("SetWindowPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[7]{};
        if (!PopN(cpu, e, a, 7)) return false;
        Window* w = wm->Find(a[0]);
        if (!w) { cpu.regs[0] = 0u; return true; }
        const bool resized = !(a[6] & kSwpNoSize) && (w->w != static_cast<int32_t>(a[4]) || w->h != static_cast<int32_t>(a[5]));
        if (!(a[6] & kSwpNoMove)) { w->x = static_cast<int32_t>(a[2]); w->y = static_cast<int32_t>(a[3]); }
        if (!(a[6] & kSwpNoSize)) { w->w = static_cast<int32_t>(a[4]); w->h = static_cast<int32_t>(a[5]); }
        if (TraceWnd()) std::fprintf(stderr, "[wnd] SetWindowPos hwnd=0x%x %dx%d at %d,%d flags=0x%x\n", a[0], w->w, w->h, w->x, w->y, a[6]);
        std::vector<Msg> v;
        if ((a[6] & kSwpShowWindow) && !w->visible) {
            w->visible = true;
            w->style |= kWsVisible;
            w->invalid = true;
            v = ShowMessages(*w, e.CurrentThreadId(), true);
        } else if ((a[6] & kSwpHideWindow) && w->visible) {
            w->visible = false;
            w->style &= ~kWsVisible;
            v.push_back({a[0], WM_SHOWWINDOW, 0u, 0u});
        } else if (resized) {
            w->invalid = w->visible;
            v.push_back({a[0], WM_SIZE, 0u, (static_cast<uint32_t>(w->h & 0xFFFF) << 16) | static_cast<uint32_t>(w->w & 0xFFFF)});
        }
        if (v.empty()) { cpu.regs[0] = 1u; return true; }
        SendChain(e, cpu, wm, a[0], std::make_shared<std::vector<Msg>>(std::move(v)), 0, 1u, false);
        return true;
    });
    exec.RegisterImportHandler("MoveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        Window* w = wm->Find(a[0]);
        if (w) {
            w->x = static_cast<int32_t>(a[1]); w->y = static_cast<int32_t>(a[2]);
            w->w = static_cast<int32_t>(a[3]); w->h = static_cast<int32_t>(a[4]);
            if (a[5]) w->invalid = w->visible;
        }
        cpu.regs[0] = w ? 1u : 0u;
        return true;
    });
    for (bool client : {false, true}) {
        exec.RegisterImportHandler(client ? "GetClientRect" : "GetWindowRect", [wm, client](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            Window* w = wm->Find(a[0]);
            const int32_t x = (w && !client) ? w->x : 0, y = (w && !client) ? w->y : 0;
            const int32_t cw = w ? w->w : 1024, ch = w ? w->h : 768;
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
    auto screen_origin = [wm](uint32_t hwnd, int32_t& ox, int32_t& oy) -> bool {
        Window* w = wm->Find(hwnd);
        if (!w) return false;
        ox = 0; oy = 0;
        for (int depth = 0; w && depth < 16; ++depth) {
            ox += w->x; oy += w->y;
            if (!(w->style & 0x40000000u) || w->parent == 0) break; // WS_CHILD
            w = wm->Find(w->parent);
        }
        return true;
    };
    exec.RegisterImportHandler("GetCursorPos", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t pt = 0;
        if (!e.Pop32(cpu, pt)) return false;
        if (!pt) { cpu.regs[0] = 0u; return true; }
        Window* w = wm->Find(wm->ActiveWindow());
        const int32_t wx = w ? w->x : 0, wy = w ? w->y : 0;
        int32_t cx = 0, cy = 0;
        if (!e.LastMouseClientPos(cx, cy)) { cx = (w ? w->w : 1024) / 2; cy = (w ? w->h : 768) / 2; }
        const int32_t r[2] = {wx + cx, wy + cy};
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
    // DefWindowProcA: the defaults the game relies on, without sending further messages.
    exec.RegisterImportHandler("DefWindowProcA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        uint32_t r = 0;
        switch (a[1]) {
            case WM_NCCREATE: r = 1u; break;
            case WM_ERASEBKGND: r = 1u; break;
            case WM_NCACTIVATE: r = 1u; break;
            case WM_NCHITTEST: r = 1u; break; // HTCLIENT
            case WM_PAINT:
                if (Window* w = wm->Find(a[0])) w->invalid = false;
                break;
            case WM_CLOSE:
                if (Window* w = wm->Find(a[0])) w->destroyed = true;
                break;
            default: break;
        }
        cpu.regs[0] = r;
        return true;
    });

    // Posting and the message loop.
    exec.RegisterImportHandler("PostMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        Window* w = a[0] ? wm->Find(a[0]) : nullptr;
        if (a[0] && !w) { cpu.regs[0] = 0u; return true; }
        wm->posted[w ? w->owner_tid : e.CurrentThreadId()].push_back(Msg{a[0], a[1], a[2], a[3]});
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("PostQuitMessage", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t code = 0;
        if (!e.Pop32(cpu, code)) return false;
        wm->posted[e.CurrentThreadId()].push_back(Msg{0u, WM_QUIT, code, 0u});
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
    // SetActiveWindow / SetFocus return the previous one. State only: the WM_ACTIVATE / WM_SETFOCUS /
    // WM_KILLFOCUS notifications Windows sends are not generated (ShowWindow still sends its own).
    exec.RegisterImportHandler("SetActiveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = wm->ActiveWindow();
        if (wm->Find(h)) { wm->active_hwnd = h; wm->focus_hwnd = h; }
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

    // TrackMouseEvent(LPTRACKMOUSEEVENT): WM_MOUSELEAVE/HOVER are never generated (no host mouse yet).
    exec.RegisterImportHandler("TrackMouseEvent", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        cpu.regs[0] = 1u;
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
