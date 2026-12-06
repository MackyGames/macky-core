// USER32 window manager for x86 guest code: window classes, windows with real window procedures,
// per-thread message queues, WM_PAINT, timers and DefWindowProc, over the model shared with the
// x64 executor (macky/win32_window.hpp).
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
#include <cstring>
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
constexpr uint32_t kCwUseDefault32 = 0x80000000u;

using win32wnd::Message;
using win32wnd::Window;
using win32wnd::WindowManager;
using namespace win32wnd; // WM_*, SWP_*

constexpr uint32_t kGwlWndProc = 0xFFFFFFFCu, kGwlHInstance = 0xFFFFFFFAu, kGwlId = 0xFFFFFFF4u,
                   kGwlStyle = 0xFFFFFFF0u, kGwlExStyle = 0xFFFFFFECu, kGwlUserData = 0xFFFFFFEBu;
constexpr uint32_t kWsVisible = 0x10000000u;
constexpr uint32_t kSwpNoSize = 0x0001u, kSwpNoMove = 0x0002u, kSwpShowWindow = 0x0040u, kSwpHideWindow = 0x0080u;

// The table, queues and focus are the shared USER32 model (macky/win32_window.hpp); this file only
// moves arguments between the 32-bit guest stack and it, and runs window procedures with the
// x86 continuation CallGuest.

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

void WriteMsg(X86HybridExecutor& e, uint32_t va, const Message& m) {
    if (!va) return;
    const uint32_t words[7] = {static_cast<uint32_t>(m.hwnd), m.message, static_cast<uint32_t>(m.wparam),
                               static_cast<uint32_t>(m.lparam), static_cast<uint32_t>(e.PeekVirtualMicros() / 1000u), 0u, 0u};
    e.WriteGuestBytes(va, words, sizeof(words));
}

Message Msg(uint32_t hwnd, uint32_t message, uint32_t wparam, uint32_t lparam) {
    Message m;
    m.hwnd = hwnd;
    m.message = message;
    m.wparam = wparam;
    m.lparam = lparam;
    return m;
}

// Calls the window procedure of `hwnd` with each message in turn, then sets EAX to `result`
// (or, with result_from_last, leaves the last procedure's return value).
void SendChain(X86HybridExecutor& e, HybridCpuState& cpu, std::shared_ptr<WindowManager> wm, uint32_t hwnd,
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

void SendOne(X86HybridExecutor& e, HybridCpuState& cpu, std::shared_ptr<WindowManager> wm, const Message& m) {
    auto msgs = std::make_shared<std::vector<Message>>(std::vector<Message>{m});
    SendChain(e, cpu, wm, static_cast<uint32_t>(m.hwnd), msgs, 0, 0, true);
}

// Next message for the calling thread; host input is routed through the shared model and, once
// removed, also advances the executor's synchronized key table (GetKeyState).
bool NextMessage(X86HybridExecutor& e, WindowManager& wm, uint32_t tid, uint32_t hwnd_filter, uint32_t lo, uint32_t hi,
                 bool remove, Message& out) {
    const uint64_t filter = hwnd_filter == 0xFFFFFFFFu ? ~0ull : hwnd_filter;
    if (!wm.NextMessage(tid, filter, lo, hi, remove, e.PeekVirtualMicros(), &e.HostInput(), out)) return false;
    if (remove && out.hw) e.AdvanceSyncKeys(out.message, static_cast<uint32_t>(out.wparam), static_cast<uint32_t>(out.lparam));
    return true;
}

} // namespace

void RegisterWindowShims(X86HybridExecutor& exec) {
    auto wm = std::make_shared<WindowManager>(kFirstHwnd, kHwndStep);

    // RegisterClassA(const WNDCLASSA*): style, lpfnWndProc, cbClsExtra, cbWndExtra, hInstance,
    // hIcon, hCursor, hbrBackground, lpszMenuName, lpszClassName.
    // RegisterClassExA(const WNDCLASSEXA*): cbSize first, then the same fields (+ hIconSm).
    // Registering a name again replaces the class (what these games relied on before).
    for (bool ex : {false, true}) {
        exec.RegisterImportHandler(ex ? "RegisterClassExA" : "RegisterClassA", [wm, ex](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t p = 0;
            if (!e.Pop32(cpu, p)) return false;
            const uint32_t base = p + (ex ? 4u : 0u);
            win32wnd::WndClass c;
            uint32_t style = 0, proc = 0, extra = 0, inst = 0, cursor = 0, name = 0;
            e.ReadGuestU32(base + 0u, style);
            e.ReadGuestU32(base + 4u, proc);
            e.ReadGuestU32(base + 12u, extra);
            e.ReadGuestU32(base + 16u, inst);
            e.ReadGuestU32(base + 24u, cursor);
            e.ReadGuestU32(base + 36u, name);
            c.style = style;
            c.wndproc = proc;
            c.wnd_extra = extra;
            c.hinstance = inst;
            c.cursor = cursor;
            c.unicode = false;
            bool is_atom = false;
            const std::string n = ClassName(e, name, &is_atom);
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
    // through GWL_USERDATA, which is set after CreateWindowEx returns.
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
        w.visible = (w.style & kWsVisible) != 0;
        w.invalid = w.visible;
        const std::string title = a[2] ? e.ReadGuestCString(a[2]) : "";
        for (char ch : title) w.title.push_back(static_cast<char16_t>(static_cast<uint8_t>(ch)));
        const uint32_t hwnd = static_cast<uint32_t>(wm->CreateWindow(w));
        const std::string shown = is_atom ? "#" + cname : cname;
        std::printf("[x86 CreateWindowExA] class='%s' title='%s' style=0x%x size=%dx%d wndproc=0x%08x -> hwnd=0x%08x\n",
                    shown.c_str(), title.c_str(), w.style, w.w, w.h, static_cast<uint32_t>(w.wndproc), hwnd);
        cpu.regs[0] = hwnd;
        return true;
    });
    exec.RegisterImportHandler("DestroyWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        const bool found = wm->Exists(h);
        if (found) wm->RemoveWindow(h);
        cpu.regs[0] = found ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = wm->Exists(h) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsWindowVisible", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Window w;
        cpu.regs[0] = (wm->Snapshot(h, &w) && w.visible) ? 1u : 0u;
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
            case kGwlStyle: w.style = v; if (v & kWsVisible) w.visible = true; break;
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
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(a[0]);
            uint32_t prev = 0;
            const bool ok = w && long_get(*w, a[1], &prev);
            cpu.regs[0] = ok ? prev : 0u;
            if (ok) long_set(*w, a[1], a[2]);
        }
        if (wm->Trace()) std::fprintf(stderr, "[wnd] SetWindowLong hwnd=0x%x idx=%d val=0x%x\n", a[0], static_cast<int32_t>(a[1]), a[2]);
        return true;
    });

    // ShowWindow(hWnd, nCmdShow): returns whether the window was visible before.
    exec.RegisterImportHandler("ShowWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        const bool show = a[1] != 0u; // SW_HIDE = 0
        const bool activate = a[1] != 4u && a[1] != 7u && a[1] != 8u; // SW_SHOWNOACTIVATE/MINNOACTIVE/SHOWNA
        bool was = false;
        Window snap;
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(a[0]);
            if (!w) { cpu.regs[0] = 0u; return true; }
            was = w->visible;
            w->visible = show;
            if (show) w->style |= kWsVisible; else w->style &= ~kWsVisible;
            if (show && !was) w->invalid = true;
            snap = *w;
        }
        if (wm->Trace()) std::fprintf(stderr, "[wnd] ShowWindow hwnd=0x%x cmd=%u (was %d)\n", a[0], a[1], was);
        if (show && !was) {
            if (activate && snap.parent == 0) wm->SetActive(a[0]);
            auto msgs = std::make_shared<std::vector<Message>>(WindowManager::ShowMessages(snap, e.CurrentThreadId(), activate, true));
            SendChain(e, cpu, wm, a[0], msgs, 0, 0u, false);
        } else if (!show && was) {
            auto msgs = std::make_shared<std::vector<Message>>(std::vector<Message>{Msg(a[0], WM_SHOWWINDOW, 0u, 0u)});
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
        std::vector<Message> v;
        {
            std::lock_guard<std::mutex> lock(wm->Mutex());
            Window* w = wm->FindLocked(a[0]);
            if (!w) { cpu.regs[0] = 0u; return true; }
            const bool resized = !(a[6] & kSwpNoSize) && (w->w != static_cast<int32_t>(a[4]) || w->h != static_cast<int32_t>(a[5]));
            if (!(a[6] & kSwpNoMove)) { w->x = static_cast<int32_t>(a[2]); w->y = static_cast<int32_t>(a[3]); }
            if (!(a[6] & kSwpNoSize)) { w->w = static_cast<int32_t>(a[4]); w->h = static_cast<int32_t>(a[5]); }
            if (wm->Trace()) std::fprintf(stderr, "[wnd] SetWindowPos hwnd=0x%x %dx%d at %d,%d flags=0x%x\n", a[0], w->w, w->h, w->x, w->y, a[6]);
            if ((a[6] & kSwpShowWindow) && !w->visible) {
                w->visible = true;
                w->style |= kWsVisible;
                w->invalid = true;
                v = WindowManager::ShowMessages(*w, e.CurrentThreadId(), true, true);
            } else if ((a[6] & kSwpHideWindow) && w->visible) {
                w->visible = false;
                w->style &= ~kWsVisible;
                v.push_back(Msg(a[0], WM_SHOWWINDOW, 0u, 0u));
            } else if (resized) {
                w->invalid = w->visible;
                v.push_back(Msg(a[0], WM_SIZE, 0u, static_cast<uint32_t>(WindowManager::SizeLParam(w->w, w->h))));
            }
        }
        if (v.empty()) { cpu.regs[0] = 1u; return true; }
        SendChain(e, cpu, wm, a[0], std::make_shared<std::vector<Message>>(std::move(v)), 0, 1u, false);
        return true;
    });
    exec.RegisterImportHandler("MoveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        std::lock_guard<std::mutex> lock(wm->Mutex());
        Window* w = wm->FindLocked(a[0]);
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
            Window w;
            const bool found = wm->Snapshot(a[0], &w);
            const int32_t x = (found && !client) ? w.x : 0, y = (found && !client) ? w.y : 0;
            const int32_t cw = found ? w.w : 1024, ch = found ? w.h : 768;
            if (a[1]) {
                const int32_t r[4] = {x, y, x + cw, y + ch};
                e.WriteGuestBytes(a[1], r, sizeof(r));
            }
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
            e.WriteGuestU32(a[1] + 16u, static_cast<uint32_t>(found ? w.w : 1024));
            e.WriteGuestU32(a[1] + 20u, static_cast<uint32_t>(found ? w.h : 768));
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
            case WM_PAINT: wm->Validate(a[0]); break;
            case WM_CLOSE: if (wm->Exists(a[0])) wm->RemoveWindow(a[0]); break;
            default: break;
        }
        cpu.regs[0] = r;
        return true;
    });

    // Posting and the message loop.
    exec.RegisterImportHandler("PostMessageA", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        if (!wm->PostToWindow(e.CurrentThreadId(), Msg(a[0], a[1], a[2], a[3]))) { cpu.regs[0] = 0u; return true; }
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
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
    // SetActiveWindow / SetFocus return the previous one. State only: the WM_ACTIVATE / WM_SETFOCUS /
    // WM_KILLFOCUS notifications Windows sends are not generated (ShowWindow still sends its own).
    exec.RegisterImportHandler("SetActiveWindow", [wm](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        cpu.regs[0] = ActiveOrFirst(*wm);
        wm->SetActive(h);
        return true;
    });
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
        wm->SetActive(h);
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
