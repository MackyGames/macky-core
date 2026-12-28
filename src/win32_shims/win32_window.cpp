// USER32 window model shared by the x86 and x64 executors (see macky/win32_window.hpp).

#include "macky/win32_window.hpp"

#include "macky/win32_keyboard.hpp"
#include "macky/win32_ui_system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace macky::win32wnd {

namespace {

bool IsInput(uint32_t m) {
    return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_ACTIVATEAPP;
}
bool IsKey(uint32_t m) { return m >= WM_KEYFIRST && m <= WM_KEYLAST; }
bool IsMouse(uint32_t m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

} // namespace

void FrameInsets(uint32_t style, int32_t out[4]) {
    // One table for every metric the guest sees (GetSystemMetrics in x86 and x64).
    const auto border = static_cast<int32_t>(GuestSystemMetric(5, 0, 0));     // SM_CXBORDER
    const auto sizing = static_cast<int32_t>(GuestSystemMetric(32, 0, 0));    // SM_CXSIZEFRAME
    const auto caption = static_cast<int32_t>(GuestSystemMetric(4, 0, 0));    // SM_CYCAPTION
    int32_t f = 0;
    if (style & WS_CHILD) f = (style & WS_BORDER) ? border : 0;
    else if (style & WS_THICKFRAME) f = sizing;
    else if (style & (WS_BORDER | WS_DLGFRAME)) f = border;
    out[0] = out[1] = out[2] = out[3] = f;
    if ((style & WS_CAPTION) == WS_CAPTION) out[1] += caption;
}

int32_t Window::ClientW() const {
    if (client_is_window) return w;
    int32_t f[4];
    FrameInsets(style, f);
    return std::max(0, w - f[0] - f[2]);
}
int32_t Window::ClientH() const {
    if (client_is_window) return h;
    int32_t f[4];
    FrameInsets(style, f);
    return std::max(0, h - f[1] - f[3]);
}
void Window::ClientOrigin(int32_t* ox, int32_t* oy) const {
    int32_t f[4] = {};
    if (!client_is_window) FrameInsets(style, f);
    *ox = x + f[0];
    *oy = y + f[1];
}

// ---- SentMessage ---------------------------------------------------------------------------------

void SentMessage::Complete(uint64_t result) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        done_ = true;
        result_ = result;
    }
    cv_.notify_all();
}
bool SentMessage::Wait(uint32_t timeout_ms, uint64_t* result) {
    std::unique_lock<std::mutex> lock(mu_);
    if (timeout_ms == UINT32_MAX) cv_.wait(lock, [&] { return done_; });
    else cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return done_; });
    if (done_ && result) *result = result_;
    return done_;
}
bool SentMessage::Done() {
    std::lock_guard<std::mutex> lock(mu_);
    return done_;
}

// ---- HostInput -----------------------------------------------------------------------------------

void HostInput::Post(uint32_t message, uint64_t wparam, uint64_t lparam) {
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        events_.push_back(Event{message, wparam, lparam,
                                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count())});
        async_.OnInputMessage(message, static_cast<uint32_t>(wparam), static_cast<uint32_t>(lparam));
        pending_.store(true, std::memory_order_release);
        wake = wake_;
    }
    if (wake) wake();
}
bool HostInput::LastPendingMouse(uint64_t* lparam) {
    if (!pending_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (it->message >= WM_MOUSEFIRST && it->message <= WM_MOUSELAST && it->message != WM_MOUSEWHEEL &&
            it->message != WM_MOUSEHWHEEL) {
            *lparam = it->lparam;
            return true;
        }
    }
    return false;
}
void HostInput::Drain(std::vector<Event>& out) {
    if (!pending_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(mu_);
    out.insert(out.end(), events_.begin(), events_.end());
    events_.clear();
    pending_.store(false, std::memory_order_release);
}
int16_t HostInput::AsyncKeyState(uint32_t vk) {
    std::lock_guard<std::mutex> lock(mu_);
    return async_.GetKeyState(vk);
}
void HostInput::SetToggle(uint32_t vk, bool on) {
    std::lock_guard<std::mutex> lock(mu_);
    async_.SetToggle(vk, on);
    sync_.SetToggle(vk, on);
}
int16_t HostInput::SyncKeyState(uint32_t vk) {
    std::lock_guard<std::mutex> lock(mu_);
    return sync_.GetKeyState(vk);
}
void HostInput::SyncKeyboardState(uint8_t out[256]) {
    std::lock_guard<std::mutex> lock(mu_);
    sync_.GetKeyboardState(out);
}
void HostInput::AdvanceSync(uint32_t message, uint64_t wparam, uint64_t lparam) {
    std::lock_guard<std::mutex> lock(mu_);
    sync_.OnInputMessage(message, static_cast<uint32_t>(wparam), static_cast<uint32_t>(lparam));
}
void HostInput::SetCursorPos(int32_t x, int32_t y) {
    std::lock_guard<std::mutex> lock(mu_);
    cursor_x_ = x;
    cursor_y_ = y;
    cursor_known_ = true;
}
bool HostInput::CursorKnown() {
    std::lock_guard<std::mutex> lock(mu_);
    return cursor_known_;
}
void HostInput::CursorPos(int32_t* x, int32_t* y) {
    std::lock_guard<std::mutex> lock(mu_);
    *x = cursor_x_;
    *y = cursor_y_;
}
void HostInput::SetWake(std::function<void()> wake) {
    std::lock_guard<std::mutex> lock(mu_);
    wake_ = std::move(wake);
}

// ---- WindowManager -------------------------------------------------------------------------------

WindowManager::WindowManager(uint64_t first_hwnd, uint64_t step) : next_hwnd_(first_hwnd), step_(step) {
    trace_ = std::getenv("MACKY_TRACE_WND") != nullptr;
}

std::string WindowManager::ClassKey(const std::string& name, bool is_atom) {
    if (is_atom) return "#" + name;
    std::string s = name;
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

uint16_t WindowManager::RegisterClass(const std::string& name, bool is_atom, WndClass c) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = ClassKey(name, is_atom);
    if (classes_.count(key)) return 0; // ERROR_CLASS_ALREADY_EXISTS
    const uint16_t atom = next_atom_++;
    c.key = key;
    c.name_utf8 = name;
    c.atom = atom;
    classes_[key] = c;
    classes_["#" + std::to_string(atom)] = c;
    atoms_[atom] = key;
    if (trace_) std::fprintf(stderr, "[wnd] class '%s' atom=0x%x wndproc=0x%llx\n", key.c_str(), atom,
                             static_cast<unsigned long long>(c.wndproc));
    return atom;
}

bool WindowManager::UnregisterClass(const std::string& name, bool is_atom) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = classes_.find(ClassKey(name, is_atom));
    if (it == classes_.end()) return false;
    const uint16_t atom = it->second.atom;
    const std::string key = it->second.key;
    classes_.erase(key);
    classes_.erase("#" + std::to_string(atom));
    atoms_.erase(atom);
    return true;
}

bool WindowManager::FindClass(const std::string& name, bool is_atom, WndClass* out) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = classes_.find(ClassKey(name, is_atom));
    if (it == classes_.end()) return false;
    if (out) *out = it->second;
    return true;
}

uint64_t WindowManager::CreateWindow(Window w) {
    std::lock_guard<std::mutex> lock(mu_);
    w.hwnd = next_hwnd_;
    next_hwnd_ += step_;
    const uint64_t h = w.hwnd;
    windows_[h] = std::move(w);
    order_.push_back(h);
    return h;
}

Window* WindowManager::FindLocked(uint64_t hwnd) {
    auto it = windows_.find(hwnd);
    return it == windows_.end() ? nullptr : &it->second;
}

bool WindowManager::Snapshot(uint64_t hwnd, Window* out) {
    std::lock_guard<std::mutex> lock(mu_);
    Window* w = FindLocked(hwnd);
    if (w && out) *out = *w;
    return w != nullptr;
}

bool WindowManager::Exists(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    return FindLocked(hwnd) != nullptr;
}

void WindowManager::RemoveWindow(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    windows_.erase(hwnd);
    order_.erase(std::remove(order_.begin(), order_.end(), hwnd), order_.end());
    if (active_ == hwnd) active_ = 0;
    if (focus_ == hwnd) focus_ = 0;
    if (capture_ == hwnd) capture_ = 0;
    timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [&](const Timer& t) { return t.hwnd == hwnd && hwnd; }),
                  timers_.end());
    if (!hwnd) return;
    // Messages still queued for it are dropped, and so is a TrackMouseEvent request on it.
    for (auto& [tid, q] : queues_)
        q.posted.erase(std::remove_if(q.posted.begin(), q.posted.end(), [&](const Message& m) { return m.hwnd == hwnd; }),
                       q.posted.end());
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (it->second.hwnd == hwnd) it = tracks_.erase(it);
        else ++it;
    }
}

std::vector<uint64_t> WindowManager::Children(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<uint64_t> v;
    for (uint64_t h : order_) {
        const Window* w = FindLocked(h);
        if (w && w->parent == hwnd) v.push_back(h);
    }
    return v;
}

std::vector<uint64_t> WindowManager::TopLevelWindows() { return Children(0); }

uint64_t WindowManager::FindWindowByName(const std::string& class_key, const std::u16string* title) {
    std::lock_guard<std::mutex> lock(mu_);
    for (uint64_t h : order_) {
        const Window* w = FindLocked(h);
        if (!w || w->parent != 0) continue;
        if (!class_key.empty()) {
            auto it = classes_.find(class_key);
            if (it == classes_.end() || it->second.key != w->class_key) continue;
        }
        if (title && *title != w->title) continue;
        return h;
    }
    return 0;
}

uint64_t WindowManager::WindowFromPoint(int32_t x, int32_t y) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
        const Window* w = FindLocked(*it);
        if (!w || w->parent != 0 || !w->visible) continue;
        if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) return *it;
    }
    return 0;
}

uint32_t WindowManager::OwnerThread(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    const Window* w = FindLocked(hwnd);
    return w ? w->owner_tid : 0;
}

bool WindowManager::HasVisibleWindow(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [h, w] : windows_)
        if (w.owner_tid == tid && w.visible) return true;
    return false;
}

bool WindowManager::ScreenClientOrigin(uint64_t hwnd, int32_t* x, int32_t* y) {
    std::lock_guard<std::mutex> lock(mu_);
    const Window* w = FindLocked(hwnd);
    if (!w) return false;
    int32_t ox = 0, oy = 0;
    for (int depth = 0; w && depth < 32; ++depth) {
        int32_t cx, cy;
        w->ClientOrigin(&cx, &cy);
        ox += cx;
        oy += cy;
        if (!(w->style & WS_CHILD) || w->parent == 0) break;
        w = FindLocked(w->parent);
    }
    *x = ox;
    *y = oy;
    return true;
}

uint64_t WindowManager::TopLevelOf(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    return TopLevelLocked(hwnd);
}

void WindowManager::BringToTop(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!FindLocked(hwnd)) return;
    order_.erase(std::remove(order_.begin(), order_.end(), hwnd), order_.end());
    order_.push_back(hwnd);
}

uint64_t WindowManager::TopLevelLocked(uint64_t hwnd) {
    for (int i = 0; i < 64; ++i) {
        const Window* w = FindLocked(hwnd);
        if (!w) return 0;
        if (w->parent == 0 || (w->style & WS_CHILD) == 0) return hwnd;
        hwnd = w->parent;
    }
    return hwnd;
}

// Active top-level window; before anything was activated, the first top-level window created.
uint64_t WindowManager::ActiveLocked() {
    if (!app_active_) return 0;
    if (FindLocked(active_)) return active_;
    for (uint64_t h : order_) {
        const Window* w = FindLocked(h);
        if (w && w->parent == 0) return h;
    }
    return 0;
}
uint64_t WindowManager::FocusLocked() {
    if (!app_active_) return 0;
    if (FindLocked(focus_)) return focus_;
    return ActiveLocked();
}

void WindowManager::SetAppActive(bool active) {
    std::lock_guard<std::mutex> lock(mu_);
    app_active_ = active;
}
bool WindowManager::AppActive() {
    std::lock_guard<std::mutex> lock(mu_);
    return app_active_;
}
uint64_t WindowManager::ActiveWindow() {
    std::lock_guard<std::mutex> lock(mu_);
    return ActiveLocked();
}
uint64_t WindowManager::FocusWindow() {
    std::lock_guard<std::mutex> lock(mu_);
    return FocusLocked();
}
uint64_t WindowManager::SetActive(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t prev = ActiveLocked();
    if (FindLocked(hwnd)) {
        active_ = TopLevelLocked(hwnd);
        focus_ = hwnd;
    }
    return prev;
}
uint64_t WindowManager::SetFocus(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t prev = FocusLocked();
    if (hwnd == 0) focus_ = 0;
    else if (FindLocked(hwnd)) {
        focus_ = hwnd;
        active_ = TopLevelLocked(hwnd);
    }
    return prev;
}
uint64_t WindowManager::Capture() {
    std::lock_guard<std::mutex> lock(mu_);
    return FindLocked(capture_) ? capture_ : 0;
}
uint64_t WindowManager::SetCapture(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t prev = FindLocked(capture_) ? capture_ : 0;
    if (FindLocked(hwnd)) capture_ = hwnd;
    return prev;
}
uint64_t WindowManager::ReleaseCapture() {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t prev = FindLocked(capture_) ? capture_ : 0;
    capture_ = 0;
    return prev;
}

bool WindowManager::TrackMouse(uint32_t tid, uint64_t hwnd, uint32_t flags, uint32_t hover_ms, uint32_t now_ms) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!FindLocked(hwnd)) return false;
        if (flags & TME_CANCEL) {
            auto it = tracks_.find(tid);
            if (it != tracks_.end() && it->second.hwnd == hwnd) {
                it->second.flags &= ~(flags & (TME_HOVER | TME_LEAVE | TME_NONCLIENT));
                if (!(it->second.flags & (TME_HOVER | TME_LEAVE))) tracks_.erase(it);
            }
            return true;
        }
        MouseTrack& tr = tracks_[tid];
        if (tr.hwnd != hwnd) tr = MouseTrack{hwnd, 0u, kHoverDefaultMs}; // a new window replaces the tracked one
        tr.flags |= flags & (TME_HOVER | TME_LEAVE | TME_NONCLIENT);
        if (flags & TME_HOVER) tr.hover_ms = (hover_ms == 0xFFFFFFFFu || hover_ms == 0u) ? kHoverDefaultMs : hover_ms;
        if (!(flags & TME_LEAVE) || mouse_inside_) return true;
        // The pointer is already out of the window: Windows posts the WM_MOUSELEAVE right away.
        Message m;
        m.hwnd = hwnd;
        m.message = WM_MOUSELEAVE;
        m.time = now_ms;
        QueueLocked(tid).posted.push_back(m);
        tr.flags &= ~TME_LEAVE;
        if (!(tr.flags & (TME_HOVER | TME_NONCLIENT))) tracks_.erase(tid);
        ++work_seq_;
    }
    work_cv_.notify_all();
    return true;
}

WindowManager::MouseTrack WindowManager::QueryMouseTrack(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = tracks_.find(tid);
    if (it == tracks_.end() || !FindLocked(it->second.hwnd)) return MouseTrack{0, 0, 0};
    return it->second;
}

bool WindowManager::MouseInside() {
    std::lock_guard<std::mutex> lock(mu_);
    return mouse_inside_;
}

uint32_t WindowManager::RegisterWindowMessage(const std::string& name) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string key = name;
    for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto it = registered_messages_.find(key);
    if (it != registered_messages_.end()) return it->second;
    if (next_registered_message_ > 0xFFFFu) return 0;
    const uint32_t id = next_registered_message_++;
    registered_messages_[key] = id;
    return id;
}

WindowManager::ThreadQueue& WindowManager::QueueLocked(uint32_t tid) {
    auto it = queues_.find(tid);
    if (it != queues_.end()) return it->second;
    ThreadQueue& q = queues_[tid];
    for (uint32_t vk = 0; vk < 256; ++vk)
        if (toggles_[vk]) q.sync_keys.SetToggle(vk, true);
    return q;
}

bool WindowManager::PostToWindow(uint32_t caller_tid, const Message& m) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        uint32_t tid = caller_tid;
        if (m.hwnd) {
            const Window* w = FindLocked(m.hwnd);
            if (!w) return false;
            tid = w->owner_tid;
        }
        QueueLocked(tid).posted.push_back(m);
        ++work_seq_;
    }
    work_cv_.notify_all();
    return true;
}

bool WindowManager::PostToThread(uint32_t tid, const Message& m, bool create) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!create && !queues_.count(tid)) return false;
        Message t = m;
        t.hwnd = 0;
        QueueLocked(tid).posted.push_back(t);
        ++work_seq_;
    }
    work_cv_.notify_all();
    return true;
}

void WindowManager::PostQuit(uint32_t tid, uint64_t code) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ThreadQueue& q = QueueLocked(tid);
        q.quit = true;
        q.quit_code = code;
        ++work_seq_;
    }
    work_cv_.notify_all();
}

std::shared_ptr<SentMessage> WindowManager::QueueSent(uint32_t owner_tid, const Message& m) {
    auto s = std::make_shared<SentMessage>(m);
    {
        std::lock_guard<std::mutex> lock(mu_);
        QueueLocked(owner_tid).sent.push_back(s);
        ++work_seq_;
    }
    work_cv_.notify_all();
    return s;
}

std::shared_ptr<SentMessage> WindowManager::TakeSent(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = queues_.find(tid);
    if (it == queues_.end() || it->second.sent.empty()) return nullptr;
    auto s = it->second.sent.front();
    it->second.sent.pop_front();
    return s;
}

bool WindowManager::HasThreadQueue(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    return queues_.count(tid) != 0;
}

bool WindowManager::Matches(const Message& m, uint64_t hwnd_filter, uint32_t lo, uint32_t hi) {
    if (hwnd_filter == ~0ull || hwnd_filter == 0xFFFFFFFFull) {
        if (m.hwnd != 0) return false;
    } else if (hwnd_filter != 0 && m.hwnd != hwnd_filter) {
        return false;
    }
    if (lo == 0 && hi == 0) return true;
    return m.message >= lo && m.message <= hi;
}

// Host input goes to the queue of the thread that owns its target window: keyboard to the focus
// window, mouse to the capture window, else the active / first visible top-level window.
bool WindowManager::HostMouseToScreen(uint64_t lparam, int32_t* sx, int32_t* sy) {
    std::lock_guard<std::mutex> lock(mu_);
    uint64_t to = 0;
    if (FindLocked(capture_)) {
        to = capture_;
    } else if (const uint64_t a = ActiveLocked(); a && FindLocked(a) && FindLocked(a)->visible) {
        to = a;
    } else {
        for (uint64_t h : order_) {
            const Window* w = FindLocked(h);
            if (w && w->visible && w->parent == 0) { to = h; break; }
        }
    }
    const Window* w = FindLocked(to);
    if (!w) return false;
    int32_t ox, oy;
    w->ClientOrigin(&ox, &oy);
    *sx = ox + static_cast<int16_t>(lparam & 0xFFFF);
    *sy = oy + static_cast<int16_t>((lparam >> 16) & 0xFFFF);
    return true;
}

void WindowManager::RouteHostInputLocked(HostInput* input, uint64_t now_us) {
    if (!input || !input->Pending()) return;
    uint64_t target = 0;
    for (uint64_t h : order_) {
        const Window* w = FindLocked(h);
        if (w && w->visible && w->parent == 0) { target = h; break; }
    }
    if (!target) return; // no visible window yet: the input stays queued in HostInput
    std::vector<HostInput::Event> ev;
    input->Drain(ev);
    const auto now_ms = static_cast<uint32_t>(now_us / 1000u);
    for (const auto& e : ev) {
        if (e.message == WM_ACTIVATEAPP) app_active_ = e.wparam != 0;
        if (e.message == WM_MOUSELEAVE) {
            // The host's pointer left its window, so it left every guest window: a WM_MOUSELEAVE for
            // each thread that asked with TrackMouseEvent(TME_LEAVE), once per request.
            mouse_inside_ = false;
            for (auto it = tracks_.begin(); it != tracks_.end();) {
                const Window* tw = FindLocked(it->second.hwnd);
                if (!tw || !(it->second.flags & TME_LEAVE)) { ++it; continue; }
                Message m;
                m.hwnd = it->second.hwnd;
                m.message = WM_MOUSELEAVE;
                m.time = now_ms;
                input->CursorPos(&m.pt_x, &m.pt_y);
                QueueLocked(tw->owner_tid).posted.push_back(m);
                it->second.flags &= ~TME_LEAVE;
                if (!(it->second.flags & (TME_HOVER | TME_NONCLIENT))) it = tracks_.erase(it);
                else ++it;
            }
            continue;
        }
        if (IsMouse(e.message)) mouse_inside_ = true;
        uint64_t to = target;
        if (IsKey(e.message)) {
            const uint64_t f = FocusLocked();
            if (f) to = f;
        } else if (IsMouse(e.message)) {
            if (FindLocked(capture_)) to = capture_;
            else if (const uint64_t a = ActiveLocked(); a && FindLocked(a) && FindLocked(a)->visible) to = a;
        }
        const Window* w = FindLocked(to);
        if (!w) continue;
        Message m;
        m.hwnd = to;
        m.message = e.message;
        m.wparam = e.wparam;
        m.lparam = e.lparam;
        m.hw = true;
        m.time = now_ms;
        if (e.message == WM_LBUTTONDOWN || e.message == WM_RBUTTONDOWN || e.message == WM_MBUTTONDOWN) {
            // A window whose class has CS_DBLCLKS gets the second press as WM_xBUTTONDBLCLK (down + 2). A third press
            // starts again.
            auto far = [&](int shift) {
                return std::abs(static_cast<int16_t>(e.lparam >> shift) - static_cast<int16_t>(last_press_.lparam >> shift)) > kDoubleClickSlop;
            };
            const auto cls = classes_.find(w->class_key);
            if (cls != classes_.end() && (cls->second.style & CS_DBLCLKS) && last_press_.message == e.message &&
                last_press_.hwnd == to && e.host_ms - last_press_.host_ms <= kDoubleClickMs && !far(0) && !far(16)) {
                m.message = e.message + 2;
                last_press_ = {};
            } else {
                last_press_ = {e.message, to, e.host_ms, e.lparam};
            }
        }
        if (IsMouse(e.message) && e.message != WM_MOUSEWHEEL && e.message != WM_MOUSEHWHEEL) {
            // Client point -> screen point: the cursor position GetCursorPos reports.
            int32_t ox, oy;
            w->ClientOrigin(&ox, &oy);
            const auto cx = static_cast<int16_t>(e.lparam & 0xFFFF), cy = static_cast<int16_t>((e.lparam >> 16) & 0xFFFF);
            input->SetCursorPos(ox + cx, oy + cy);
        }
        input->CursorPos(&m.pt_x, &m.pt_y);
        QueueLocked(w->owner_tid).posted.push_back(m);
    }
}

bool WindowManager::NextMessage(uint32_t tid, uint64_t hwnd_filter, uint32_t lo, uint32_t hi, bool remove,
                                uint64_t now_us, HostInput* input, Message& out, const InputFilter* filter) {
    std::lock_guard<std::mutex> lock(mu_);
    RouteHostInputLocked(input, now_us);
    ThreadQueue& q = QueueLocked(tid);
    const auto now_ms = static_cast<uint32_t>(now_us / 1000u);
    // Generated messages carry the time of retrieval and the cursor position (GetMessagePos).
    auto stamp = [&](Message& m) {
        m.time = now_ms;
        if (input) input->CursorPos(&m.pt_x, &m.pt_y);
    };
    for (size_t i = 0; i < q.posted.size(); ++i) {
        if (!Matches(q.posted[i], hwnd_filter, lo, hi)) continue;
        if (filter && *filter && q.posted[i].hw && !q.posted[i].filtered) {
            q.posted[i].filtered = true;
            (*filter)(q.posted[i]);
        }
        out = q.posted[i];
        if (remove) {
            q.posted.erase(q.posted.begin() + static_cast<std::ptrdiff_t>(i));
            if (out.hw && IsInput(out.message))
                q.sync_keys.OnInputMessage(out.message, static_cast<uint32_t>(out.wparam), static_cast<uint32_t>(out.lparam));
        }
        return true;
    }
    for (uint64_t h : order_) {
        const Window* w = FindLocked(h);
        if (!w || w->owner_tid != tid || !w->visible || !w->invalid) continue;
        Message m;
        m.hwnd = h;
        m.message = WM_PAINT;
        if (!Matches(m, hwnd_filter, lo, hi)) continue;
        stamp(m);
        out = m;
        return true;
    }
    for (Timer& t : timers_) {
        if (t.owner_tid != tid || now_us < t.due_us) continue;
        Message m;
        m.hwnd = t.hwnd;
        m.message = WM_TIMER;
        m.wparam = t.id;
        m.lparam = t.proc;
        if (!Matches(m, hwnd_filter, lo, hi)) continue;
        stamp(m);
        out = m;
        if (remove) t.due_us = now_us + t.interval_us;
        return true;
    }
    if (q.quit) {
        Message m;
        m.message = WM_QUIT;
        m.wparam = q.quit_code;
        stamp(m);
        // WM_QUIT is retrieved whatever the filters (winuser.h GetMessage / PeekMessage remarks).
        out = m;
        if (remove) q.quit = false;
        return true;
    }
    return false;
}

uint64_t WindowManager::NextTimerDue(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    uint64_t due = UINT64_MAX;
    for (const Timer& t : timers_)
        if (t.owner_tid == tid && t.due_us < due) due = t.due_us;
    return due;
}

void WindowManager::WaitForWork(uint32_t tid, uint32_t timeout_ms) {
    (void)tid;
    std::unique_lock<std::mutex> lock(mu_);
    const uint64_t seen = work_seq_;
    work_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return work_seq_ != seen; });
}

void WindowManager::Wake() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++work_seq_;
    }
    work_cv_.notify_all();
}

int16_t WindowManager::SyncKeyState(uint32_t tid, uint32_t vk) {
    std::lock_guard<std::mutex> lock(mu_);
    return QueueLocked(tid).sync_keys.GetKeyState(vk);
}
void WindowManager::SyncKeyboardState(uint32_t tid, uint8_t out[256]) {
    std::lock_guard<std::mutex> lock(mu_);
    QueueLocked(tid).sync_keys.GetKeyboardState(out);
}
void WindowManager::SetSyncToggle(uint32_t vk, bool on) {
    std::lock_guard<std::mutex> lock(mu_);
    if (vk < 256) toggles_[vk] = on;
    for (auto& [tid, q] : queues_) q.sync_keys.SetToggle(vk, on);
}

uint64_t WindowManager::SetTimer(uint32_t tid, uint64_t hwnd, uint64_t id, uint32_t ms, uint64_t proc, uint64_t now_us) {
    std::lock_guard<std::mutex> lock(mu_);
    if (hwnd && !FindLocked(hwnd)) return 0;
    if (!hwnd) id = next_timer_id_++;
    timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [&](const Timer& t) { return t.hwnd == hwnd && t.id == id; }),
                  timers_.end());
    Timer t;
    t.hwnd = hwnd;
    t.id = id;
    t.proc = proc;
    t.owner_tid = tid;
    t.interval_us = static_cast<uint64_t>(ms < 10u ? 10u : ms) * 1000u; // USER_TIMER_MINIMUM
    t.due_us = now_us + t.interval_us;
    timers_.push_back(t);
    if (trace_) std::fprintf(stderr, "[wnd] SetTimer hwnd=0x%llx id=0x%llx ms=%u\n", static_cast<unsigned long long>(hwnd),
                             static_cast<unsigned long long>(id), ms);
    return id ? id : 1;
}

bool WindowManager::KillTimer(uint64_t hwnd, uint64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = timers_.begin(); it != timers_.end(); ++it) {
        if (it->hwnd == hwnd && it->id == id) {
            timers_.erase(it);
            return true;
        }
    }
    return false;
}

void WindowManager::Invalidate(uint64_t hwnd) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (hwnd == 0) {
            for (auto& [h, w] : windows_) w.invalid = true;
        } else if (Window* w = FindLocked(hwnd)) {
            w->invalid = true;
        }
        ++work_seq_;
    }
    work_cv_.notify_all();
}

void WindowManager::Validate(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    if (Window* w = FindLocked(hwnd)) w->invalid = false;
}

std::vector<Message> WindowManager::ShowMessages(const Window& w, uint32_t tid, bool activate, bool with_size) {
    std::vector<Message> v;
    auto add = [&](uint32_t msg, uint64_t wp, uint64_t lp) {
        Message m;
        m.hwnd = w.hwnd;
        m.message = msg;
        m.wparam = wp;
        m.lparam = lp;
        v.push_back(m);
    };
    add(WM_SHOWWINDOW, 1, 0);
    if (activate && w.parent == 0) {
        add(WM_ACTIVATEAPP, 1, tid);
        add(WM_NCACTIVATE, 1, 0);
        add(WM_ACTIVATE, 1, 0); // WA_ACTIVE
        add(WM_SETFOCUS, 0, 0);
    }
    if (with_size) {
        const bool icon = w.state == SIZE_MINIMIZED; // the client area of an icon is empty
        add(WM_SIZE, static_cast<uint64_t>(w.state), icon ? 0 : SizeLParam(w.ClientW(), w.ClientH()));
        int32_t cx, cy;
        w.ClientOrigin(&cx, &cy);
        add(WM_MOVE, 0, SizeLParam(cx, cy));
    }
    return v;
}

void WindowManager::SetHooks(HostWindowHooks hooks) {
    std::lock_guard<std::mutex> lock(mu_);
    hooks_ = std::move(hooks);
}
HostWindowHooks WindowManager::Hooks() {
    std::lock_guard<std::mutex> lock(mu_);
    return hooks_;
}
void* WindowManager::LayerForHwnd(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    for (int i = 0; i < 64; ++i) {
        const Window* w = FindLocked(hwnd);
        if (!w) return nullptr;
        if (w->layer) return w->layer;
        if (!w->parent) return nullptr;
        hwnd = w->parent;
    }
    return nullptr;
}

// ---- CursorModel ---------------------------------------------------------------------------------

CursorModel::CursorModel() : current_(kSystemCursorBase + kIdcArrow) {}

uint64_t CursorModel::LoadSystem(uint32_t idc) { return IsSystemCursorId(idc) ? kSystemCursorBase + idc : 0; }

uint64_t CursorModel::AddImage(std::shared_ptr<const DecodedWinCursor> img) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t h = next_;
    next_ += 4;
    images_[h] = std::move(img);
    return h;
}

std::shared_ptr<const DecodedWinCursor> CursorModel::Image(uint64_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = images_.find(h);
    return it == images_.end() ? nullptr : it->second;
}

bool CursorModel::IsCursor(uint64_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    return images_.count(h) || (h > kSystemCursorBase && IsSystemCursorId(static_cast<uint32_t>(h - kSystemCursorBase)));
}

bool CursorModel::Destroy(uint64_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    if (h == current_) return false; // Win32 refuses to destroy the cursor in use
    return images_.erase(h) != 0 || (h > kSystemCursorBase && IsSystemCursorId(static_cast<uint32_t>(h - kSystemCursorBase)));
}

void CursorModel::PublishLocked() {
    const bool visible = show_count_ >= 0 && current_ != 0;
    auto it = images_.find(current_);
    if (it != images_.end()) PublishHostCursorDecoded(*it->second, visible);
    else if (current_ > kSystemCursorBase && IsSystemCursorId(static_cast<uint32_t>(current_ - kSystemCursorBase)))
        PublishHostSystemCursor(static_cast<uint32_t>(current_ - kSystemCursorBase), visible);
    else PublishHostSystemCursor(kIdcArrow, visible);
}

uint64_t CursorModel::Set(uint64_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t prev = current_;
    current_ = h;
    if (prev != h) PublishLocked();
    return prev;
}
uint64_t CursorModel::Current() {
    std::lock_guard<std::mutex> lock(mu_);
    return current_;
}
int32_t CursorModel::Show(bool show) {
    std::lock_guard<std::mutex> lock(mu_);
    const bool was = show_count_ >= 0;
    show_count_ += show ? 1 : -1;
    if (was != (show_count_ >= 0)) PublishHostCursorVisibility(show_count_ >= 0 && current_ != 0);
    return show_count_;
}
int32_t CursorModel::ShowCount() {
    std::lock_guard<std::mutex> lock(mu_);
    return show_count_;
}
bool CursorModel::Visible() {
    std::lock_guard<std::mutex> lock(mu_);
    return show_count_ >= 0 && current_ != 0;
}
void CursorModel::SetClip(bool clipped, const int32_t rect[4]) {
    std::lock_guard<std::mutex> lock(mu_);
    clipped_ = clipped;
    if (clipped) std::memcpy(clip_, rect, sizeof(clip_));
}
bool CursorModel::Clip(int32_t rect[4]) {
    std::lock_guard<std::mutex> lock(mu_);
    if (clipped_) std::memcpy(rect, clip_, sizeof(clip_));
    return clipped_;
}

// ---- Clipboard -----------------------------------------------------------------------------------

bool Clipboard::Open(uint64_t hwnd, uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    if (open_ && open_tid_ != tid) return false; // ERROR_ACCESS_DENIED: another thread has it open
    if (!open_) changed_ = false;
    open_ = true;
    open_tid_ = tid;
    open_hwnd_ = hwnd;
    return true;
}
bool Clipboard::Close(uint32_t tid, bool* changed) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!open_ || open_tid_ != tid) return false; // ERROR_CLIPBOARD_NOT_OPEN
    open_ = false;
    if (changed) *changed = changed_;
    changed_ = false;
    return true;
}
bool Clipboard::IsOpenBy(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    return open_ && open_tid_ == tid;
}
bool Clipboard::Empty(uint32_t tid) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!open_ || open_tid_ != tid) return false;
    data_.clear();
    changed_ = true;
    return true;
}
bool Clipboard::SetText(const std::u16string& text, const HostWindowHooks& hooks) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        data_.erase(CF_UNICODETEXT);
        changed_ = true;
    }
    const bool ok = hooks.set_clipboard_text ? hooks.set_clipboard_text(text) : HostPasteboardSetText(text);
    MarkHostSeen(ChangeCount(hooks)); // the guest's own copy: its viewers hear of it at CloseClipboard
    return ok;
}
bool Clipboard::HostPollDue(uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    if (host_polled_ && now_ms - host_polled_ms_ < host_poll_ms_) return false;
    host_polled_ = true;
    host_polled_ms_ = now_ms;
    return true;
}
bool Clipboard::TakeHostChange(const HostWindowHooks& hooks) {
    const int64_t count = ChangeCount(hooks);
    std::lock_guard<std::mutex> lock(mu_);
    const bool changed = host_known_ && count != host_seen_;
    host_known_ = true;
    host_seen_ = count;
    return changed;
}
void Clipboard::NoteHostChange(const HostWindowHooks& hooks) { MarkHostSeen(ChangeCount(hooks)); }
void Clipboard::MarkHostSeen(int64_t count) {
    std::lock_guard<std::mutex> lock(mu_);
    host_known_ = true;
    host_seen_ = count;
}
void Clipboard::SetHostPollIntervalMs(uint32_t ms) {
    std::lock_guard<std::mutex> lock(mu_);
    host_poll_ms_ = ms;
    host_polled_ = false;
}
int64_t Clipboard::ChangeCount(const HostWindowHooks& hooks) {
    if (hooks.clipboard_change_count) return hooks.clipboard_change_count();
    if (hooks.get_clipboard_text || hooks.set_clipboard_text) return 0; // custom board without a counter
    return HostPasteboardChangeCount();
}
uint64_t Clipboard::AddViewer(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t next = viewers_.empty() ? 0 : viewers_.front();
    viewers_.insert(viewers_.begin(), hwnd);
    return next;
}
bool Clipboard::RemoveViewer(uint64_t hwnd) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = std::find(viewers_.begin(), viewers_.end(), hwnd);
    if (it == viewers_.end()) return false;
    viewers_.erase(it);
    return true;
}
std::vector<uint64_t> Clipboard::Viewers() {
    std::lock_guard<std::mutex> lock(mu_);
    return viewers_;
}
std::u16string Clipboard::TextFromGuest(uint32_t format, const uint8_t* bytes, size_t size) {
    std::u16string raw;
    if (format == CF_UNICODETEXT) {
        for (size_t i = 0; i + 1 < size; i += 2) {
            const auto ch = static_cast<char16_t>(bytes[i] | (bytes[i + 1] << 8));
            if (!ch) break;
            raw.push_back(ch);
        }
    } else {
        for (size_t i = 0; i < size && bytes[i]; ++i) raw.push_back(static_cast<char16_t>(win32kbd::Cp1252ToUtf16(bytes[i])));
    }
    // CRLF (and a lone CR) -> LF: the Mac side of the clipboard uses LF.
    std::u16string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == u'\r') {
            if (i + 1 < raw.size() && raw[i + 1] == u'\n') continue;
            out.push_back(u'\n');
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}
std::vector<uint8_t> Clipboard::TextToGuest(uint32_t format, const std::u16string& host_text) {
    std::u16string crlf;
    crlf.reserve(host_text.size() + host_text.size() / 16);
    for (size_t i = 0; i < host_text.size(); ++i) {
        const char16_t c = host_text[i];
        if (c == u'\r' && i + 1 < host_text.size() && host_text[i + 1] == u'\n') continue; // already CRLF
        if (c == u'\n' || c == u'\r') { crlf.push_back(u'\r'); crlf.push_back(u'\n'); }
        else crlf.push_back(c);
    }
    std::vector<uint8_t> out;
    if (format == CF_UNICODETEXT) {
        out.resize((crlf.size() + 1) * 2, 0);
        for (size_t i = 0; i < crlf.size(); ++i) {
            out[2 * i] = static_cast<uint8_t>(crlf[i] & 0xFF);
            out[2 * i + 1] = static_cast<uint8_t>(crlf[i] >> 8);
        }
        return out;
    }
    for (size_t i = 0; i < crlf.size(); ++i) {
        const char16_t c = crlf[i];
        uint8_t b = '?';
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < crlf.size()) ++i; // a surrogate pair is one '?'
        else if (!win32kbd::Utf16ToCp1252(c, b)) b = '?';
        out.push_back(b);
    }
    out.push_back(0);
    return out;
}
bool Clipboard::GetText(std::u16string* out, const HostWindowHooks& hooks) {
    return hooks.get_clipboard_text ? hooks.get_clipboard_text(out) : HostPasteboardGetText(out);
}
bool Clipboard::HasText(const HostWindowHooks& hooks) {
    std::u16string s;
    return GetText(&s, hooks);
}
void Clipboard::SetData(uint32_t format, std::vector<uint8_t> bytes) {
    std::lock_guard<std::mutex> lock(mu_);
    data_[format] = std::move(bytes);
    changed_ = true;
}
bool Clipboard::GetData(uint32_t format, std::vector<uint8_t>* out) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = data_.find(format);
    if (it == data_.end()) return false;
    if (out) *out = it->second;
    return true;
}
bool Clipboard::HasFormat(uint32_t format) {
    std::lock_guard<std::mutex> lock(mu_);
    return data_.count(format) != 0;
}

// ---- UTF helpers ---------------------------------------------------------------------------------

std::string Utf16ToUtf8(const std::u16string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) o.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            o.push_back(static_cast<char>(0xC0 | (c >> 6)));
            o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            o.push_back(static_cast<char>(0xE0 | (c >> 12)));
            o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            o.push_back(static_cast<char>(0xF0 | (c >> 18)));
            o.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return o;
}

std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<uint8_t>(s[i]);
        uint32_t c = 0;
        size_t n = 1;
        if (b < 0x80) c = b;
        else if ((b >> 5) == 6 && i + 1 < s.size()) { c = ((b & 0x1F) << 6) | (s[i + 1] & 0x3F); n = 2; }
        else if ((b >> 4) == 14 && i + 2 < s.size()) { c = ((b & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F); n = 3; }
        else if ((b >> 3) == 30 && i + 3 < s.size()) {
            c = ((b & 0x07) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
            n = 4;
        } else c = 0xFFFD;
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            o.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
            o.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            o.push_back(static_cast<char16_t>(c));
        }
    }
    return o;
}

} // namespace macky::win32wnd
