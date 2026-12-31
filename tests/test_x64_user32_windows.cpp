// x64 user32 windows, messages, input, cursor, clipboard and MessageBox (x64_shims_user32_windows)
// on the window model shared with x86 (macky/win32_window.hpp). Calls go through import
// trampolines with CallGuest, as a guest CALL reaches them; the window procedure is real x64 code
// that counts every message it gets and tail-jumps to DefWindowProcW.

#include "macky/host_cursor.hpp"
#include "macky/win32_keyboard.hpp"
#include "macky/win32_window.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <set>
#include <vector>

#include <zlib.h>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace w32 = macky::win32wnd;

namespace {

constexpr uint64_t kCode = 0x10000;
constexpr uint64_t kData = 0x20000;
constexpr uint64_t kCounters = 0x30000; // uint32 per message id < 0x1000, written by the WndProc
constexpr uint64_t kDataSize = 0x20000;
constexpr uint64_t kWndProc = kCode + 0x100;
constexpr uint32_t kTidA = X64HybridExecutor::kGuestThreadId, kTidB = 0x2008;
constexpr uint32_t WS_OVERLAPPEDWINDOW = 0x00CF0000u, WS_VISIBLE = 0x10000000u, WS_POPUP = 0x80000000u;

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::X64Windowing> win;
    uint64_t next = kData;

    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, kDataSize, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex); // registers the user32 window shims too
        win = macky::X64WindowingOf(ex);
        assert(win);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        // WndProc(hwnd, msg, wp, lp): ++counters[msg] (msg < 0x1000); msg 0x400 returns wp * 2;
        // everything else tail-jumps to DefWindowProcW.
        const uint64_t def = ex.AddImportTrampoline("user32.dll", "DefWindowProcW");
        std::vector<uint8_t> p = {0x89, 0xD0,                         // mov eax, edx
                                  0x3D, 0x00, 0x10, 0x00, 0x00,       // cmp eax, 0x1000
                                  0x73, 0x07,                         // jae +7
                                  0xFF, 0x04, 0x85};                  // inc dword [rax*4 + kCounters]
        for (int i = 0; i < 4; ++i) p.push_back(static_cast<uint8_t>(kCounters >> (8 * i)));
        const uint8_t tail[] = {0x81, 0xFA, 0x00, 0x04, 0x00, 0x00, // cmp edx, 0x400
                                0x75, 0x07,                         // jne +7
                                0x4C, 0x89, 0xC0,                   // mov rax, r8
                                0x48, 0x01, 0xC0,                   // add rax, rax
                                0xC3,                               // ret
                                0x48, 0xB8};                        // mov rax, imm64
        p.insert(p.end(), tail, tail + sizeof(tail));
        for (int i = 0; i < 8; ++i) p.push_back(static_cast<uint8_t>(def >> (8 * i)));
        p.push_back(0xFF);
        p.push_back(0xE0); // jmp rax
        assert(ex.WriteMem(kWndProc, p.data(), p.size()));
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t U(const char* fn, std::initializer_list<uint64_t> args) { return Call("user32.dll", fn, args); }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> args) { return Call("kernel32.dll", fn, args); }
    uint64_t Alloc(size_t n) {
        const uint64_t va = next;
        next += (n + 15) & ~size_t(15);
        assert(next <= kCounters);
        std::vector<uint8_t> z(n, 0);
        ex.WriteMem(va, z.data(), n);
        return va;
    }
    uint64_t W(const std::u16string& s) {
        const uint64_t va = Alloc(2 * (s.size() + 1));
        ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1));
        return va;
    }
    uint64_t A(const std::string& s) {
        const uint64_t va = Alloc(s.size() + 1);
        ex.WriteMem(va, s.c_str(), s.size() + 1);
        return va;
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    int32_t I32(uint64_t va) { return static_cast<int32_t>(R32(va)); }
    uint32_t Count(uint32_t msg) { return R32(kCounters + 4ull * msg); }
    uint32_t LastError() { return R32(X64HybridExecutor::kTebVa + 0x68); }
    std::u16string RW(uint64_t va, size_t max = 512) {
        std::u16string s;
        for (size_t i = 0; i < max; ++i) {
            char16_t c = 0;
            ex.ReadMem(va + 2 * i, &c, 2);
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }
    // The calling guest thread is TEB.ClientId.UniqueThread (what GetCurrentThreadId reports).
    void AsThread(uint32_t tid) { assert(ex.WriteU64(X64HybridExecutor::kTebVa + 0x48, tid)); }

    uint64_t RegisterClass(const std::u16string& name, uint32_t style = 0) {
        const uint64_t wc = Alloc(80);
        ex.WriteU32(wc, 80);
        ex.WriteU32(wc + 4, style);
        ex.WriteU64(wc + 8, kWndProc);
        ex.WriteU32(wc + 20, 16); // cbWndExtra
        ex.WriteU64(wc + 40, U("LoadCursorW", {0, 0x7F00})); // IDC_ARROW
        ex.WriteU64(wc + 64, W(name));
        return U("RegisterClassExW", {wc});
    }
    uint64_t Create(const std::u16string& cls, const std::u16string& title, uint32_t style, int32_t x, int32_t y,
                    int32_t cx, int32_t cy) {
        return U("CreateWindowExW", {0, W(cls), W(title), style, static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                                     static_cast<uint32_t>(cx), static_cast<uint32_t>(cy), 0, 0, 0, 0});
    }
    // PeekMessageW(PM_REMOVE) into a MSG; false when the queue is empty.
    bool Peek(uint64_t msg, uint64_t hwnd = 0, uint32_t remove = 1) { return U("PeekMessageW", {msg, hwnd, 0, 0, remove}) != 0; }
};

// ---- window creation, the WndProc and the message loop -------------------------------------------

void TestWindowLifecycle() {
    Guest g;
    struct HostLog { int created = 0, shown = 0, moved = 0, destroyed = 0; uint64_t hwnd = 0; std::string title; } host;
    w32::HostWindowHooks hooks;
    hooks.create = [&](const w32::HostWindowDesc& d) {
        ++host.created;
        host.hwnd = d.hwnd;
        host.title = d.title_utf8;
        assert(d.width == 800 && d.height == 600 && d.client_width == 792 && d.client_height == 569);
        return reinterpret_cast<void*>(0xCA11AB1Eull); // the CAMetalLayer the swap chain gets
    };
    hooks.show = [&](uint64_t, bool v) { host.shown += v ? 1 : -1; };
    hooks.move = [&](uint64_t, int32_t, int32_t, int32_t w, int32_t h, int32_t, int32_t) { ++host.moved; assert(w == 1024 && h == 768); };
    hooks.destroy = [&](uint64_t) { ++host.destroyed; };
    g.win->SetHost(hooks);

    const uint64_t atom = g.RegisterClass(u"AoMClass");
    assert(atom >= 0xC000);
    assert(g.RegisterClass(u"aomclass") == 0 && g.LastError() == 1410); // ERROR_CLASS_ALREADY_EXISTS (names are case-insensitive)
    assert(g.Create(u"NoSuchClass", u"x", 0, 0, 0, 10, 10) == 0 && g.LastError() == 1407);

    const uint64_t hwnd = g.Create(u"AoMClass", u"Age of Mythology: Retold", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 50, 800, 600);
    assert(hwnd == macky::X64Windowing::kFirstHwnd);
    // Creation: WM_NCCREATE, WM_CREATE, WM_SIZE, WM_MOVE, then the WS_VISIBLE show and activation.
    assert(g.Count(w32::WM_NCCREATE) == 1 && g.Count(w32::WM_CREATE) == 1);
    assert(g.Count(w32::WM_SIZE) == 1 && g.Count(w32::WM_MOVE) == 1);
    assert(g.Count(w32::WM_SHOWWINDOW) == 1 && g.Count(w32::WM_ACTIVATE) == 1 && g.Count(w32::WM_SETFOCUS) == 1);
    assert(host.created == 1 && host.hwnd == hwnd && host.title == "Age of Mythology: Retold" && host.shown == 1);
    assert(g.win->LayerForHwnd(hwnd) == reinterpret_cast<void*>(0xCA11AB1Eull));
    assert(g.U("IsWindow", {hwnd}) == 1 && g.U("IsWindowUnicode", {hwnd}) == 1);
    assert(g.U("GetActiveWindow", {}) == hwnd && g.U("GetFocus", {}) == hwnd && g.U("GetForegroundWindow", {}) == hwnd);

    // Rectangles: the frame of WS_OVERLAPPEDWINDOW (4 px, 23 px caption, SM_CYCAPTION) is outside the client area.
    const uint64_t rc = g.Alloc(16);
    assert(g.U("GetWindowRect", {hwnd, rc}) == 1 && g.I32(rc) == 100 && g.I32(rc + 4) == 50 && g.I32(rc + 8) == 900);
    assert(g.U("GetClientRect", {hwnd, rc}) == 1 && g.I32(rc) == 0 && g.I32(rc + 8) == 792 && g.I32(rc + 12) == 569);
    const uint64_t pt = g.Alloc(8);
    g.ex.WriteU32(pt, 0);
    g.ex.WriteU32(pt + 4, 0);
    assert(g.U("ClientToScreen", {hwnd, pt}) == 1 && g.I32(pt) == 104 && g.I32(pt + 4) == 77);

    // Title through WM_GETTEXT / WM_SETTEXT handled by DefWindowProcW.
    const uint64_t buf = g.Alloc(128);
    assert(g.U("GetWindowTextW", {hwnd, buf, 64}) == 24 && g.RW(buf) == u"Age of Mythology: Retold");
    assert(g.U("GetWindowTextW", {hwnd, buf, 4}) == 3 && g.RW(buf) == u"Age");
    assert(g.U("SetWindowTextW", {hwnd, g.W(u"AoM")}) == 1 && g.Count(w32::WM_SETTEXT) == 1);

    // Window longs: user data, the extra bytes of cbWndExtra, the style.
    assert(g.U("SetWindowLongPtrW", {hwnd, static_cast<uint64_t>(-21), 0x123456789ull}) == 0);
    assert(g.U("GetWindowLongPtrW", {hwnd, static_cast<uint64_t>(-21)}) == 0x123456789ull);
    assert(g.U("SetWindowLongPtrW", {hwnd, 8, 0xABCDEF0011ull}) == 0 && g.U("GetWindowLongPtrW", {hwnd, 8}) == 0xABCDEF0011ull);
    assert(g.U("GetWindowLongPtrW", {hwnd, 12}) == 0 && g.LastError() == 1413); // past cbWndExtra
    assert(g.U("GetWindowLongW", {hwnd, static_cast<uint64_t>(-16)}) == (WS_OVERLAPPEDWINDOW | WS_VISIBLE));
    assert(g.U("GetWindowLongPtrW", {hwnd, static_cast<uint64_t>(-4)}) == kWndProc);

    // Message loop: the invalid visible window gets WM_PAINT, DefWindowProcW validates it.
    const uint64_t msg = g.Alloc(48);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_PAINT && g.R64(msg) == hwnd);
    g.U("DispatchMessageW", {msg});
    assert(g.Count(w32::WM_PAINT) == 1);
    assert(!g.Peek(msg));
    // Posted message: PeekMessage + DispatchMessage reach the procedure and return its result.
    assert(g.U("PostMessageW", {hwnd, 0x400, 7, 0x55}) == 1);
    assert(g.Peek(msg, 0, 0) && g.R32(msg + 8) == 0x400); // PM_NOREMOVE leaves it queued
    assert(g.Peek(msg) && g.R64(msg + 16) == 7 && g.R64(msg + 24) == 0x55);
    assert(g.U("DispatchMessageW", {msg}) == 14 && g.Count(0x400) == 1);
    assert(g.U("SendMessageW", {hwnd, 0x400, 21, 0}) == 42 && g.Count(0x400) == 2);
    // InvalidateRect + UpdateWindow: WM_PAINT sent at once.
    assert(g.U("InvalidateRect", {hwnd, 0, 1}) == 1 && g.U("UpdateWindow", {hwnd}) == 1 && g.Count(w32::WM_PAINT) == 2);
    // SetWindowPos resizes: WM_SIZE with the new client size, the host window follows.
    assert(g.U("SetWindowPos", {hwnd, 0, 0, 0, 1024, 768, w32::SWP_NOMOVE | w32::SWP_NOZORDER}) == 1);
    assert(g.Count(w32::WM_SIZE) == 2 && host.moved == 1);
    assert(g.U("GetClientRect", {hwnd, rc}) == 1 && g.I32(rc + 8) == 1016 && g.I32(rc + 12) == 737);
    // The player resizes the host window: the guest hears of it in its message loop, once and with the last size, and the
    // host is not asked to move.
    g.win->ResizeClient(hwnd, 1500, 700);
    g.win->ResizeClient(hwnd, 1600, 800);
    assert(g.Count(w32::WM_SIZE) == 2);
    g.Peek(msg);
    assert(g.Count(w32::WM_SIZE) == 3 && g.Count(w32::WM_ENTERSIZEMOVE) == 1 && g.Count(w32::WM_EXITSIZEMOVE) == 1);
    assert(host.moved == 1 && g.U("GetClientRect", {hwnd, rc}) == 1 && g.I32(rc + 8) == 1600 && g.I32(rc + 12) == 800);
    g.win->ResizeClient(hwnd, 1600, 800);   // the size it has
    g.Peek(msg);
    assert(g.Count(w32::WM_SIZE) == 3);

    // A child window, destroyed with its parent.
    const uint64_t child = g.U("CreateWindowExW", {0, g.W(u"AoMClass"), 0, w32::WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, 1, 0, 0});
    assert(child && g.U("IsChild", {hwnd, child}) == 1 && host.created == 1); // only top-level windows reach the host
    assert(g.U("FindWindowW", {g.W(u"aomclass"), 0}) == hwnd);
    assert(g.U("FindWindowW", {0, g.W(u"AoM")}) == hwnd);

    // WM_CLOSE -> DefWindowProcW -> DestroyWindow: WM_DESTROY / WM_NCDESTROY for both windows.
    assert(g.U("SendMessageW", {hwnd, w32::WM_CLOSE, 0, 0}) == 0);
    assert(g.Count(w32::WM_DESTROY) == 2 && g.Count(w32::WM_NCDESTROY) == 2);
    assert(g.U("IsWindow", {hwnd}) == 0 && g.U("IsWindow", {child}) == 0 && host.destroyed == 1 && host.shown == 0);
    assert(g.win->LayerForHwnd(hwnd) == nullptr);

    // PostQuitMessage: GetMessageW returns 0 with WM_QUIT and its exit code.
    g.U("PostQuitMessage", {3});
    assert(g.U("GetMessageW", {msg, 0, 0, 0}) == 0 && g.R32(msg + 8) == w32::WM_QUIT && g.R64(msg + 16) == 3);
    std::puts("[test_x64_user32_windows] window lifecycle, WndProc and message loop OK");
}

// ---- per-thread queues -----------------------------------------------------------------------------

void TestThreadQueues() {
    Guest g;
    g.RegisterClass(u"Q");
    const uint64_t msg = g.Alloc(48);
    g.AsThread(kTidA);
    const uint64_t hwnd = g.Create(u"Q", u"A", WS_POPUP | WS_VISIBLE, 0, 0, 320, 200);
    assert(hwnd);
    // Thread B gets its queue with its first PeekMessage and sees nothing of thread A's window.
    g.AsThread(kTidB);
    assert(!g.Peek(msg, 0, 0));
    // A posts to B by id; an unknown thread fails with ERROR_INVALID_THREAD_ID.
    g.AsThread(kTidA);
    assert(g.U("PostThreadMessageW", {kTidB, 0x401, 1, 2}) == 1);
    assert(g.U("PostThreadMessageW", {0x7777, 0x401, 1, 2}) == 0 && g.LastError() == 1444);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_PAINT); // A only has its own WM_PAINT
    g.U("DispatchMessageW", {msg});
    assert(!g.Peek(msg));
    g.AsThread(kTidB);
    assert(g.Peek(msg) && g.R32(msg + 8) == 0x401 && g.R64(msg) == 0 && g.R64(msg + 16) == 1 && g.R64(msg + 24) == 2);
    assert(!g.Peek(msg));
    // PostMessage from B to A's window lands in A's queue.
    assert(g.U("PostMessageW", {hwnd, 0x402, 0, 0}) == 1 && !g.Peek(msg));
    // SendMessage from B to A's window is delivered on A, inside A's next PeekMessage. Without
    // concurrent host threads the sender cannot wait: it gets 0.
    assert(g.U("SendMessageW", {hwnd, 0x400, 5, 0}) == 0 && g.Count(0x400) == 0);
    g.AsThread(kTidA);
    assert(g.Peek(msg) && g.R32(msg + 8) == 0x402); // the sent message ran first
    assert(g.Count(0x400) == 1);
    // Each thread has its own WM_QUIT.
    g.U("PostQuitMessage", {9});
    g.AsThread(kTidB);
    assert(!g.Peek(msg));
    g.AsThread(kTidA);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_QUIT && g.R64(msg + 16) == 9);

    // The model itself with two native threads: a cross-thread send waits for the owner's answer.
    w32::WindowManager wm;
    w32::Window win;
    win.owner_tid = 1;
    const uint64_t h = wm.CreateWindow(win);
    std::atomic<bool> stop{false};
    std::thread owner([&] {
        while (!stop.load()) {
            if (auto s = wm.TakeSent(1)) s->Complete(s->msg.wparam + 1000);
            w32::Message m;
            if (wm.NextMessage(1, 0, 0, 0, true, 0, nullptr, m) && m.message == 0x405) stop = true;
            else wm.WaitForWork(1, 5);
        }
    });
    w32::Message m;
    m.hwnd = h;
    m.message = 0x400;
    m.wparam = 7;
    uint64_t r = 0;
    assert(wm.QueueSent(wm.OwnerThread(h), m)->Wait(5000, &r) && r == 1007);
    m.message = 0x405;
    assert(wm.PostToThread(1, m, false));
    owner.join();
    std::puts("[test_x64_user32_windows] per-thread queues, PostThreadMessage, cross-thread SendMessage OK");
}

// ---- input from the host ---------------------------------------------------------------------------

void TestInput() {
    using namespace macky::win32kbd;
    Guest g;
    g.RegisterClass(u"In");
    const uint64_t hwnd = g.Create(u"In", u"in", WS_POPUP | WS_VISIBLE, 200, 100, 640, 480);
    const uint64_t msg = g.Alloc(48);
    while (g.Peek(msg)) g.U("DispatchMessageW", {msg}); // WM_PAINT

    // Key down 'A' and Caps Lock on: the async state at once, GetKeyState once the message is read.
    g.win->input.Post(WM_KEYDOWN, 'A', MakeKeyLParam(1, 0x1E, false, false, false, false));
    g.win->SetKeyToggle(VK_CAPITAL, true);
    assert((g.U("GetAsyncKeyState", {'A'}) & 0x8000) != 0);
    assert((g.U("GetKeyState", {'A'}) & 0x8000) == 0);
    assert((g.U("GetKeyState", {VK_CAPITAL}) & 1) == 1);
    assert(g.Peek(msg) && g.R32(msg + 8) == WM_KEYDOWN && g.R64(msg) == hwnd && g.R64(msg + 16) == 'A');
    assert(g.U("TranslateMessage", {msg}) == 1);
    g.U("DispatchMessageW", {msg});
    assert(g.Count(WM_KEYDOWN) == 1);
    assert((g.U("GetKeyState", {'A'}) & 0x8000) != 0);
    // Another guest thread has its own synchronized state (nothing retrieved there).
    g.AsThread(kTidB);
    assert((g.U("GetKeyState", {'A'}) & 0x8000) == 0 && (g.U("GetKeyState", {VK_CAPITAL}) & 1) == 1);
    g.AsThread(kTidA);

    // Mouse: client coordinates in lParam; GetCursorPos reports the screen point.
    g.win->input.Post(w32::WM_MOUSEMOVE, 0, w32::WindowManager::SizeLParam(10, 20));
    g.win->input.Post(w32::WM_LBUTTONDOWN, 1, w32::WindowManager::SizeLParam(10, 20));
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_MOUSEMOVE && g.I32(msg + 36) == 210 && g.I32(msg + 40) == 120);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_LBUTTONDOWN);
    assert((g.U("GetKeyState", {VK_LBUTTON}) & 0x8000) != 0);
    // Each mouse message taken off the queue was hit-tested and let the window pick its cursor first (the class
    // cursor through DefWindowProc, HTCLIENT).
    assert(g.Count(w32::WM_NCHITTEST) == 2 && g.Count(w32::WM_SETCURSOR) == 2);
    assert(g.win->cursor.Current() == g.U("LoadCursorW", {0, 0x7F00}));
    // A wheel message does not; nor does any mouse message while a window has the capture.
    g.win->input.Post(w32::WM_MOUSEWHEEL, 120u << 16, w32::WindowManager::SizeLParam(10, 20));
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_MOUSEWHEEL && g.Count(w32::WM_SETCURSOR) == 2);
    g.U("SetCapture", {hwnd});
    g.win->input.Post(w32::WM_MOUSEMOVE, 0, w32::WindowManager::SizeLParam(11, 20));
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_MOUSEMOVE && g.Count(w32::WM_SETCURSOR) == 2);
    g.U("ReleaseCapture", {});
    g.U("SetCursor", {0});
    // PM_NOREMOVE leaves it for later: the cursor messages go with the removal, once.
    g.win->input.Post(w32::WM_LBUTTONUP, 0, w32::WindowManager::SizeLParam(10, 20));
    assert(g.Peek(msg, 0, 0) && g.Count(w32::WM_SETCURSOR) == 2);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_LBUTTONUP && g.Count(w32::WM_SETCURSOR) == 3);
    const uint64_t pt = g.Alloc(8);
    assert(g.U("GetCursorPos", {pt}) == 1 && g.I32(pt) == 210 && g.I32(pt + 4) == 120);
    // SetCursorPos / ClipCursor go to the host; the clip rectangle bounds the position.
    int warps = 0, clips = 0;
    w32::HostWindowHooks hooks;
    hooks.set_cursor_pos = [&](int32_t x, int32_t y) { ++warps; assert(x == 300 && y == 150); };
    hooks.clip_cursor = [&](bool on, int32_t, int32_t, int32_t, int32_t) { clips += on ? 1 : -1; };
    g.win->SetHost(hooks);
    const uint64_t rc = g.Alloc(16);
    const int32_t clip[4] = {200, 100, 840, 580};
    g.ex.WriteMem(rc, clip, 16);
    assert(g.U("ClipCursor", {rc}) == 1 && clips == 1);
    assert(g.U("SetCursorPos", {300, 150}) == 1 && warps == 1);
    g.win->input.SetCursorPos(5000, 5000);
    assert(g.U("GetCursorPos", {pt}) == 1 && g.I32(pt) == 839 && g.I32(pt + 4) == 579);
    assert(g.U("ClipCursor", {0}) == 1 && clips == 0);

    // Capture: mouse input goes to the capture window.
    assert(g.U("SetCapture", {hwnd}) == 0 && g.U("GetCapture", {}) == hwnd);
    assert(g.U("ReleaseCapture", {}) == 1 && g.U("GetCapture", {}) == 0 && g.Count(w32::WM_CAPTURECHANGED) == 2);

    // WM_MOUSELEAVE only while TrackMouseEvent(TME_LEAVE) asked for it, once.
    g.win->input.Post(w32::WM_MOUSELEAVE, 0, 0);
    assert(!g.Peek(msg));
    const uint64_t tme = g.Alloc(24);
    g.ex.WriteU32(tme, 24);
    g.ex.WriteU32(tme + 4, 2); // TME_LEAVE
    g.ex.WriteU64(tme + 8, hwnd);
    assert(g.U("TrackMouseEvent", {tme}) == 1);
    g.win->input.Post(w32::WM_MOUSELEAVE, 0, 0);
    g.win->input.Post(w32::WM_MOUSELEAVE, 0, 0);
    assert(g.Peek(msg) && g.R32(msg + 8) == w32::WM_MOUSELEAVE && !g.Peek(msg));

    // Layout helpers (US layout, win32_keyboard).
    assert(g.U("MapVirtualKeyW", {'A', 0}) == 0x1E && g.U("MapVirtualKeyA", {0x1E, 1}) == 'A');
    const uint64_t name = g.Alloc(64);
    assert(g.U("GetKeyNameTextW", {0x001E0001, name, 32}) == 1 && g.RW(name) == u"A");
    assert(g.U("GetKeyNameTextW", {0x011D0001, name, 32}) == 10 && g.RW(name) == u"Right Ctrl");
    assert(g.U("GetKeyboardLayout", {0}) == 0x04090409u);
    assert(g.U("GetKeyboardLayoutList", {0, 0}) == 1);

    // SendInput (INPUT_KEYBOARD, 40 bytes): the same path as the host's keys.
    const uint64_t in = g.Alloc(80);
    g.ex.WriteU32(in, 1);
    g.ex.WriteMem(in + 8, "\x42\x00", 2); // wVk 'B'
    g.ex.WriteU32(in + 40, 1);
    g.ex.WriteMem(in + 48, "\x42\x00", 2);
    g.ex.WriteU32(in + 52, 2); // KEYEVENTF_KEYUP
    assert(g.U("SendInput", {1, in, 40}) == 1 && (g.U("GetAsyncKeyState", {'B'}) & 0x8000) != 0);
    assert(g.U("SendInput", {1, in + 40, 40}) == 1 && (g.U("GetAsyncKeyState", {'B'}) & 0x8000) == 0);
    assert(g.Peek(msg) && g.R32(msg + 8) == WM_KEYDOWN && g.R64(msg + 16) == 'B');
    assert(g.Peek(msg) && g.R32(msg + 8) == WM_KEYUP);
    std::puts("[test_x64_user32_windows] host keys and mouse, cursor position, capture, TrackMouseEvent OK");
}

// The second press of a double click is WM_xBUTTONDBLCLK, only for a class with CS_DBLCLKS (Age of Mythology: Retold
// selects every unit of a type with it).
void TestDoubleClick() {
    using namespace macky::win32kbd;
    for (const bool dbl : {true, false}) {
        Guest g;
        g.RegisterClass(u"Dbl", dbl ? w32::CS_DBLCLKS : 0);
        g.Create(u"Dbl", u"dbl", WS_POPUP | WS_VISIBLE, 200, 100, 640, 480);
        const uint64_t msg = g.Alloc(48);
        while (g.Peek(msg)) g.U("DispatchMessageW", {msg});
        auto click = [&](int x, int y, uint32_t down) { // the message the press arrives as
            g.win->input.Post(down, 1, w32::WindowManager::SizeLParam(x, y));
            g.win->input.Post(down + 1, 0, w32::WindowManager::SizeLParam(x, y));
            assert(g.Peek(msg));
            const uint32_t got = g.R32(msg + 8);
            assert((g.U("GetKeyState", {static_cast<uint64_t>(down == w32::WM_LBUTTONDOWN ? VK_LBUTTON : VK_RBUTTON)}) & 0x8000) != 0);
            assert(g.Peek(msg) && g.R32(msg + 8) == down + 1);
            return got;
        };
        const uint32_t second = dbl ? w32::WM_LBUTTONDBLCLK : w32::WM_LBUTTONDOWN;
        assert(click(50, 50, w32::WM_LBUTTONDOWN) == w32::WM_LBUTTONDOWN);
        assert(click(53, 48, w32::WM_LBUTTONDOWN) == second);
        assert(click(53, 48, w32::WM_LBUTTONDOWN) == w32::WM_LBUTTONDOWN);  // third press: a new pair starts
        assert(click(90, 48, w32::WM_LBUTTONDOWN) == w32::WM_LBUTTONDOWN);  // too far
        assert(click(90, 48, w32::WM_RBUTTONDOWN) == w32::WM_RBUTTONDOWN);  // another button
        assert(click(90, 48, w32::WM_RBUTTONDOWN) == (dbl ? w32::WM_RBUTTONDBLCLK : w32::WM_RBUTTONDOWN));
        assert(click(90, 48, w32::WM_LBUTTONDOWN) == w32::WM_LBUTTONDOWN);
        std::this_thread::sleep_for(std::chrono::milliseconds(w32::kDoubleClickMs + 50));
        assert(click(90, 48, w32::WM_LBUTTONDOWN) == w32::WM_LBUTTONDOWN);  // too late
    }
    std::puts("[test_x64_user32_windows] double click OK");
}

// ---- cursor shapes ---------------------------------------------------------------------------------

void TestCursor() {
    Guest g;
    const uint64_t hand = g.U("LoadCursorW", {0, 0x7F89}); // IDC_HAND
    assert(hand);
    assert(g.U("LoadCursorW", {0, 0x1234}) == 0);
    const uint64_t prev = g.U("SetCursor", {hand});
    assert(prev == g.U("LoadCursorW", {0, 0x7F00})); // the arrow before
    assert(!macky::GetHostCursor().custom && macky::GetHostCursor().system_id == 0x7F89);
    assert(static_cast<int32_t>(g.U("ShowCursor", {0})) == -1);
    assert(static_cast<int32_t>(g.U("ShowCursor", {1})) == 0);

    // CreateIconFromResourceEx: a 2x2 32-bpp cursor resource (hotspot words + DIB, height = 2 * 2).
    std::vector<uint8_t> res = {1, 0, 1, 0};
    const uint32_t bih[10] = {40, 2, 4, 0x00200001u, 0, 0, 0, 0, 0, 0}; // biPlanes 1, biBitCount 32
    res.insert(res.end(), reinterpret_cast<const uint8_t*>(bih), reinterpret_cast<const uint8_t*>(bih) + 40);
    for (int i = 0; i < 4; ++i) { res.push_back(0x10); res.push_back(0x20); res.push_back(0x30); res.push_back(0xFF); }
    for (int i = 0; i < 8; ++i) res.push_back(0); // AND mask: 2 rows of 4 bytes
    const uint64_t bits = g.Alloc(res.size());
    g.ex.WriteMem(bits, res.data(), res.size());
    const uint64_t cur = g.U("CreateIconFromResourceEx", {bits, res.size(), 0, 0x30000, 0, 0, 0});
    assert(cur);
    g.U("SetCursor", {cur});
    const macky::HostCursorState s = macky::GetHostCursor();
    assert(s.custom && s.image.width == 2 && s.image.height == 2 && s.image.hot_x == 1 && s.visible);
    assert(g.U("DestroyCursor", {cur}) == 0);  // the cursor in use cannot be destroyed
    g.U("SetCursor", {hand});
    assert(g.U("DestroyCursor", {cur}) == 1);
    std::puts("[test_x64_user32_windows] cursor shapes OK");
}

// ---- clipboard round trip ---------------------------------------------------------------------------

void TestClipboard() {
    Guest g;
    std::u16string board = u"del Mac";
    w32::HostWindowHooks hooks; // memory pasteboard: the test never touches the user's clipboard
    hooks.get_clipboard_text = [&](std::u16string* out) { *out = board; return true; };
    hooks.set_clipboard_text = [&](const std::u16string& t) { board = t; return true; };
    g.win->SetHost(hooks);
    g.RegisterClass(u"C");
    const uint64_t hwnd = g.Create(u"C", u"c", WS_POPUP, 0, 0, 10, 10);

    assert(g.U("GetClipboardData", {13}) == 0 && g.LastError() == 1418); // not open
    assert(g.U("OpenClipboard", {hwnd}) == 1);
    assert(g.U("IsClipboardFormatAvailable", {13}) == 1);
    const uint64_t h = g.U("GetClipboardData", {13});
    assert(h && g.RW(g.K("GlobalLock", {h})) == u"del Mac");
    // Guest -> host: GlobalAlloc + SetClipboardData(CF_UNICODETEXT).
    const std::u16string text = u"Hola ñandú €";
    assert(g.U("EmptyClipboard", {}) == 1);
    const uint64_t mem = g.K("GlobalAlloc", {0x2, 2 * (text.size() + 1)}); // GMEM_MOVEABLE
    const uint64_t p = g.K("GlobalLock", {mem});
    assert(p && g.ex.WriteMem(p, text.c_str(), 2 * (text.size() + 1)));
    g.K("GlobalUnlock", {mem});
    assert(g.U("SetClipboardData", {13, mem}) == mem);
    assert(g.U("CloseClipboard", {}) == 1);
    assert(board == text);
    // Back, also as CF_TEXT (cp1252: ñ = 0xF1, € = 0x80).
    assert(g.U("OpenClipboard", {hwnd}) == 1);
    assert(g.RW(g.U("GetClipboardData", {13})) == text);
    const uint64_t a = g.U("GetClipboardData", {1});
    uint8_t bytes[16] = {};
    g.ex.ReadMem(a, bytes, 13);
    assert(std::memcmp(bytes, "Hola \xF1" "and\xFA" " \x80", 13) == 0);
    // Another thread cannot open it while this one has it.
    g.AsThread(kTidB);
    assert(g.U("OpenClipboard", {0}) == 0);
    g.AsThread(kTidA);
    assert(g.U("CloseClipboard", {}) == 1 && g.U("CloseClipboard", {}) == 0);
    std::puts("[test_x64_user32_windows] clipboard round trip OK");
}

// ---- clipboard viewer chain ----------------------------------------------------------------------

void TestClipboardViewerChain() {
    Guest g;
    w32::UsePrivateHostPasteboard(true);
    std::u16string board = u"antes";
    int64_t count = 1;
    w32::HostWindowHooks hooks; // memory pasteboard with a change counter: another app copies by bumping it
    hooks.get_clipboard_text = [&](std::u16string* out) { *out = board; return true; };
    hooks.set_clipboard_text = [&](const std::u16string& t) { board = t; ++count; return true; };
    hooks.clipboard_change_count = [&] { return count; };
    g.win->SetHost(hooks);
    g.win->clipboard.SetHostPollIntervalMs(0);
    g.RegisterClass(u"V");
    const uint64_t viewer = g.Create(u"V", u"v", WS_POPUP, 0, 0, 10, 10);
    const uint64_t msg = g.Alloc(48);
    auto drawn = [&] { // WM_DRAWCLIPBOARD (0x308) messages waiting for the viewer
        uint32_t n = 0;
        while (g.Peek(msg, viewer, 1)) { assert(g.R32(msg + 8) == 0x308); ++n; }
        return n;
    };
    assert(g.U("SetClipboardViewer", {viewer}) == 0); // first of the chain
    assert(drawn() == 1);                              // registration notifies
    assert(drawn() == 0);                              // the poll took the baseline: nothing more
    ++count; board = u"desde el Mac";                  // another Mac app copies
    assert(drawn() == 1);                              // heard exactly once
    assert(drawn() == 0);
    // The guest's own copy reaches the viewer at CloseClipboard, not a second time through the poll.
    assert(g.U("OpenClipboard", {viewer}) == 1 && g.U("EmptyClipboard", {}) == 1);
    assert(g.U("CloseClipboard", {}) == 1);
    assert(drawn() == 1);
    assert(drawn() == 0);
    assert(g.U("ChangeClipboardChain", {viewer, 0}) == 1);
    ++count;
    assert(drawn() == 0);                              // no viewer, nothing posted
    assert(g.U("ChangeClipboardChain", {viewer, 0}) == 0);
    w32::UsePrivateHostPasteboard(false);
    std::puts("[test_x64_user32_windows] clipboard viewer chain OK");
}

// ---- MessageBox, window station, accounts ---------------------------------------------------------

void TestMessageBoxAndSecurity() {
    Guest g;
    setenv("MACKY_MSGBOX", "no", 1); // test mode: no UI, answer "No" where it exists
    assert(g.U("MessageBoxW", {0, g.W(u"¿Salir?"), g.W(u"AoM"), 4 /*MB_YESNO*/}) == 7);     // IDNO
    assert(g.U("MessageBoxA", {0, g.A("Error"), g.A("AoM"), 0 /*MB_OK*/}) == 1);          // IDOK
    unsetenv("MACKY_MSGBOX");

    // Window station: the interactive "WinSta0".
    const uint64_t ws = g.U("GetProcessWindowStation", {});
    const uint64_t buf = g.Alloc(64), need = g.Alloc(4);
    assert(ws && g.U("GetUserObjectInformationW", {ws, 2, buf, 4, need}) == 0 && g.R32(need) == 16 && g.LastError() == 122);
    assert(g.U("GetUserObjectInformationW", {ws, 2, buf, 64, need}) == 1 && g.RW(buf) == u"WinSta0");
    assert(g.U("GetUserObjectInformationW", {ws, 1, buf, 64, need}) == 1 && g.R32(buf + 8) == 1); // WSF_VISIBLE

    // LookupAccountNameW: size probe, then the SID and domain of the local user.
    const uint64_t cb = g.Alloc(4), cch = g.Alloc(4), sid = g.Alloc(64), dom = g.Alloc(64), use = g.Alloc(4);
    assert(g.Call("advapi32.dll", "LookupAccountNameW", {0, g.W(u"macky"), 0, cb, 0, cch, use}) == 0);
    assert(g.LastError() == 122 && g.R32(cb) == 28 && g.R32(cch) == 10);
    assert(g.Call("advapi32.dll", "LookupAccountNameW", {0, g.W(u"MACKY"), sid, cb, dom, cch, use}) == 1);
    assert(g.RW(dom) == u"MACKY-MAC" && g.R32(use) == 1);
    assert(g.Call("advapi32.dll", "LookupAccountNameW", {0, g.W(u"otro"), sid, cb, dom, cch, use}) == 0 && g.LastError() == 1332);
    const uint64_t out = g.Alloc(8);
    assert(g.Call("advapi32.dll", "ConvertSidToStringSidW", {sid, out}) == 1);
    assert(g.RW(g.R64(out)) == u"S-1-5-21-0-0-0-1000");
    assert(g.K("LocalFree", {g.R64(out)}) == 0);

    // SystemParametersInfoW(SPI_GETWORKAREA) and the accessibility shortcuts games turn off.
    const uint64_t rc = g.Alloc(24);
    assert(g.U("SystemParametersInfoW", {0x30, 0, rc, 0}) == 1 && g.I32(rc + 8) > g.I32(rc));
    g.ex.WriteU32(rc, 8);
    assert(g.U("SystemParametersInfoW", {0x3A, 8, rc, 0}) == 1 && (g.R32(rc + 4) & 4) != 0); // SKF_HOTKEYACTIVE
    g.ex.WriteU32(rc + 4, 2);
    assert(g.U("SystemParametersInfoW", {0x3B, 8, rc, 0}) == 1);
    g.ex.WriteU32(rc + 4, 0);
    assert(g.U("SystemParametersInfoW", {0x3A, 8, rc, 0}) == 1 && g.R32(rc + 4) == 2);
    std::puts("[test_x64_user32_windows] MessageBox, window station, LookupAccountNameW / ConvertSidToStringSidW OK");
}

// ---- window queries: the family the anti-tamper's window-scanning thread resolves by name hash ---------

// GetShellWindow / GetWindowThreadProcessId / IsWindowVisible / GetParent / GetAncestor / GetWindow / IsWindowEnabled / IsZoomed /
// GetWindowText(Length)A/W / CallWindowProcA/W. The first one (hash 0x5baf20486d6dc273) was the NULL call that stopped AoMRT_s.exe.
void TestWindowQueries() {
    Guest g;
    g.RegisterClass(u"WQ");
    g.AsThread(kTidA);
    // The shell window is a window of another process (explorer); the desktop too.
    const uint64_t shell = g.U("GetShellWindow", {});
    assert(shell == macky::X64Windowing::kShellHwnd && shell != macky::X64Windowing::kDesktopHwnd);
    const uint64_t pid = g.Alloc(8);
    g.ex.WriteU32(pid, 0xDEAD);
    const uint32_t shell_tid = static_cast<uint32_t>(g.U("GetWindowThreadProcessId", {shell, pid}));
    assert(shell_tid == macky::X64Windowing::kShellThreadId && g.R32(pid) == macky::X64Windowing::kShellProcessId);
    assert(g.R32(pid) != X64HybridExecutor::kGuestProcessId);
    assert(static_cast<uint32_t>(g.U("GetWindowThreadProcessId", {macky::X64Windowing::kDesktopHwnd, 0})) == shell_tid); // NULL pid is allowed
    assert(g.U("IsWindowVisible", {shell}) == 1 && g.U("GetParent", {shell}) == 0);

    // A top-level visible window, a visible child, a hidden child and a popup owned by the top-level.
    const uint64_t top = g.Create(u"WQ", u"Top level", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 10, 10, 400, 300);
    assert(top);
    auto child = [&](uint32_t style, uint64_t parent) {
        return g.U("CreateWindowExW", {0, g.W(u"WQ"), g.W(u"kid"), style, 0, 0, 10, 10, parent, 1, 0, 0});
    };
    const uint64_t kid = child(w32::WS_CHILD | WS_VISIBLE, top), hidden = child(w32::WS_CHILD, top);
    const uint64_t popup = g.U("CreateWindowExW", {0, g.W(u"WQ"), g.W(u"pop"), WS_POPUP, 0, 0, 50, 50, top, 0, 0, 0});
    assert(kid && hidden && popup);

    // GetWindowThreadProcessId: the creating thread, the guest process; an invalid handle returns 0 and keeps *pid.
    g.ex.WriteU32(pid, 0xDEAD);
    assert(static_cast<uint32_t>(g.U("GetWindowThreadProcessId", {top, pid})) == kTidA && g.R32(pid) == X64HybridExecutor::kGuestProcessId);
    g.ex.WriteU32(pid, 0xDEAD);
    assert(g.U("GetWindowThreadProcessId", {0x99990, pid}) == 0 && g.R32(pid) == 0xDEAD && g.LastError() == 1400);

    // IsWindowVisible: WS_VISIBLE on the window and all its ancestors.
    assert(g.U("IsWindowVisible", {top}) == 1 && g.U("IsWindowVisible", {kid}) == 1);
    assert(g.U("IsWindowVisible", {hidden}) == 0 && g.U("IsWindowVisible", {popup}) == 0 && g.U("IsWindowVisible", {0x99990}) == 0);
    g.U("ShowWindow", {top, 0}); // SW_HIDE
    assert(g.U("IsWindowVisible", {top}) == 0 && g.U("IsWindowVisible", {kid}) == 0); // a visible child of a hidden parent is not visible
    g.U("ShowWindow", {top, 5}); // SW_SHOW
    assert(g.U("IsWindowVisible", {top}) == 1 && g.U("IsWindowVisible", {kid}) == 1);

    // GetParent: parent of a child, owner of a popup, NULL for a plain top-level window; invalid handle -> ERROR_INVALID_WINDOW_HANDLE.
    assert(g.U("GetParent", {kid}) == top && g.U("GetParent", {popup}) == top && g.U("GetParent", {top}) == 0);
    assert(g.U("GetParent", {0x99990}) == 0 && g.LastError() == 1400);
    // GetAncestor: GA_PARENT 1 (the desktop above a top-level window), GA_ROOT 2, GA_ROOTOWNER 3.
    assert(g.U("GetAncestor", {kid, 1}) == top && g.U("GetAncestor", {top, 1}) == macky::X64Windowing::kDesktopHwnd);
    assert(g.U("GetAncestor", {kid, 2}) == top && g.U("GetAncestor", {popup, 2}) == popup && g.U("GetAncestor", {popup, 3}) == top);
    assert(g.U("GetAncestor", {kid, 0}) == 0 && g.U("GetAncestor", {kid, 4}) == 0 && g.U("GetAncestor", {0x99990, 2}) == 0);
    // GetWindow: owner, first child, siblings in creation order.
    assert(g.U("GetWindow", {popup, 4}) == top && g.U("GetWindow", {top, 5}) == kid);
    assert(g.U("GetWindow", {kid, 2}) == hidden && g.U("GetWindow", {hidden, 2}) == 0 && g.U("GetWindow", {hidden, 3}) == kid);
    assert(g.U("GetWindow", {hidden, 0}) == kid && g.U("GetWindow", {kid, 1}) == hidden && g.U("GetWindow", {kid, 3}) == 0);
    assert(g.U("GetWindow", {top, 6}) == 0 && g.U("GetWindow", {0x99990, 0}) == 0);

    // IsWindowEnabled / IsZoomed.
    assert(g.U("IsWindowEnabled", {top}) == 1 && g.U("IsZoomed", {top}) == 0);
    g.U("EnableWindow", {top, 0});
    assert(g.U("IsWindowEnabled", {top}) == 0 && g.U("IsWindowEnabled", {0x99990}) == 0);
    const uint32_t style = static_cast<uint32_t>(g.U("GetWindowLongW", {top, 0xFFFFFFF0ull})); // GWL_STYLE
    g.U("SetWindowLongW", {top, 0xFFFFFFF0ull, style | 0x01000000u}); // WS_MAXIMIZE
    assert(g.U("IsZoomed", {top}) == 1 && g.U("IsZoomed", {0x99990}) == 0);

    // GetWindowTextLengthW/A and GetWindowTextA.
    assert(g.U("GetWindowTextLengthW", {top}) == 9 && g.U("GetWindowTextLengthA", {top}) == 9);
    const uint64_t buf = g.Alloc(32);
    assert(g.U("GetWindowTextA", {top, buf, 32}) == 9);
    char text[32] = {};
    g.ex.ReadMem(buf, text, 10);
    assert(std::string(text) == "Top level");
    assert(g.U("GetWindowTextA", {top, buf, 4}) == 3); // truncated, NUL-terminated
    g.ex.ReadMem(buf, text, 4);
    assert(std::string(text) == "Top" && g.U("GetWindowTextA", {top, buf, 0}) == 0);
    assert(g.U("GetWindowTextLengthW", {0x99990}) == 0 && g.LastError() == 1400);

    // CallWindowProcW/A run the given procedure: the test WndProc doubles wParam for message 0x400; NULL does nothing.
    assert(g.U("CallWindowProcW", {kWndProc, top, 0x400, 21, 0}) == 42);
    assert(g.U("CallWindowProcA", {kWndProc, top, 0x400, 5, 0}) == 10);
    const uint32_t before = g.Count(0x401);
    g.U("CallWindowProcW", {kWndProc, top, 0x401, 0, 0});
    assert(g.Count(0x401) == before + 1);
    assert(g.U("CallWindowProcW", {0, top, 0x400, 21, 0}) == 0);
    std::puts("[test_x64_user32_windows] GetShellWindow, GetWindowThreadProcessId, IsWindowVisible, GetParent, GetAncestor, GetWindow, CallWindowProc OK");
}

// ---- window enumeration, class names and the shell's fixed windows ------------------------------------
// The family AoMRT_s.exe's anti-tamper thread 0x1028 reaches by name hash: EnumWindows (FNV-1a 0xd2be6263b1398dbd, the NULL
// call that stopped it), then from inside its callback GetClassNameW, GetWindowTextW, GetWindowRect, GetWindowThreadProcessId,
// IsWindowVisible and GetWindowLongPtrA(Progman, GWL_STYLE) (0x40d99f84f85ef56c) / GetLayeredWindowAttributes (0x066adc4512ee3090).

// BOOL CALLBACK(HWND rcx, LPARAM rdx): log[0] = count, log[1 + n] = hwnd, then return `ret` (rdx points at the log).
void EmitEnumCallback(Guest& g, uint64_t at, uint32_t ret) {
    const uint8_t code[] = {0x48, 0x8B, 0x02,                   // mov rax, [rdx]
                            0x48, 0x89, 0x4C, 0xC2, 0x08,       // mov [rdx + rax*8 + 8], rcx
                            0x48, 0xFF, 0xC0,                   // inc rax
                            0x48, 0x89, 0x02,                   // mov [rdx], rax
                            0xB8, uint8_t(ret), 0, 0, 0,        // mov eax, ret
                            0xC3};
    assert(g.ex.WriteMem(at, code, sizeof(code)));
}

std::vector<uint64_t> Logged(Guest& g, uint64_t log) {
    std::vector<uint64_t> v;
    for (uint64_t i = 0, n = g.R64(log); i < n; ++i) v.push_back(g.R64(log + 8 + 8 * i));
    return v;
}

void TestWindowEnumeration() {
    Guest g;
    g.RegisterClass(u"EnumCls");
    g.AsThread(kTidA);
    constexpr uint64_t kAll = kCode + 0x400, kStop = kCode + 0x500;
    EmitEnumCallback(g, kAll, 1);
    EmitEnumCallback(g, kStop, 0);
    const uint64_t log = g.Alloc(256);
    const uint64_t shell = macky::X64Windowing::kShellHwnd, desktop = macky::X64Windowing::kDesktopHwnd;
    auto child = [&](uint32_t style, uint64_t parent) {
        return g.U("CreateWindowExW", {0, g.W(u"EnumCls"), g.W(u"kid"), style, 0, 0, 10, 10, parent, 1, 0, 0});
    };

    // Only the shell's window exists: it is enumerated (and is the one window of its thread).
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumWindows", {kAll, log}) == 1 && Logged(g, log) == std::vector<uint64_t>{shell});

    const uint64_t a = g.Create(u"EnumCls", u"first", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 300, 200);
    const uint64_t b = g.Create(u"EnumCls", u"second", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200); // hidden: still enumerated
    assert(a && b);
    const uint64_t popup = g.U("CreateWindowExW", {0, g.W(u"EnumCls"), g.W(u"pop"), WS_POPUP, 0, 0, 50, 50, a, 0, 0, 0});
    const uint64_t k1 = child(w32::WS_CHILD | WS_VISIBLE, a), k2 = child(w32::WS_CHILD | WS_VISIBLE, a);
    const uint64_t grand = child(w32::WS_CHILD | WS_VISIBLE, k2);
    assert(popup && k1 && k2 && grand);

    // EnumWindows: top-level windows only (no children), topmost first, Progman last; lParam reaches the callback.
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumWindows", {kAll, log}) == 1);
    assert((Logged(g, log) == std::vector<uint64_t>{popup, b, a, shell}));
    // Raising a window puts it first.
    g.U("BringWindowToTop", {a});
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumWindows", {kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{a, popup, b, shell}));
    // A callback returning FALSE stops it and the result is FALSE.
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumWindows", {kStop, log}) == 0 && (Logged(g, log) == std::vector<uint64_t>{a}));
    // NULL callback.
    assert(g.U("EnumWindows", {0, log}) == 0 && g.LastError() == 87);

    // EnumChildWindows: children and, depth first, their children; topmost sibling first.
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumChildWindows", {a, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{k2, grand, k1}));
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumChildWindows", {a, kStop, log}) == 0 && (Logged(g, log) == std::vector<uint64_t>{k2}));
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumChildWindows", {k2, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{grand}));
    // Nothing to enumerate: FALSE with no callback and no error. The shell has no children either.
    g.ex.WriteU64(log, 0);
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(g.U("EnumChildWindows", {grand, kAll, log}) == 0 && g.R64(log) == 0 && g.LastError() == 0);
    assert(g.U("EnumChildWindows", {shell, kAll, log}) == 0 && g.R64(log) == 0);
    // NULL and the desktop are EnumWindows.
    for (uint64_t top : {uint64_t(0), desktop}) {
        g.ex.WriteU64(log, 0);
        assert(g.U("EnumChildWindows", {top, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{a, popup, b, shell}));
    }
    assert(g.U("EnumChildWindows", {0x99990, kAll, log}) == 0 && g.LastError() == 1400);
    assert(g.U("EnumChildWindows", {a, 0, log}) == 0 && g.LastError() == 87);

    // EnumThreadWindows: the non-child windows the thread created; the shell's thread owns Progman.
    g.AsThread(kTidB);
    const uint64_t other = g.Create(u"EnumCls", u"other thread", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100);
    assert(other);
    g.AsThread(kTidA);
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumThreadWindows", {kTidB, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{other}));
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumThreadWindows", {kTidA, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{a, popup, b}));
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumThreadWindows", {macky::X64Windowing::kShellThreadId, kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{shell}));
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumThreadWindows", {kTidA, kStop, log}) == 0 && (Logged(g, log) == std::vector<uint64_t>{a}));
    g.ex.WriteU64(log, 0);
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(g.U("EnumThreadWindows", {0x7777, kAll, log}) == 0 && g.R64(log) == 0 && g.LastError() == 0); // a thread with no windows
    assert(g.U("EnumThreadWindows", {0, kAll, log}) == 0 && g.LastError() == 1444);
    assert(g.U("EnumThreadWindows", {kTidA, 0, log}) == 0 && g.LastError() == 87);

    // A window destroyed before the walk reaches it is skipped (a snapshot is taken first, as Windows does).
    assert(g.U("DestroyWindow", {b}) == 1);
    g.ex.WriteU64(log, 0);
    assert(g.U("EnumWindows", {kAll, log}) == 1 && (Logged(g, log) == std::vector<uint64_t>{other, a, popup, shell}));

    // GetClassNameW / GetClassNameA: the registered name; truncated to nMaxCount - 1 plus NUL; the shell's fixed windows.
    const uint64_t buf = g.Alloc(64);
    assert(g.U("GetClassNameW", {a, buf, 32}) == 7 && g.RW(buf) == u"EnumCls");
    assert(g.U("GetClassNameW", {a, buf, 4}) == 3 && g.RW(buf) == u"Enu");
    assert(g.U("GetClassNameW", {a, buf, 0}) == 0);
    assert(g.U("GetClassNameA", {k1, buf, 32}) == 7);
    char text[32] = {};
    g.ex.ReadMem(buf, text, 8);
    assert(std::string(text) == "EnumCls");
    assert(g.U("GetClassNameA", {k1, buf, 5}) == 4);
    g.ex.ReadMem(buf, text, 5);
    assert(std::string(text) == "Enum");
    assert(g.U("GetClassNameW", {shell, buf, 32}) == 7 && g.RW(buf) == u"Progman");
    assert(g.U("GetClassNameW", {desktop, buf, 32}) == 6 && g.RW(buf) == u"#32769");
    assert(g.U("GetClassNameW", {0x99990, buf, 32}) == 0 && g.LastError() == 1400);
    // Progman's title and size, as the callback reads them.
    assert(g.U("GetWindowTextW", {shell, buf, 32}) == 15 && g.RW(buf) == u"Program Manager");
    assert(g.U("GetWindowTextLengthW", {shell}) == 15 && g.U("GetWindowTextLengthA", {shell}) == 15);
    assert(g.U("GetWindowTextA", {shell, buf, 8}) == 7);
    g.ex.ReadMem(buf, text, 8);
    assert(std::string(text) == "Program");
    assert(g.U("GetWindowTextW", {desktop, buf, 32}) == 0 && g.RW(buf).empty());
    assert(g.U("GetWindowRect", {shell, buf}) == 1 && g.I32(buf + 8) > g.I32(buf));

    // GetWindowLong(Ptr)A/W: the same values as the W entries; Progman and the desktop are readable (style) but not writable.
    constexpr uint64_t GWL_STYLE = 0xFFFFFFF0ull, GWLP_WNDPROC = 0xFFFFFFFCull;
    assert(g.U("GetWindowLongPtrA", {shell, GWL_STYLE}) == 0x96000000ull && g.U("GetWindowLongPtrW", {shell, GWL_STYLE}) == 0x96000000ull);
    assert(g.U("GetWindowLongA", {desktop, GWL_STYLE}) == 0x96000000ull && g.U("GetWindowLongW", {shell, 0xFFFFFFECull}) == 0); // GWL_EXSTYLE
    assert(g.U("GetWindowLongPtrA", {shell, GWLP_WNDPROC}) == 0 && g.LastError() == 5);
    assert(g.U("GetWindowLongPtrA", {shell, 0x1234}) == 0 && g.LastError() == 1413);
    assert(g.U("SetWindowLongPtrA", {shell, GWL_STYLE, 0}) == 0 && g.LastError() == 5);
    assert(g.U("GetWindowLongPtrA", {0x99990, GWL_STYLE}) == 0 && g.LastError() == 1400);
    assert(g.U("GetWindowLongPtrA", {a, GWL_STYLE}) == g.U("GetWindowLongPtrW", {a, GWL_STYLE}));
    const uint32_t style = static_cast<uint32_t>(g.U("GetWindowLongA", {a, GWL_STYLE}));
    assert(g.U("SetWindowLongA", {a, GWL_STYLE, style | 0x08000000u}) == style); // returns the previous value
    assert(g.U("GetWindowLongPtrA", {a, GWL_STYLE}) == (style | 0x08000000u));

    // GetLayeredWindowAttributes: what SetLayeredWindowAttributes stored (key, alpha, flags); not layered / never set -> ERROR_INVALID_PARAMETER.
    const uint64_t key = g.Alloc(8), alpha = g.Alloc(8), flags = g.Alloc(8);
    assert(g.U("GetLayeredWindowAttributes", {a, key, alpha, flags}) == 0 && g.LastError() == 87);
    assert(g.U("GetLayeredWindowAttributes", {shell, key, alpha, flags}) == 0 && g.LastError() == 87);
    assert(g.U("GetLayeredWindowAttributes", {0x99990, key, alpha, flags}) == 0 && g.LastError() == 1400);
    const uint64_t lay = g.U("CreateWindowExW", {0x00080000 /* WS_EX_LAYERED */, g.W(u"EnumCls"), g.W(u"lay"), WS_POPUP, 0, 0, 10, 10, 0, 0, 0, 0});
    assert(lay);
    assert(g.U("GetLayeredWindowAttributes", {lay, key, alpha, flags}) == 0 && g.LastError() == 87); // layered, nothing set yet
    assert(g.U("SetLayeredWindowAttributes", {lay, 0x00FF00FFu, 200, 3}) == 1); // LWA_COLORKEY | LWA_ALPHA
    assert(g.U("GetLayeredWindowAttributes", {lay, key, alpha, flags}) == 1);
    assert(g.R32(key) == 0x00FF00FFu && (g.R32(alpha) & 0xFF) == 200 && g.R32(flags) == 3);
    assert(g.U("GetLayeredWindowAttributes", {lay, 0, 0, 0}) == 1); // every output pointer is optional
    std::puts("[test_x64_user32_windows] EnumWindows, EnumChildWindows, EnumThreadWindows, GetClassName, GetWindowLong*A, GetLayeredWindowAttributes OK");
}

// gdi32 stock objects and palettes (AoMRT_s.exe registers its window class with hbrBackground = GetStockObject(BLACK_BRUSH) and
// then loads a bitmap through CreatePalette / SelectPalette / RealizePalette).
void TestGdiStockObjectsAndPalettes() {
    Guest g;
    auto G = [&](const char* fn, std::initializer_list<uint64_t> args) { return g.Call("gdi32.dll", fn, args); };
    constexpr uint64_t kPen = 1, kBrush = 2, kPal = 5, kFont = 6;
    // GetStockObject: 0..19 except 9; every handle is stable, non-NULL and distinct; an invalid index is NULL with no error.
    std::set<uint64_t> seen;
    for (uint64_t i = 0; i < 20; ++i) {
        const uint64_t h = G("GetStockObject", {i});
        if (i == 9) { assert(h == 0); continue; }
        assert(h != 0 && seen.insert(h).second && G("GetStockObject", {i}) == h);
        const uint64_t want = (i <= 5 || i == 18) ? kBrush : (i <= 8 || i == 19) ? kPen : i == 15 ? kPal : kFont;
        assert(G("GetObjectType", {h}) == want);
    }
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(G("GetStockObject", {20}) == 0 && G("GetStockObject", {0xFFFFFFFFull}) == 0 && g.LastError() == 0);
    // GetObjectType of garbage: 0 + ERROR_INVALID_HANDLE.
    assert(G("GetObjectType", {0x1234}) == 0 && g.LastError() == 6);
    // DeleteObject keeps a stock object alive and fails (ERROR_INVALID_HANDLE) for a handle that is not a GDI object.
    const uint64_t black = G("GetStockObject", {4});
    assert(G("DeleteObject", {black}) == 1 && G("GetObjectType", {black}) == kBrush);
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(G("DeleteObject", {0x1234}) == 0 && g.LastError() == 6);

    // Palettes: LOGPALETTE {0x300, 3, 3 x PALETTEENTRY}.
    const uint8_t logpal[] = {0x00, 0x03, 0x03, 0x00, 1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9, 0};
    const uint64_t lp = g.Alloc(sizeof(logpal));
    assert(g.ex.WriteMem(lp, logpal, sizeof(logpal)));
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(G("CreatePalette", {0}) == 0 && g.LastError() == 87);
    const uint64_t pal = G("CreatePalette", {lp});
    const uint64_t pal2 = G("CreatePalette", {lp});
    assert(pal && pal2 && pal != pal2 && G("GetObjectType", {pal}) == kPal);
    assert(G("GetPaletteEntries", {pal, 0, 0, 0}) == 3); // NULL buffer: the entry count
    const uint64_t out = g.Alloc(16);
    assert(G("GetPaletteEntries", {pal, 1, 8, out}) == 2); // clamped to what is left
    uint32_t e[2] = {};
    assert(g.ex.ReadMem(out, e, 8) && e[0] == 0x00060504u && e[1] == 0x00090807u);
    assert(G("GetPaletteEntries", {pal, 5, 1, out}) == 0);
    const uint32_t repl = 0x00ABCDEFu;
    assert(g.ex.WriteMem(out, &repl, 4) && G("SetPaletteEntries", {pal, 0, 1, out}) == 1);
    assert(G("GetPaletteEntries", {pal, 0, 1, out}) == 1 && g.ex.ReadMem(out, e, 4) && e[0] == repl);

    // SelectPalette returns the previous palette (DEFAULT_PALETTE first) per DC; a non-palette handle is refused.
    const uint64_t hdc = g.U("GetDC", {0}), def = G("GetStockObject", {15});
    assert(G("SelectPalette", {hdc, pal, 0}) == def);
    assert(G("SelectPalette", {hdc, pal2, 1}) == pal);
    g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0);
    assert(G("SelectPalette", {hdc, black, 0}) == 0 && g.LastError() == 6);
    assert(G("RealizePalette", {hdc}) == 0); // true-colour display: nothing to remap
    // Deleting the selected palette puts the DC back on the default one; a second delete is an invalid handle.
    assert(G("DeleteObject", {pal2}) == 1 && G("SelectPalette", {hdc, def, 0}) == def);
    assert(G("GetObjectType", {pal2}) == 0 && G("DeleteObject", {pal2}) == 0);
    std::puts("[test_x64_user32_windows] gdi32 GetStockObject, GetObjectType, DeleteObject, CreatePalette, Get/SetPaletteEntries, SelectPalette, RealizePalette OK");
}


// gdi32 bitmaps, DIB sections, memory DCs, SelectObject / GetObject / DeleteObject, blits, GetDIBits / SetDIBits and device caps
// (AoMRT_s.exe builds its icons and cursors with CreateDIBitmap / CreateBitmap / CreateCompatibleDC / BitBlt).
void TestGdiBitmapsAndDcs() {
    Guest g;
    auto G = [&](const char* fn, std::initializer_list<uint64_t> args) { return g.Call("gdi32.dll", fn, args); };
    constexpr uint64_t kBitmap = 7, kDc = 3, kMemDc = 10, kBrush = 2;
    constexpr uint64_t SRCCOPY = 0x00CC0020, PATCOPY = 0x00F00021, SRCINVERT = 0x00660046, BLACKNESS = 0x00000042;
    auto bmi = [&](int32_t w, int32_t h, uint16_t bpp) {
        const uint64_t va = g.Alloc(40 + 1024);
        const uint32_t hdr[3] = {40, static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
        g.ex.WriteMem(va, hdr, 12);
        const uint16_t pb[2] = {1, bpp};
        g.ex.WriteMem(va + 12, pb, 4);
        return va;
    };
    auto set_error0 = [&] { g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0); };

    // ---- memory DC: handle type, initial bitmap, DeleteDC -------------------------------------------------------------
    const uint64_t memdc = G("CreateCompatibleDC", {0});
    const uint64_t screen = g.U("GetDC", {0});
    assert(memdc && memdc != screen && G("GetObjectType", {memdc}) == kMemDc && G("GetObjectType", {screen}) == kDc);
    const uint64_t mono0 = G("GetCurrentObject", {memdc, kBitmap});
    assert(mono0 && G("GetObjectType", {mono0}) == kBitmap);
    assert(G("GetDeviceCaps", {memdc, 12}) == 1 && G("GetDeviceCaps", {memdc, 8}) == 1); // 1x1 monochrome until a bitmap is selected

    // ---- CreateDIBSection: a real pixel block the guest can write through *ppvBits ----------------------------------------
    const uint64_t slot = g.Alloc(8);
    const uint64_t dib = G("CreateDIBSection", {screen, bmi(4, 2, 32), 0, slot, 0, 0});
    const uint64_t bits = g.R64(slot);
    assert(dib && bits && G("GetObjectType", {dib}) == kBitmap);
    assert(g.ex.WriteU32(bits, 0x00112233u) && g.ex.WriteU32(bits + 4, 0x00445566u)); // bottom-up: memory row 0 is the bottom line (y = 1)
    const uint64_t bm = g.Alloc(104);
    assert(G("GetObjectW", {dib, 0, 0}) == 104 && G("GetObjectW", {dib, 32, bm}) == 32 && G("GetObjectW", {dib, 104, bm}) == 104);
    assert(g.I32(bm + 4) == 4 && g.I32(bm + 8) == 2 && g.I32(bm + 12) == 16 && g.R32(bm + 16) == (32u << 16 | 1u) && g.R64(bm + 24) == bits);
    assert(g.R32(bm + 32) == 40 && g.I32(bm + 36) == 4 && g.I32(bm + 40) == 2 && (g.R32(bm + 44) >> 16) == 32 && g.R32(bm + 52) == 32);
    assert(G("GetObjectW", {dib, 16, bm}) == 0); // smaller than a BITMAP
    // A bad BITMAPINFO (bit count 3) fails with ERROR_INVALID_PARAMETER.
    set_error0();
    assert(G("CreateDIBSection", {screen, bmi(4, 2, 3), 0, slot, 0, 0}) == 0 && g.LastError() == 87);

    // ---- SelectObject returns the previous object of the type; a bitmap lives in one DC at a time -------------------------
    assert(G("SelectObject", {memdc, dib}) == mono0 && G("GetCurrentObject", {memdc, kBitmap}) == dib);
    assert(G("GetDeviceCaps", {memdc, 8}) == 4 && G("GetDeviceCaps", {memdc, 10}) == 2 && G("GetDeviceCaps", {memdc, 12}) == 32);
    const uint64_t memdc2 = G("CreateCompatibleDC", {memdc});
    set_error0();
    assert(G("SelectObject", {memdc2, dib}) == 0 && g.LastError() == 6);
    const uint64_t red = G("CreateSolidBrush", {0x0000FFu}); // COLORREF 0x00BBGGRR: red
    const uint64_t def_brush = G("GetStockObject", {0});
    assert(G("GetObjectType", {red}) == kBrush && G("SelectObject", {memdc, red}) == def_brush && G("SelectObject", {memdc, def_brush}) == red);
    set_error0();
    assert(G("SelectObject", {0x1234, red}) == 0 && g.LastError() == 6 && G("SelectObject", {memdc, 0x1234}) == 0);
    // DeleteObject refuses a selected bitmap and works for it once it is free.
    assert(G("DeleteObject", {dib}) == 0 && G("GetObjectType", {dib}) == kBitmap);

    // ---- pixels: GetPixel / SetPixel / PatBlt / BitBlt ------------------------------------------------------------------
    assert(G("GetPixel", {memdc, 0, 1}) == 0x00332211u && G("GetPixel", {memdc, 1, 1}) == 0x00665544u);
    assert(G("GetPixel", {memdc, 4, 0}) == 0xFFFFFFFFu && G("GetPixel", {memdc, 0, static_cast<uint64_t>(-1)}) == 0xFFFFFFFFu);
    assert(G("SetPixel", {memdc, 3, 0, 0x00ABCDEFu}) == 0x00ABCDEFu);
    assert(g.R32(bits + 16 + 12) == 0x00EFCDABu); // BGR in memory, alpha untouched (0)
    assert(G("PatBlt", {memdc, 0, 0, 2, 1, PATCOPY}) == 1); // white default brush
    assert(G("GetPixel", {memdc, 1, 0}) == 0x00FFFFFFu);
    G("SelectObject", {memdc, red});
    assert(G("PatBlt", {memdc, 2, 0, 2, 1, PATCOPY}) == 1 && G("GetPixel", {memdc, 2, 0}) == 0x0000FFu && G("GetPixel", {memdc, 3, 0}) == 0x0000FFu);
    assert(G("PatBlt", {memdc, 0, 0, 1, 1, BLACKNESS}) == 1 && G("GetPixel", {memdc, 0, 0}) == 0);
    set_error0();
    assert(G("PatBlt", {memdc, 0, 0, 1, 1, SRCCOPY}) == 0 && g.LastError() == 87); // a ROP that needs a source is not a PatBlt
    // BitBlt DIB -> compatible bitmap (SRCCOPY then SRCINVERT clears it), StretchBlt 2x.
    const uint64_t ddb = G("CreateCompatibleBitmap", {screen, 4, 2});
    assert(ddb && G("GetObjectW", {ddb, 32, bm}) == 32 && g.I32(bm + 4) == 4 && g.I32(bm + 8) == 2 && (g.R32(bm + 16) >> 16) == 32 && g.R64(bm + 24) == 0);
    assert(G("SelectObject", {memdc2, ddb}) == mono0);
    assert(G("GetCurrentObject", {memdc2, kBitmap}) == ddb);
    assert(G("BitBlt", {memdc2, 0, 0, 4, 2, memdc, 0, 0, SRCCOPY}) == 1);
    assert(G("GetPixel", {memdc2, 1, 1}) == 0x00665544u && G("GetPixel", {memdc2, 2, 0}) == 0x0000FFu);
    assert(G("BitBlt", {memdc2, 0, 0, 4, 2, memdc, 0, 0, SRCINVERT}) == 1 && G("GetPixel", {memdc2, 1, 1}) == 0 && G("GetPixel", {memdc2, 2, 0}) == 0);
    set_error0();
    assert(G("BitBlt", {memdc2, 0, 0, 4, 2, 0x1234, 0, 0, SRCCOPY}) == 0 && g.LastError() == 6);
    const uint64_t big = G("CreateCompatibleBitmap", {memdc, 8, 4}); // memdc holds a 32 bpp DIB: same depth
    const uint64_t memdc3 = G("CreateCompatibleDC", {0});
    assert(G("SelectObject", {memdc3, big}) != 0);
    assert(G("StretchBlt", {memdc3, 0, 0, 8, 4, memdc, 0, 0, 4, 2, SRCCOPY}) == 1);
    assert(G("GetPixel", {memdc3, 4, 0}) == 0x0000FFu && G("GetPixel", {memdc3, 5, 1}) == 0x0000FFu && G("GetPixel", {memdc3, 2, 3}) == 0x00665544u);
    assert(G("StretchBlt", {memdc3, 8, 0, static_cast<uint64_t>(-8), 4, memdc, 0, 0, 4, 2, SRCCOPY}) == 1); // mirrored on x
    assert(G("GetPixel", {memdc3, 0, 0}) == 0x0000FFu && G("GetPixel", {memdc3, 7, 0}) == 0);

    // ---- CreateDIBitmap with CBM_INIT, GetDIBits, SetDIBits -------------------------------------------------------------
    // 2x2 24 bpp, bottom-up, 8-byte rows: bottom (blue, green) top (red, white).
    const uint8_t px24[16] = {0xFF, 0, 0, 0, 0xFF, 0, 0, 0,        // bottom line: B G R pixels (blue, green), 2 bytes of padding
                              0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0}; // top line: red, white
    const uint64_t init = g.Alloc(16);
    g.ex.WriteMem(init, px24, 16);
    const uint64_t info = bmi(2, 2, 24);
    const uint64_t ddb2 = G("CreateDIBitmap", {screen, info, 4, init, info, 0});
    assert(ddb2 && G("GetObjectType", {ddb2}) == kBitmap && G("GetObjectW", {ddb2, 32, bm}) == 32 && g.I32(bm + 4) == 2 && (g.R32(bm + 16) >> 16) == 32);
    const uint64_t ddb_no_init = G("CreateDIBitmap", {screen, info, 0, 0, 0, 0});
    assert(ddb_no_init && G("GetObjectW", {ddb_no_init, 32, bm}) == 32 && g.I32(bm + 8) == 2);
    const uint64_t out32 = g.Alloc(16), req = bmi(2, 2, 32);
    assert(G("GetDIBits", {screen, ddb2, 0, 2, 0, req, 0}) == 1 && g.R32(req + 20) == 16); // header query: biSizeImage
    assert(G("GetDIBits", {screen, ddb2, 0, 2, out32, req, 0}) == 2);
    assert(g.R32(out32) == 0x000000FFu && g.R32(out32 + 4) == 0x0000FF00u && g.R32(out32 + 8) == 0x00FF0000u && g.R32(out32 + 12) == 0x00FFFFFFu); // B, G, R memory order
    assert(G("GetDIBits", {screen, ddb2, 1, 1, out32, req, 0}) == 1 && g.R32(out32) == 0x00FF0000u && g.R32(out32 + 4) == 0x00FFFFFFu); // line 1 is the top one
    assert(G("GetDIBits", {screen, ddb2, 5, 1, out32, req, 0}) == 0);
    // Top-down request: the first buffer row is the top line.
    const uint64_t reqtd = bmi(2, -2, 32);
    assert(G("GetDIBits", {screen, ddb2, 0, 2, out32, reqtd, 0}) == 2 && g.R32(out32) == 0x00FF0000u && g.R32(out32 + 8) == 0x000000FFu);
    // SetDIBits writes lines back (one line from the top-down buffer into line 0 = bottom).
    const uint32_t newpx[2] = {0x00123456u, 0x00654321u};
    g.ex.WriteMem(out32, newpx, 8);
    assert(G("SetDIBits", {screen, ddb2, 0, 1, out32, req, 0}) == 1);
    assert(G("SelectObject", {memdc2, ddb2}) != 0 && G("GetPixel", {memdc2, 0, 1}) == 0x00563412u && G("GetPixel", {memdc2, 1, 1}) == 0x00214365u);
    assert(G("GetPixel", {memdc2, 0, 0}) == 0x0000FFu); // the top line (red, white) is untouched
    // StretchDIBits / SetDIBitsToDevice into a memory DC.
    const uint64_t dstbm = G("CreateCompatibleBitmap", {screen, 4, 4});
    const uint64_t memdc4 = G("CreateCompatibleDC", {screen});
    assert(G("SelectObject", {memdc4, dstbm}) != 0);
    assert(G("SetDIBitsToDevice", {memdc4, 1, 1, 2, 2, 0, 0, 0, 2, init, info, 0}) == 2);
    assert(G("GetPixel", {memdc4, 1, 1}) == 0x0000FFu && G("GetPixel", {memdc4, 2, 1}) == 0x00FFFFFFu && G("GetPixel", {memdc4, 1, 2}) == 0x00FF0000u && G("GetPixel", {memdc4, 2, 2}) == 0x0000FF00u);
    assert(G("GetPixel", {memdc4, 0, 0}) == 0);

    // ---- CreateBitmap (monochrome with bits), mono <-> colour conversion with the DC colours -------------------------------
    const uint8_t mono_bits[4] = {0xA0, 0, 0x40, 0}; // 3x2, word-aligned rows: 101 / 010
    const uint64_t mb = g.Alloc(4);
    g.ex.WriteMem(mb, mono_bits, 4);
    const uint64_t mask = G("CreateBitmap", {3, 2, 1, 1, mb});
    assert(mask && G("GetObjectW", {mask, 32, bm}) == 32 && g.I32(bm + 12) == 2 && (g.R32(bm + 16) >> 16) == 1);
    set_error0();
    assert(G("CreateBitmap", {3, 2, 2, 1, 0}) == 0 && g.LastError() == 87);
    const uint64_t maskdc = G("CreateCompatibleDC", {0});
    assert(G("SelectObject", {maskdc, mask}) != 0 && G("GetPixel", {maskdc, 0, 0}) == 0x00FFFFFFu && G("GetPixel", {maskdc, 1, 0}) == 0);
    assert(G("SetBkColor", {memdc4, 0x00202020u}) == 0x00FFFFFFu && G("SetTextColor", {memdc4, 0x00FF00u}) == 0 && G("SetBkMode", {memdc4, 1}) == 2);
    assert(G("BitBlt", {memdc4, 0, 0, 3, 2, maskdc, 0, 0, SRCCOPY}) == 1); // mono -> colour: 1 = background colour, 0 = text colour
    assert(G("GetPixel", {memdc4, 0, 0}) == 0x00202020u && G("GetPixel", {memdc4, 1, 0}) == 0x00FF00u && G("GetPixel", {memdc4, 2, 0}) == 0x00202020u);
    assert(G("SetBkColor", {memdc4, 0x00FF00u}) == 0x00202020u);
    assert(G("BitBlt", {maskdc, 0, 0, 3, 2, memdc4, 0, 0, SRCCOPY}) == 1); // colour -> mono: the background colour becomes 1
    assert(G("GetPixel", {maskdc, 0, 0}) == 0 && G("GetPixel", {maskdc, 1, 0}) == 0x00FFFFFFu);
    // SetWindowOrgEx moves the origin of the DC's coordinates.
    const uint64_t oldorg = g.Alloc(8);
    assert(G("SetWindowOrgEx", {memdc4, 1, 1, oldorg}) == 1 && g.I32(oldorg) == 0);
    assert(G("GetPixel", {memdc4, 3, 3}) == 0x0000FF00u && G("SetWindowOrgEx", {memdc4, 0, 0, oldorg}) == 1 && g.I32(oldorg) == 1);

    // ---- device caps -----------------------------------------------------------------------------------------------------
    assert(G("GetDeviceCaps", {screen, 12}) == 32 && G("GetDeviceCaps", {screen, 14}) == 1 && G("GetDeviceCaps", {screen, 88}) == 96 && G("GetDeviceCaps", {screen, 90}) == 96);
    assert(G("GetDeviceCaps", {screen, 8}) > 0 && G("GetDeviceCaps", {screen, 10}) > 0 && G("GetDeviceCaps", {screen, 118}) == G("GetDeviceCaps", {screen, 8}));
    assert(G("GetDeviceCaps", {screen, 24}) == 0xFFFFFFFFu && G("GetDeviceCaps", {screen, 9999}) == 0);
    set_error0();
    assert(G("GetDeviceCaps", {0x1234, 12}) == 0 && g.LastError() == 6);

    // ---- text state and metrics ------------------------------------------------------------------------------------------
    assert(G("SetMapMode", {screen, 1}) == 1 && G("SetBkMode", {screen, 5}) == 0);
    const uint64_t lf = g.Alloc(92);
    const int32_t h = -20;
    g.ex.WriteMem(lf, &h, 4);
    const std::u16string face = u"Arial";
    g.ex.WriteMem(lf + 28, face.c_str(), 12);
    const uint64_t font = G("CreateFontIndirectW", {lf});
    assert(font && G("GetObjectType", {font}) == 6 && G("GetObjectW", {font, 92, g.Alloc(92)}) == 92);
    const uint64_t fb = g.Alloc(92);
    assert(G("GetObjectW", {font, 92, fb}) == 92 && g.I32(fb) == -20 && g.RW(fb + 28) == face);
    const uint64_t fa = g.Alloc(60);
    assert(G("GetObjectA", {font, 60, fa}) == 60 && g.I32(fa) == -20);
    assert(G("SelectObject", {memdc4, font}) == G("GetStockObject", {13}));
    const uint64_t tm = g.Alloc(60), sz = g.Alloc(8);
    assert(G("GetTextMetricsW", {memdc4, tm}) == 1 && g.I32(tm) > 18 && g.I32(tm + 4) > 0);
    assert(G("GetTextExtentPoint32W", {memdc4, g.W(u"Hello"), 5, sz}) == 1 && g.I32(sz) > 0 && g.I32(sz + 4) == g.I32(tm));
    assert(G("GetTextExtentPointW", {memdc4, g.W(u"Hello"), 0, sz}) == 1 && g.I32(sz) == 0);
    assert(G("GetGlyphOutlineW", {memdc4, 'A', 0, 0, 0, 0, 0}) == 0xFFFFFFFFu);
    // 16 zero bytes are not a font: NULL and no faces (the real font cases are in TestGdiText).
    const uint64_t nfonts = g.Alloc(4), fontblob = g.Alloc(16);
    g.ex.WriteU32(nfonts, 7);
    assert(G("AddFontMemResourceEx", {fontblob, 16, 0, nfonts}) == 0 && g.R32(nfonts) == 0);
    set_error0();
    assert(G("AddFontMemResourceEx", {0, 16, 0, nfonts}) == 0 && g.LastError() == 87);
    assert(G("RemoveFontMemResourceEx", {0x1234}) == 0);
    const uint64_t gs_sz = G("GetFontUnicodeRanges", {memdc4, 0});
    assert(gs_sz == 24);
    const uint64_t gs_buf = g.Alloc(gs_sz);
    assert(G("GetFontUnicodeRanges", {memdc4, gs_buf}) == 24 && g.R32(gs_buf) == 24 && g.R32(gs_buf + 8) == 191 && g.R32(gs_buf + 12) == 2);
    const uint64_t gi = g.Alloc(10);
    assert(G("GetGlyphIndicesW", {memdc4, g.W(u"Hi"), 2, gi, 0}) == 2);
    const uint64_t abc = g.Alloc(36);
    assert(G("GetCharABCWidthsW", {memdc4, 'A', 'C', abc}) == 1 && g.I32(abc + 4) > 0);
    assert(G("GetKerningPairsW", {memdc4, 0, 0}) == 0);
    const uint64_t facebuf = g.Alloc(64);
    assert(G("GetTextFaceW", {memdc4, 32, facebuf}) == 6 && g.RW(facebuf) == face);
    // ExtTextOutW with ETO_OPAQUE fills the rectangle with the background colour.
    const int32_t rc[4] = {0, 0, 2, 1};
    const uint64_t rcp = g.Alloc(16);
    g.ex.WriteMem(rcp, rc, 16);
    assert(G("SetBkColor", {memdc4, 0x00ABCDEFu}) != 0xFFFFFFFFu && G("ExtTextOutW", {memdc4, 0, 0, 2, rcp, g.W(u"x"), 1, 0}) == 1 && G("GetPixel", {memdc4, 1, 0}) == 0x00ABCDEFu);

    // ---- pens and DeleteObject / DeleteDC lifetime -----------------------------------------------------------------------
    const uint64_t pen = G("CreatePen", {0, 1, 0x00FF00u});
    assert(pen && G("GetObjectType", {pen}) == 1 && G("GetObjectW", {pen, 16, bm}) == 16 && g.R32(bm + 12) == 0x00FF00u);
    assert(G("DeleteObject", {pen}) == 1 && G("GetObjectType", {pen}) == 0 && G("DeleteObject", {pen}) == 0);
    // A brush deleted while selected leaves the DC with the stock one.
    G("SelectObject", {memdc, red});
    assert(G("DeleteObject", {red}) == 1 && G("GetCurrentObject", {memdc, kBrush}) == def_brush);
    assert(G("DeleteDC", {memdc}) == 1 && G("GetObjectType", {memdc}) == 0);
    set_error0();
    assert(G("DeleteDC", {memdc}) == 0 && g.LastError() == 6 && G("DeleteDC", {screen}) == 0);
    // The bitmap survives its DC; now it can be deleted and its handle (and pixel block) is gone.
    assert(G("GetObjectType", {dib}) == kBitmap && G("DeleteObject", {dib}) == 1 && G("GetObjectType", {dib}) == 0 && G("GetObjectW", {dib, 32, bm}) == 0);
    // Stock objects survive DeleteObject; so does the 1x1 monochrome bitmap every new DC starts with.
    assert(G("DeleteObject", {mono0}) == 1 && G("GetObjectType", {mono0}) == kBitmap);
    std::puts("[test_x64_user32_windows] gdi32 bitmaps, DIB sections, memory DCs, SelectObject, GetObject, blits, GetDIBits, SetDIBits, GetDeviceCaps, text state OK");
}

// gdi32 text on CoreText, the way AoMRT_s.exe uses it (0x14164cb10 loads each TTF of fonts.bar with AddFontMemResourceEx;
// 0x1416db580 builds a LOGFONTW {-size, weight 400/700, DEFAULT_CHARSET, ANTIALIASED_QUALITY, face} for CreateFontIndirectW;
// 0x1416dc390 asks GetGlyphOutlineW for GGO_GRAY8_BITMAP (GGO_BITMAP without anti-aliasing) with an identity MAT2, first for
// the size and then into its buffer). Georgia.ttf is one of the fonts.bar faces and ships with macOS.
void TestGdiText() {
    std::FILE* fp = std::fopen("/System/Library/Fonts/Supplemental/Georgia.ttf", "rb");
    if (!fp) { std::puts("[test_x64_user32_windows] Georgia.ttf missing: gdi32 text skipped"); return; }
    std::vector<uint8_t> ttf;
    for (int ch; (ch = std::fgetc(fp)) != EOF;) ttf.push_back(static_cast<uint8_t>(ch));
    std::fclose(fp);
    Guest g;
    auto G = [&](const char* fn, std::initializer_list<uint64_t> args) { return g.Call("gdi32.dll", fn, args); };
    auto set_error0 = [&] { g.ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0); };
    constexpr uint32_t kGdiError = 0xFFFFFFFFu, GGO_METRICS = 0, GGO_BITMAP = 1, GGO_NATIVE = 2, GGO_GRAY8 = 6;

    const uint64_t blob = g.ex.HeapAlloc(ttf.size(), false), nfonts = g.Alloc(4);
    assert(blob && g.ex.WriteMem(blob, ttf.data(), ttf.size()));
    set_error0();
    assert(G("AddFontMemResourceEx", {blob, ttf.size(), 0, 0}) == 0 && g.LastError() == 87); // pcFonts is required
    const uint64_t fh = G("AddFontMemResourceEx", {blob, ttf.size(), 0, nfonts});
    assert(fh && g.R32(nfonts) == 1);
    g.ex.HeapFree(blob); // GDI copied the font

    const uint64_t lf = g.Alloc(92);
    const int32_t height = -24, weight = 400;
    g.ex.WriteMem(lf, &height, 4);
    g.ex.WriteMem(lf + 16, &weight, 4);
    const uint8_t charset = 1, quality = 4;
    g.ex.WriteMem(lf + 23, &charset, 1);
    g.ex.WriteMem(lf + 26, &quality, 1);
    g.ex.WriteMem(lf + 28, u"Georgia", 16);
    const uint64_t font = G("CreateFontIndirectW", {lf});
    const uint64_t dc = G("CreateCompatibleDC", {0});
    assert(font && dc && G("SelectObject", {dc, font}) != 0);
    const uint64_t tm = g.Alloc(60);
    assert(G("GetTextMetricsW", {dc, tm}) == 1);
    const int32_t tm_height = g.I32(tm), tm_ascent = g.I32(tm + 4), tm_descent = g.I32(tm + 8);
    assert(tm_height == tm_ascent + tm_descent && g.I32(tm + 12) == tm_height - 24 && g.I32(tm + 28) == 400);
    const uint64_t face = g.Alloc(64);
    assert(G("GetTextFaceW", {dc, 32, face}) == 8 && g.RW(face) == u"Georgia");

    // GetGlyphOutlineW as 0x1416dc390 calls it: size first, then the bitmap.
    const uint64_t mat = g.Alloc(16), gm = g.Alloc(20), gm2 = g.Alloc(20), widths = g.Alloc(4);
    const uint16_t one = 1;
    g.ex.WriteMem(mat + 2, &one, 2);  // eM11.value
    g.ex.WriteMem(mat + 14, &one, 2); // eM22.value
    const uint32_t size = static_cast<uint32_t>(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, gm, 0, 0, mat}));
    const uint32_t bbx = g.R32(gm), bby = g.R32(gm + 4);
    const int32_t org_x = g.I32(gm + 8), org_y = g.I32(gm + 12);
    int16_t inc = 0;
    g.ex.ReadMem(gm + 16, &inc, 2);
    assert(size != kGdiError && size == ((bbx + 3) & ~3u) * bby && bbx > 8 && bby > 10 && org_y <= tm_ascent && org_x >= 0);
    assert(G("GetCharWidth32W", {dc, 'H', 'H', widths}) == 1 && g.I32(widths) == inc);
    const uint64_t buf = g.ex.HeapAlloc(size, true);
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, gm2, size, buf, mat}) == size);
    std::vector<uint8_t> px(size);
    g.ex.ReadMem(buf, px.data(), size);
    assert(*std::max_element(px.begin(), px.end()) == 64);
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, gm2, size - 1, buf, mat}) == kGdiError);
    // GGO_BITMAP: 1 bit per pixel, DWORD rows, same black box.
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_BITMAP, gm2, 0, 0, mat}) == (bbx + 31) / 32 * 4 * bby && g.R32(gm2) == bbx);
    // A space has no bitmap (the caller marks the glyph empty when the size is 0); GGO_METRICS fills the metrics.
    assert(G("GetGlyphOutlineW", {dc, ' ', GGO_GRAY8, gm2, 0, 0, mat}) == 0 && g.R32(gm2) == 1 && g.R32(gm2 + 4) == 1);
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_METRICS, gm2, 0, 0, mat}) == 1 && g.R32(gm2) == bbx);
    // The A form takes an ANSI character: 'H' and 0xE9 (e acute in the Latin code pages) match the W answers.
    assert(G("GetGlyphOutlineA", {dc, 'H', GGO_GRAY8, gm2, 0, 0, mat}) == size && g.R32(gm2 + 4) == bby);
    const uint64_t eacute = G("GetGlyphOutlineW", {dc, 0xE9, GGO_GRAY8, gm, 0, 0, mat});
    assert(eacute != kGdiError && G("GetGlyphOutlineA", {dc, 0xE9, GGO_GRAY8, gm2, 0, 0, mat}) == eacute && g.R32(gm2) == g.R32(gm));
    // No GLYPHMETRICS or no MAT2: GDI_ERROR. Outlines are not produced (yet).
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, 0, 0, 0, mat}) == kGdiError);
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, gm2, 0, 0, 0}) == kGdiError);
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_NATIVE, gm2, 0, 0, mat}) == kGdiError);

    // GetTextExtentPoint32W: the advances and the cell height.
    const uint64_t sz = g.Alloc(8);
    assert(G("GetTextExtentPoint32W", {dc, g.W(u"HH"), 2, sz}) == 1 && g.I32(sz) == 2 * inc && g.I32(sz + 4) == tm_height);

    // ExtTextOutW into a 64 x 40 top-down 32-bit DIB: white background, black glyph with its ink where GetGlyphOutline put it.
    const uint64_t bmi = g.Alloc(44), slot = g.Alloc(8);
    const int32_t hdr[3] = {40, 64, -40};
    g.ex.WriteMem(bmi, hdr, 12);
    const uint16_t pb[2] = {1, 32};
    g.ex.WriteMem(bmi + 12, pb, 4);
    const uint64_t dib = G("CreateDIBSection", {dc, bmi, 0, slot, 0, 0});
    const uint64_t bits = g.R64(slot);
    assert(dib && bits && G("SelectObject", {dc, dib}) != 0);
    const int32_t rc[4] = {0, 0, 64, 40};
    const uint64_t rcp = g.Alloc(16);
    g.ex.WriteMem(rcp, rc, 16);
    G("SetBkColor", {dc, 0x00FFFFFFu});
    G("SetTextColor", {dc, 0});
    G("SetBkMode", {dc, 1}); // TRANSPARENT
    assert(G("ExtTextOutW", {dc, 4, 4, 2, rcp, g.W(u"H"), 1, 0}) == 1);
    std::vector<uint32_t> img(64 * 40);
    g.ex.ReadMem(bits, img.data(), img.size() * 4);
    int ink = 0, top = 40, left = 64;
    for (int y = 0; y < 40; ++y)
        for (int x = 0; x < 64; ++x)
            if ((img[y * 64 + x] & 0xFFFFFF) != 0xFFFFFF) { ++ink; top = std::min(top, y); left = std::min(left, x); }
    assert(ink > 20 && (img[39 * 64 + 63] & 0xFFFFFF) == 0xFFFFFF);
    assert(top == 4 + tm_ascent - org_y && left == 4 + org_x); // TA_TOP: the baseline is tmAscent below y
    // ETO_CLIPPED keeps the glyph inside the rectangle.
    const int32_t clip[4] = {0, 0, 64, 40};
    g.ex.WriteMem(rcp, clip, 16);
    g.ex.WriteMem(rcp + 8, &clip[0], 4); // right = 0: nothing may be drawn
    assert(G("ExtTextOutW", {dc, 30, 4, 4, rcp, g.W(u"H"), 1, 0}) == 1);
    std::vector<uint32_t> img2(64 * 40);
    g.ex.ReadMem(bits, img2.data(), img2.size() * 4);
    assert(img2 == img);

    assert(G("RemoveFontMemResourceEx", {fh}) == 1 && G("RemoveFontMemResourceEx", {fh}) == 0);
    // The font already created keeps drawing after its resource is removed.
    assert(G("GetGlyphOutlineW", {dc, 'H', GGO_GRAY8, gm2, 0, 0, mat}) != kGdiError);
    std::puts("[test_x64_user32_windows] gdi32 AddFontMemResourceEx, CreateFontIndirectW, GetTextMetricsW, GetGlyphOutlineW/A (GRAY8, BITMAP, METRICS), ExtTextOutW glyphs OK");
}

// LoadIconW from the module's own resources, in a hand-built PE32+ image mapped in guest memory:
// RT_GROUP_ICON by id, by name (any case) and by "#id"; LookupIconIdFromDirectoryEx picks the
// 32 x 32 entry (a PNG image, as AoMRT_s.exe stores all of its icons) over the 16 x 16 DIB; the
// handle is shared; a group with only the DIB decodes the DIB; the Win32 errors of a missing name,
// type and resource section.
std::vector<uint8_t> MakePng32(uint32_t w, uint32_t h, uint32_t rgba_seed) {
    std::vector<uint8_t> raw;
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(y & 1 ? 2 : 1);   // odd rows Up, even rows Sub
        for (uint32_t x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) raw.push_back(0);
    }
    // Build the rows unfiltered first, then filter them so the decoder must undo Sub / Up.
    std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4);
    for (uint32_t i = 0; i < w * h; ++i) {
        img[i * 4 + 0] = static_cast<uint8_t>(rgba_seed >> 24);
        img[i * 4 + 1] = static_cast<uint8_t>(rgba_seed >> 16);
        img[i * 4 + 2] = static_cast<uint8_t>(i);
        img[i * 4 + 3] = static_cast<uint8_t>(i % 3 == 0 ? 0 : 0xFF);
    }
    const size_t stride = static_cast<size_t>(w) * 4;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* out = raw.data() + y * (stride + 1) + 1;
        const uint8_t* cur = img.data() + y * stride;
        for (size_t i = 0; i < stride; ++i) {
            uint8_t pred = 0;
            if (y & 1) pred = y ? img[(y - 1) * stride + i] : 0;   // Up
            else pred = i >= 4 ? cur[i - 4] : 0;                    // Sub
            out[i] = static_cast<uint8_t>(cur[i] - pred);
        }
    }
    std::vector<uint8_t> z(compressBound(static_cast<uLong>(raw.size())));
    uLongf zl = static_cast<uLongf>(z.size());
    assert(compress(z.data(), &zl, raw.data(), static_cast<uLong>(raw.size())) == Z_OK);
    z.resize(zl);
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    auto be32 = [&png](uint32_t v) { for (int i = 3; i >= 0; --i) png.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    auto chunk = [&](const char* t, const std::vector<uint8_t>& d) {
        be32(static_cast<uint32_t>(d.size()));
        const size_t at = png.size();
        png.insert(png.end(), t, t + 4);
        png.insert(png.end(), d.begin(), d.end());
        be32(static_cast<uint32_t>(crc32(0, png.data() + at, static_cast<uInt>(4 + d.size()))));
    };
    std::vector<uint8_t> ihdr = {0, 0, 0, 0, 0, 0, 0, 0, 8, 6, 0, 0, 0};
    for (int i = 0; i < 4; ++i) { ihdr[i] = static_cast<uint8_t>(w >> (24 - 8 * i)); ihdr[4 + i] = static_cast<uint8_t>(h >> (24 - 8 * i)); }
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    return png;
}

void TestLoadIconFromResources() {
    Guest g;
    constexpr uint64_t kBase = 0x400000, kRsrc = 0x1000;
    assert(g.ex.MapRegion(kBase, 0x8000, "icon_module"));
    auto w8 = [&](uint64_t rva, uint8_t v) { g.ex.WriteMem(kBase + rva, &v, 1); };
    auto w16 = [&](uint64_t rva, uint16_t v) { g.ex.WriteMem(kBase + rva, &v, 2); };
    auto w32 = [&](uint64_t rva, uint32_t v) { g.ex.WriteU32(kBase + rva, v); };
    // Headers: MZ, e_lfanew 0x80, PE\0\0, IMAGE_OPTIONAL_HEADER64 (0x20B), 16 data directories.
    w16(0, 0x5A4D);
    w32(0x3C, 0x80);
    w32(0x80, 0x00004550);
    const uint64_t opt = 0x80 + 24;
    w16(opt, 0x20B);
    w32(opt + 108, 16);
    w32(opt + 112 + 16, kRsrc);   // IMAGE_DIRECTORY_ENTRY_RESOURCE
    w32(opt + 112 + 20, 0x1000);
    // Directory at rsrc offset `o` with `named` + `ids` entries {name, offsetToData}.
    auto dir = [&](uint32_t o, uint16_t named, std::vector<std::pair<uint32_t, uint32_t>> e) {
        w16(kRsrc + o + 12, named);
        w16(kRsrc + o + 14, static_cast<uint16_t>(e.size() - named));
        for (size_t i = 0; i < e.size(); ++i) {
            w32(kRsrc + o + 16 + 8 * i, e[i].first);
            w32(kRsrc + o + 20 + 8 * i, e[i].second);
        }
    };
    auto leaf = [&](uint32_t o, uint32_t rva, uint32_t size) { w32(kRsrc + o, rva); w32(kRsrc + o + 4, size); };
    constexpr uint32_t D = 0x80000000u, S = 0x80000000u;
    dir(0x000, 0, {{3, D | 0x100}, {14, D | 0x200}});                                  // RT_ICON, RT_GROUP_ICON
    dir(0x100, 0, {{1, D | 0x300}, {2, D | 0x320}});                                   // icon ids 1, 2
    dir(0x300, 0, {{0x409, 0x400}});
    dir(0x320, 0, {{0x409, 0x410}});
    dir(0x200, 1, {{S | 0x600, D | 0x340}, {101, D | 0x360}, {102, D | 0x380}});       // "MAINICON", 101, 102
    dir(0x340, 0, {{0x409, 0x420}});
    dir(0x360, 0, {{0x409, 0x420}});
    dir(0x380, 0, {{0x409, 0x430}});
    const std::u16string mainicon = u"MAINICON";
    w16(kRsrc + 0x600, static_cast<uint16_t>(mainicon.size()));
    g.ex.WriteMem(kBase + kRsrc + 0x602, mainicon.data(), 2 * mainicon.size());
    // Icon 1: 16 x 16 32-bit DIB (BITMAPINFOHEADER, height doubled, XOR then AND rows), color 0x11223344.
    std::vector<uint8_t> dib(40 + 16 * 16 * 4 + 16 * 4, 0);
    const uint32_t hdr[4] = {40, 16, 32, 0x00200001};   // biSize, biWidth, biHeight, planes 1 | bitcount 32
    std::memcpy(dib.data(), hdr, 16);
    for (int i = 0; i < 256; ++i) { const uint32_t c = 0x11223344; std::memcpy(dib.data() + 40 + 4 * i, &c, 4); }
    g.ex.WriteMem(kBase + 0x2100, dib.data(), dib.size());
    leaf(0x400, 0x2100, static_cast<uint32_t>(dib.size()));
    // Icon 2: 32 x 32 PNG.
    const std::vector<uint8_t> png = MakePng32(32, 32, 0xA0B00000u);
    g.ex.WriteMem(kBase + 0x3000, png.data(), png.size());
    leaf(0x410, 0x3000, static_cast<uint32_t>(png.size()));
    // Groups: {16x16 32bpp id 1, 32x32 32bpp id 2} and {16x16 id 1}.
    auto group = [&](uint32_t rva, std::vector<std::pair<uint8_t, uint16_t>> e) {
        w16(rva, 0); w16(rva + 2, 1); w16(rva + 4, static_cast<uint16_t>(e.size()));
        for (size_t i = 0; i < e.size(); ++i) {
            const uint32_t p = rva + 6 + 14 * static_cast<uint32_t>(i);
            w8(p, e[i].first); w8(p + 1, e[i].first); w16(p + 4, 1); w16(p + 6, 32); w32(p + 8, 1000); w16(p + 12, e[i].second);
        }
        return 6 + 14 * static_cast<uint32_t>(e.size());
    };
    leaf(0x420, 0x2000, group(0x2000, {{16, 1}, {32, 2}}));
    leaf(0x430, 0x2080, group(0x2080, {{16, 1}}));

    const uint64_t h = g.U("LoadIconW", {kBase, 101});
    assert(h != 0);
    assert(g.U("LoadIconW", {kBase, 101}) == h);                  // LR_SHARED
    assert(g.U("LoadIconW", {kBase, g.W(u"MAINICON")}) != 0);
    assert(g.U("LoadIconW", {kBase, g.W(u"mainIcon")}) == g.U("LoadIconW", {kBase, g.W(u"MAINICON")}));
    assert(g.U("LoadIconW", {kBase, g.W(u"#101")}) == h);
    auto img = g.win->cursor.Image(h);
    assert(img && img->is_icon && img->image.width == 32 && img->image.height == 32);   // the PNG, not the 16 x 16
    for (uint32_t i = 0; i < 32 * 32; ++i) {
        const uint8_t a = static_cast<uint8_t>(i % 3 == 0 ? 0 : 0xFF);
        assert(img->image.rgba[i * 4 + 0] == 0xA0 && img->image.rgba[i * 4 + 1] == 0xB0 &&
               img->image.rgba[i * 4 + 2] == static_cast<uint8_t>(i) && img->image.rgba[i * 4 + 3] == a);
        assert(img->and_mask[i] == (a != 0xFF ? 1 : 0));
        assert(img->xor_bgra[i] == ((static_cast<uint32_t>(a) << 24) | 0xA0B000u | static_cast<uint8_t>(i)));
    }
    const uint64_t h16 = g.U("LoadIconW", {kBase, 102});
    auto img16 = g.win->cursor.Image(h16);
    assert(h16 && h16 != h && img16 && img16->image.width == 16 && img16->xor_bgra[0] == 0x11223344u);
    // Errors as FindResource sets them.
    assert(g.U("LoadIconW", {kBase, 999}) == 0 && g.LastError() == 1814);              // ERROR_RESOURCE_NAME_NOT_FOUND
    assert(g.U("LoadIconW", {kBase, g.W(u"NOPE")}) == 0 && g.LastError() == 1814);
    assert(g.U("LoadIconW", {0, 999}) == 0 && g.LastError() == 1814);                   // not a system icon
    assert(g.U("LoadIconW", {0, 32512}) != 0);                                           // IDI_APPLICATION
    dir(0x000, 0, {{3, D | 0x100}});   // drop RT_GROUP_ICON
    assert(g.U("LoadIconW", {kBase, 103}) == 0 && g.LastError() == 1813);              // ERROR_RESOURCE_TYPE_NOT_FOUND
    w32(opt + 112 + 16, 0);   // no resource section
    assert(g.U("LoadIconW", {kBase, 104}) == 0 && g.LastError() == 1812);              // ERROR_RESOURCE_DATA_NOT_FOUND
    assert(g.U("LoadIconW", {kBase, 101}) == h);   // already loaded: still the shared handle
    std::puts("[test_x64_user32_windows] LoadIconW from module resources (RT_GROUP_ICON / RT_ICON, PNG and DIB, shared) OK");
}

void TestLoadCursorFromResources() {
    Guest g;
    constexpr uint64_t kBase = 0x400000, kRsrc = 0x1000;
    assert(g.ex.MapRegion(kBase, 0x8000, "cursor_module"));
    auto w16 = [&](uint64_t rva, uint16_t v) { g.ex.WriteMem(kBase + rva, &v, 2); };
    auto w32 = [&](uint64_t rva, uint32_t v) { g.ex.WriteU32(kBase + rva, v); };
    // PE32+ headers with resource directory at kRsrc.
    w16(0, 0x5A4D);
    w32(0x3C, 0x80);
    w32(0x80, 0x00004550);
    const uint64_t opt = 0x80 + 24;
    w16(opt, 0x20B);
    w32(opt + 108, 16);
    w32(opt + 112 + 16, kRsrc);   // IMAGE_DIRECTORY_ENTRY_RESOURCE
    w32(opt + 112 + 20, 0x1000);
    auto dir = [&](uint32_t o, uint16_t named, std::vector<std::pair<uint32_t, uint32_t>> e) {
        w16(kRsrc + o + 12, named);
        w16(kRsrc + o + 14, static_cast<uint16_t>(e.size() - named));
        for (size_t i = 0; i < e.size(); ++i) {
            w32(kRsrc + o + 16 + 8 * i, e[i].first);
            w32(kRsrc + o + 20 + 8 * i, e[i].second);
        }
    };
    auto leaf = [&](uint32_t o, uint32_t rva, uint32_t size) { w32(kRsrc + o, rva); w32(kRsrc + o + 4, size); };
    constexpr uint32_t D = 0x80000000u, S = 0x80000000u;
    dir(0x000, 0, {{1, D | 0x100}, {12, D | 0x200}});                                  // RT_CURSOR, RT_GROUP_CURSOR
    dir(0x100, 0, {{1, D | 0x300}, {2, D | 0x320}});                                   // cursor ids 1, 2
    dir(0x300, 0, {{0x409, 0x400}});
    dir(0x320, 0, {{0x409, 0x410}});
    dir(0x200, 1, {{S | 0x600, D | 0x340}, {201, D | 0x360}, {202, D | 0x380}});       // "CROSSHAIR", 201, 202
    dir(0x340, 0, {{0x409, 0x420}});
    dir(0x360, 0, {{0x409, 0x420}});
    dir(0x380, 0, {{0x409, 0x430}});
    const std::u16string cname = u"CROSSHAIR";
    w16(kRsrc + 0x600, static_cast<uint16_t>(cname.size()));
    g.ex.WriteMem(kBase + kRsrc + 0x602, cname.data(), 2 * cname.size());
    // Cursor 1: LOCALHEADER (hotspot 3, 5) + 16 x 16 32-bit DIB, color 0x11223344.
    std::vector<uint8_t> dib(4 + 40 + 16 * 16 * 4 + 16 * 4, 0);
    const uint16_t hot1[2] = {3, 5};
    std::memcpy(dib.data(), hot1, 4);
    const uint32_t hdr[4] = {40, 16, 32, 0x00200001};   // biSize, biWidth, biHeight, planes 1 | bitcount 32
    std::memcpy(dib.data() + 4, hdr, 16);
    for (int i = 0; i < 256; ++i) { const uint32_t c = 0x11223344; std::memcpy(dib.data() + 4 + 40 + 4 * i, &c, 4); }
    g.ex.WriteMem(kBase + 0x2100, dib.data(), dib.size());
    leaf(0x400, 0x2100, static_cast<uint32_t>(dib.size()));
    // Cursor 2: LOCALHEADER (hotspot 7, 11) + 32 x 32 PNG.
    const std::vector<uint8_t> png_body = MakePng32(32, 32, 0xC0D00000u);
    std::vector<uint8_t> png(4 + png_body.size());
    const uint16_t hot2[2] = {7, 11};
    std::memcpy(png.data(), hot2, 4);
    std::memcpy(png.data() + 4, png_body.data(), png_body.size());
    g.ex.WriteMem(kBase + 0x3000, png.data(), png.size());
    leaf(0x410, 0x3000, static_cast<uint32_t>(png.size()));
    // RT_GROUP_CURSOR (type 2): 16-bit wWidth, 16-bit wHeight (2 * pixel height), planes, bitCount, bytes, id.
    struct CurEntry { uint16_t w, h, id; };
    auto group = [&](uint32_t rva, std::vector<CurEntry> e) {
        w16(rva, 0); w16(rva + 2, 2); w16(rva + 4, static_cast<uint16_t>(e.size()));
        for (size_t i = 0; i < e.size(); ++i) {
            const uint32_t p = rva + 6 + 14 * static_cast<uint32_t>(i);
            w16(p, e[i].w);
            w16(p + 2, e[i].h);
            w16(p + 4, 1);
            w16(p + 6, 32);
            w32(p + 8, 1000);
            w16(p + 12, e[i].id);
        }
        return 6 + 14 * static_cast<uint32_t>(e.size());
    };
    leaf(0x420, 0x2000, group(0x2000, {{16, 32, 1}, {32, 64, 2}}));
    leaf(0x430, 0x2080, group(0x2080, {{16, 32, 1}}));

    const uint64_t h = g.U("LoadCursorW", {kBase, 201});
    assert(h != 0);
    assert(g.U("LoadCursorW", {kBase, 201}) == h);                  // LR_SHARED
    assert(g.U("LoadCursorW", {kBase, g.W(u"#201")}) == h);
    const uint64_t h_named = g.U("LoadCursorW", {kBase, g.W(u"CROSSHAIR")});
    assert(h_named != 0);
    assert(g.U("LoadCursorW", {kBase, g.W(u"crossHair")}) == h_named);
    auto img = g.win->cursor.Image(h);
    assert(img && !img->is_icon && img->image.width == 32 && img->image.height == 32);
    assert(img->image.hot_x == 7 && img->image.hot_y == 11);
    assert(img->image.rgba[0] == 0xC0 && img->image.rgba[1] == 0xD0);
    const uint64_t h16 = g.U("LoadCursorW", {kBase, 202});
    auto img16 = g.win->cursor.Image(h16);
    assert(h16 && h16 != h && img16 && !img16->is_icon && img16->image.width == 16 && img16->image.height == 16);
    assert(img16->image.hot_x == 3 && img16->image.hot_y == 5 && img16->xor_bgra[0] == 0x11223344u);
    g.U("SetCursor", {h});
    assert(g.win->cursor.Current() == h);
    // Errors as FindResource sets them.
    assert(g.U("LoadCursorW", {kBase, 999}) == 0 && g.LastError() == 1814);              // ERROR_RESOURCE_NAME_NOT_FOUND
    assert(g.U("LoadCursorW", {kBase, g.W(u"NOPE")}) == 0 && g.LastError() == 1814);
    assert(g.U("LoadCursorW", {0, 999}) == 0 && g.LastError() == 1814);                   // not a system cursor
    assert(g.U("LoadCursorW", {0, 0x7F00}) != 0);                                         // IDC_ARROW
    dir(0x000, 0, {{1, D | 0x100}});   // drop RT_GROUP_CURSOR
    assert(g.U("LoadCursorW", {kBase, 203}) == 0 && g.LastError() == 1813);              // ERROR_RESOURCE_TYPE_NOT_FOUND
    w32(opt + 112 + 16, 0);   // no resource section
    assert(g.U("LoadCursorW", {kBase, 204}) == 0 && g.LastError() == 1812);              // ERROR_RESOURCE_DATA_NOT_FOUND
    assert(g.U("LoadCursorW", {kBase, 201}) == h);   // already loaded: still the shared handle
    std::puts("[test_x64_user32_windows] LoadCursorW from module resources (RT_GROUP_CURSOR / RT_CURSOR, PNG and DIB, hotspot, shared) OK");
}

} // namespace

int main() {
    TestWindowLifecycle();
    TestThreadQueues();
    TestInput();
    TestDoubleClick();
    TestCursor();
    TestLoadIconFromResources();
    TestLoadCursorFromResources();
    TestClipboard();
    TestClipboardViewerChain();
    TestMessageBoxAndSecurity();
    TestWindowQueries();
    TestWindowEnumeration();
    TestGdiStockObjectsAndPalettes();
    TestGdiBitmapsAndDcs();
    TestGdiText();
    std::puts("[test_x64_user32_windows] OK");
    return 0;
}
