// USER32 / OLE32 / SHELL32 "system" shims: SystemParametersInfo, GetSystemMetrics, the Win32
// clipboard over the host pasteboard, GUID strings, special folders and IMalloc.
#include "x86_shims_ui_system.hpp"

#include "x86_com.hpp"
#include "macky/host_dialog.hpp"
#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_ui_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kErrorAccessDenied = 5u;
constexpr uint32_t kErrorInvalidParameter = 87u;
constexpr uint32_t kErrorNoAccess = 998u;
constexpr uint32_t kErrorClipboardNotOpen = 1418u;
constexpr uint32_t kEInvalidArg = 0x80070057u;
constexpr uint32_t kCoEIidString = 0x80040151u;
constexpr uint32_t kCoEClassString = 0x800401F3u;

// ---------------------------------------------------------------------------------------------
// SystemParametersInfo
// ---------------------------------------------------------------------------------------------
struct SpiState {
    uint32_t wheel_lines = 3;     // SPI_GETWHEELSCROLLLINES (Windows default; macOS has no line count)
    uint32_t screensave = 1;      // SPI_GETSCREENSAVEACTIVE
    uint32_t sticky_flags = 0x1FEu;
    uint32_t filter_flags = 0x7Eu, filter_wait = 1000, filter_delay = 1000, filter_repeat = 500, filter_bounce = 0;
    uint32_t toggle_flags = 0x3Au;
    uint32_t access_flags = 0x2u, access_timeout = 300000;
};
std::mutex g_spi_mu;
SpiState g_spi;

// What SPI_GET* writes through a plain pointer: a DWORD/UINT/BOOL.
bool SimpleSpiValue(uint32_t action, uint32_t& v) {
    switch (action) {
        case 0x01: v = 1; return true;        // SPI_GETBEEP
        case 0x05: v = 1; return true;        // SPI_GETBORDER
        case 0x0A: v = 31; return true;       // SPI_GETKEYBOARDSPEED
        case 0x0E: v = 300; return true;      // SPI_GETSCREENSAVETIMEOUT (seconds)
        case 0x12: v = 0; return true;        // SPI_GETGRIDGRANULARITY
        case 0x16: v = 1; return true;        // SPI_GETKEYBOARDDELAY
        case 0x1B: v = 0; return true;        // SPI_GETMENUDROPALIGNMENT
        case 0x26: v = 1; return true;        // SPI_GETDRAGFULLWINDOWS
        case 0x38: v = 0; return true;        // SPI_GETSHOWSOUNDS
        case 0x46: v = 0; return true;        // SPI_GETSCREENREADER
        case 0x4A: v = 1; return true;        // SPI_GETFONTSMOOTHING
        case 0x5F: v = 0; return true;        // SPI_GETSNAPTODEFBUTTON
        case 0x62: v = 4; return true;        // SPI_GETMOUSEHOVERWIDTH
        case 0x64: v = 4; return true;        // SPI_GETMOUSEHOVERHEIGHT
        case 0x66: v = 400; return true;      // SPI_GETMOUSEHOVERTIME
        case 0x6A: v = 400; return true;      // SPI_GETMENUSHOWDELAY
        case 0x70: v = 10; return true;       // SPI_GETMOUSESPEED
        case 0x1000: v = 0; return true;      // SPI_GETACTIVEWINDOWTRACKING
        case 0x1006: v = 1; return true;      // SPI_GETLISTBOXSMOOTHSCROLLING
        case 0x2000: v = 200000; return true; // SPI_GETFOREGROUNDLOCKTIMEOUT
        default: return false;
    }
}

bool SpiFail(HybridCpuState& cpu, uint32_t error) {
    SetLastError(error);
    cpu.regs[0] = 0u;
    return true;
}

// Reads a {cbSize, ...} struct, checks uiParam and cbSize against `size` like Windows does.
bool SpiReadStruct(X86HybridExecutor& exec, uint32_t param, uint32_t pv, uint32_t size, std::vector<uint32_t>& words) {
    if (!pv || param != size) return false;
    words.assign(size / 4u, 0);
    if (!exec.ReadGuestBytes(pv, words.data(), size)) return false;
    return words[0] == size;
}

bool SystemParametersInfo(HybridCpuState& cpu, X86HybridExecutor& exec) {
    uint32_t a[4]{};
    for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
    const uint32_t action = a[0], param = a[1], pv = a[2];
    std::lock_guard<std::mutex> lock(g_spi_mu);
    auto ok = [&] { SetLastError(0u); cpu.regs[0] = 1u; return true; };
    auto put32 = [&](uint32_t v) {
        if (!pv || !exec.WriteGuestU32(pv, v)) return SpiFail(cpu, pv ? kErrorNoAccess : kErrorInvalidParameter);
        return ok();
    };
    std::vector<uint32_t> w;
    uint32_t simple = 0;
    switch (action) {
        case 0x03: { // SPI_GETMOUSE: threshold 1, threshold 2, acceleration
            const uint32_t m[3] = {6, 10, 1};
            if (!pv || !exec.WriteGuestBytes(pv, m, sizeof(m))) return SpiFail(cpu, kErrorInvalidParameter);
            return ok();
        }
        case 0x10: return put32(g_spi.screensave);      // SPI_GETSCREENSAVEACTIVE
        case 0x11: g_spi.screensave = param ? 1u : 0u; return ok(); // SPI_SETSCREENSAVEACTIVE (state only)
        case 0x30: { // SPI_GETWORKAREA: the work area is the whole desktop (no taskbar)
            uint32_t sw = 0, sh = 0;
            GetHostPrimaryDisplaySize(sw, sh);
            const uint32_t rc[4] = {0u, 0u, sw, sh};
            if (!pv || !exec.WriteGuestBytes(pv, rc, sizeof(rc))) return SpiFail(cpu, kErrorInvalidParameter);
            return ok();
        }
        case 0x68: return put32(g_spi.wheel_lines);     // SPI_GETWHEELSCROLLLINES
        case 0x69: g_spi.wheel_lines = param; return ok(); // SPI_SETWHEELSCROLLLINES (state only)
        // Accessibility shortcuts: the game reads them, switches the hotkeys off while it runs and
        // restores them on exit. We only remember what it wrote; macOS is never touched.
        case 0x3A: // SPI_GETSTICKYKEYS {cbSize, dwFlags}
            if (!SpiReadStruct(exec, param, pv, 8, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = g_spi.sticky_flags;
            exec.WriteGuestBytes(pv, w.data(), 8);
            return ok();
        case 0x3B: // SPI_SETSTICKYKEYS
            if (!SpiReadStruct(exec, param, pv, 8, w)) return SpiFail(cpu, kErrorInvalidParameter);
            g_spi.sticky_flags = w[1];
            return ok();
        case 0x32: // SPI_GETFILTERKEYS {cbSize, dwFlags, iWaitMSec, iDelayMSec, iRepeatMSec, iBounceMSec}
            if (!SpiReadStruct(exec, param, pv, 24, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = g_spi.filter_flags; w[2] = g_spi.filter_wait; w[3] = g_spi.filter_delay;
            w[4] = g_spi.filter_repeat; w[5] = g_spi.filter_bounce;
            exec.WriteGuestBytes(pv, w.data(), 24);
            return ok();
        case 0x33: // SPI_SETFILTERKEYS
            if (!SpiReadStruct(exec, param, pv, 24, w)) return SpiFail(cpu, kErrorInvalidParameter);
            g_spi.filter_flags = w[1]; g_spi.filter_wait = w[2]; g_spi.filter_delay = w[3];
            g_spi.filter_repeat = w[4]; g_spi.filter_bounce = w[5];
            return ok();
        case 0x34: // SPI_GETTOGGLEKEYS {cbSize, dwFlags}
            if (!SpiReadStruct(exec, param, pv, 8, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = g_spi.toggle_flags;
            exec.WriteGuestBytes(pv, w.data(), 8);
            return ok();
        case 0x35: // SPI_SETTOGGLEKEYS
            if (!SpiReadStruct(exec, param, pv, 8, w)) return SpiFail(cpu, kErrorInvalidParameter);
            g_spi.toggle_flags = w[1];
            return ok();
        case 0x3C: // SPI_GETACCESSTIMEOUT {cbSize, dwFlags, iTimeOutMSec}
            if (!SpiReadStruct(exec, param, pv, 12, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = g_spi.access_flags; w[2] = g_spi.access_timeout;
            exec.WriteGuestBytes(pv, w.data(), 12);
            return ok();
        case 0x3D: // SPI_SETACCESSTIMEOUT
            if (!SpiReadStruct(exec, param, pv, 12, w)) return SpiFail(cpu, kErrorInvalidParameter);
            g_spi.access_flags = w[1]; g_spi.access_timeout = w[2];
            return ok();
        case 0x48: // SPI_GETANIMATION {cbSize = 8, iMinAnimate}
            if (!SpiReadStruct(exec, param, pv, 8, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = 1;
            exec.WriteGuestBytes(pv, w.data(), 8);
            return ok();
        case 0x42: // SPI_GETHIGHCONTRAST {cbSize = 12, dwFlags, lpszDefaultScheme}: off
            if (!SpiReadStruct(exec, param, pv, 12, w)) return SpiFail(cpu, kErrorInvalidParameter);
            w[1] = 0; w[2] = 0;
            exec.WriteGuestBytes(pv, w.data(), 12);
            return ok();
        default:
            if (SimpleSpiValue(action, simple)) return put32(simple);
            return SpiFail(cpu, kErrorInvalidParameter); // unknown action: FALSE like Windows
    }
}

// ---------------------------------------------------------------------------------------------
// Text conversion for the clipboard
// ---------------------------------------------------------------------------------------------
std::string NormalizeNewlinesToLf(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') continue; // CRLF: the LF follows
            out.push_back('\n');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string LfToCrlf(const std::string& s) {
    std::string out;
    out.reserve(s.size() + s.size() / 16);
    for (char c : s) {
        if (c == '\n') out.push_back('\r');
        out.push_back(c);
    }
    return out;
}

std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0 && i + 3 < s.size()) { cp = (c & 7u) << 18 | (s[i + 1] & 0x3Fu) << 12 | (s[i + 2] & 0x3Fu) << 6 | (s[i + 3] & 0x3Fu); n = 4; }
        else if (c >= 0xE0 && i + 2 < s.size()) { cp = (c & 0xFu) << 12 | (s[i + 1] & 0x3Fu) << 6 | (s[i + 2] & 0x3Fu); n = 3; }
        else if (c >= 0xC0 && i + 1 < s.size()) { cp = (c & 0x1Fu) << 6 | (s[i + 1] & 0x3Fu); n = 2; }
        i += n;
        if (cp >= 0x10000u) {
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

// UTF-8 -> cp1252 bytes (unmappable characters become '?'), control characters kept.
std::string Utf8ToCp1252String(const std::string& s) {
    std::string out;
    const std::u16string w = Utf8ToUtf16(s);
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t cp = w[i];
        bool pair = false;
        if (cp >= 0xD800u && cp < 0xDC00u && i + 1 < w.size()) { pair = true; ++i; }
        uint8_t b = '?';
        if (!pair && win32kbd::Utf16ToCp1252(cp, b)) out.push_back(static_cast<char>(b));
        else out.push_back('?');
    }
    return out;
}

constexpr uint32_t kCfText = 1u, kCfOemText = 7u, kCfUnicodeText = 13u;
bool IsTextFormat(uint32_t f) { return f == kCfText || f == kCfOemText || f == kCfUnicodeText; }

// ---------------------------------------------------------------------------------------------
// Clipboard (OpenClipboard & co.)
// ---------------------------------------------------------------------------------------------
struct ClipState {
    std::mutex mu;
    const X86HybridExecutor* exec = nullptr;
    const HostClipboard* backend = nullptr;
    bool open = false;
    uint32_t open_tid = 0;
    bool changed_in_session = false;
    int64_t synced = -1;                  // pasteboard change count we have accounted for
    std::map<uint32_t, uint32_t> handles; // format -> guest memory handle (set by the guest or made by us)
    std::set<uint32_t> synthesized;       // formats whose handle we allocated
    std::vector<uint32_t> viewers;        // clipboard viewer chain, head first
};
ClipState g_clip;

void DropHandles(ClipState& c, X86HybridExecutor& exec) {
    for (const auto& [fmt, h] : c.handles) if (h) exec.HeapFreeBlock(h);
    c.handles.clear();
    c.synthesized.clear();
}

// Binds the state to this executor and clipboard; anything the pasteboard changed behind our back
// (another app copied something) invalidates the handles we hold.
std::shared_ptr<HostClipboard> SyncClip(ClipState& c, X86HybridExecutor& exec) {
    std::shared_ptr<HostClipboard> cb = GetHostClipboard();
    if (c.exec != &exec || c.backend != cb.get()) {
        c.handles.clear();
        c.synthesized.clear();
        c.exec = &exec;
        c.backend = cb.get();
        c.open = false;
        c.changed_in_session = false;
        c.viewers.clear();
        c.synced = cb->ChangeCount();
        return cb;
    }
    const int64_t cc = cb->ChangeCount();
    if (cc != c.synced) {
        DropHandles(c, exec);
        c.synced = cc;
    }
    return cb;
}

bool ReadGuestText(X86HybridExecutor& exec, uint32_t fmt, uint32_t h, std::string& utf8) {
    if (!h) return false;
    uint32_t size = exec.HeapBlockSize(h);
    if (size == 0xFFFFFFFFu) size = 1u << 16;
    if (fmt == kCfUnicodeText) {
        std::u16string w;
        for (uint32_t i = 0; i + 1 < size; i += 2) {
            uint16_t ch = 0;
            if (!exec.ReadGuestBytes(h + i, &ch, 2) || ch == 0) break;
            w.push_back(static_cast<char16_t>(ch));
        }
        utf8 = GuestUtf16ToUtf8(w);
    } else {
        utf8 = AnsiToUtf8(exec.ReadGuestCString(h, size), 1252); // CF_OEMTEXT is approximated as cp1252
    }
    utf8 = NormalizeNewlinesToLf(utf8);
    return true;
}

uint32_t MakeGuestText(X86HybridExecutor& exec, uint32_t fmt, const std::string& utf8_lf) {
    const std::string crlf = LfToCrlf(utf8_lf);
    std::vector<uint8_t> bytes;
    if (fmt == kCfUnicodeText) {
        const std::u16string w = Utf8ToUtf16(crlf);
        bytes.resize((w.size() + 1) * 2, 0);
        std::memcpy(bytes.data(), w.data(), w.size() * 2);
    } else {
        const std::string a = Utf8ToCp1252String(crlf);
        bytes.assign(a.begin(), a.end());
        bytes.push_back(0);
    }
    const uint32_t h = exec.HeapAllocBlock(static_cast<uint32_t>(bytes.size()), true);
    if (h) exec.WriteGuestBytes(h, bytes.data(), bytes.size());
    return h;
}

void NotifyViewer(ClipState& c, X86HybridExecutor& exec) {
    if (!c.viewers.empty()) exec.PostHostWindowEvent(0x0308u /* WM_DRAWCLIPBOARD */, 0u, 0u);
}

// ---------------------------------------------------------------------------------------------
// IMalloc (SHGetMalloc)
// ---------------------------------------------------------------------------------------------
uint32_t g_imalloc_va = 0;
const X86HybridExecutor* g_imalloc_exec = nullptr;

uint32_t GetImalloc(X86HybridExecutor& exec) {
    if (g_imalloc_exec == &exec && g_imalloc_va) return g_imalloc_va;
    using com::Method;
    // IID_IUnknown {00000000-0000-0000-C000-000000000046}, IID_IMalloc {00000002-0000-0000-C000-000000000046}
    static const com::Guid kIUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    static const com::Guid kIMalloc{2, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    std::vector<com::Handler> slots;
    slots.push_back(Method(3, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // QueryInterface
        if (!a[2]) return com::kE_POINTER;
        if (com::GuidEquals(e, a[1], kIUnknown) || com::GuidEquals(e, a[1], kIMalloc)) { e.WriteGuestU32(a[2], a[0]); return com::kS_OK; }
        e.WriteGuestU32(a[2], 0u);
        return com::kE_NOINTERFACE;
    }));
    slots.push_back(Method(1, [](X86HybridExecutor&, const uint32_t*) -> uint32_t { return 1u; })); // AddRef
    slots.push_back(Method(1, [](X86HybridExecutor&, const uint32_t*) -> uint32_t { return 1u; })); // Release (process-lifetime)
    slots.push_back(Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { return e.HeapAllocBlock(a[1], false); })); // Alloc
    slots.push_back(Method(3, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // Realloc(pv, cb)
        if (a[2] == 0) { if (a[1]) e.HeapFreeBlock(a[1]); return 0u; }
        return e.HeapReAllocBlock(a[1], a[2], false, false);
    }));
    slots.push_back(Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { if (a[1]) e.HeapFreeBlock(a[1]); return 0u; })); // Free
    slots.push_back(Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetSize: -1 for NULL / not ours
        if (!a[1]) return 0xFFFFFFFFu;
        return e.HeapBlockSize(a[1]);
    }));
    slots.push_back(Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // DidAlloc: 1 yes, 0 no, -1 unknown
        if (!a[1]) return 0xFFFFFFFFu;
        return e.HeapBlockSize(a[1]) == 0xFFFFFFFFu ? 0u : 1u;
    }));
    slots.push_back(Method(1, [](X86HybridExecutor&, const uint32_t*) -> uint32_t { return 0u; })); // HeapMinimize
    const uint32_t vtbl = com::BuildTable(exec, "IMalloc", slots);
    if (!vtbl) return 0u;
    const uint32_t obj = com::AllocComObject(exec, vtbl, 0, 0);
    g_imalloc_va = obj;
    g_imalloc_exec = obj ? &exec : nullptr;
    return obj;
}

// ---------------------------------------------------------------------------------------------
// Folders
// ---------------------------------------------------------------------------------------------
void WriteGuestPath(X86HybridExecutor& exec, uint32_t va, const std::string& p, bool wide) {
    if (!va) return;
    if (wide) {
        std::vector<uint16_t> w(p.size() + 1, 0);
        for (size_t i = 0; i < p.size(); ++i) w[i] = static_cast<uint8_t>(p[i]);
        exec.WriteGuestBytes(va, w.data(), w.size() * 2u);
    } else {
        exec.WriteGuestBytes(va, p.c_str(), p.size() + 1);
    }
}

} // namespace

void ResetUiSystemStateForTests() {
    {
        std::lock_guard<std::mutex> lock(g_spi_mu);
        g_spi = SpiState{};
    }
    std::lock_guard<std::mutex> lock(g_clip.mu);
    g_clip.exec = nullptr;
    g_clip.backend = nullptr;
    g_clip.open = false;
    g_clip.handles.clear();
    g_clip.synthesized.clear();
    g_clip.viewers.clear();
    g_imalloc_va = 0;
    g_imalloc_exec = nullptr;
}

void RegisterUiSystemShims(X86HybridExecutor& exec) {
    using Cpu = HybridCpuState;
    using Exec = X86HybridExecutor;

    exec.RegisterImportHandler("SystemParametersInfoA", SystemParametersInfo);
    exec.RegisterImportHandler("SystemParametersInfoW", SystemParametersInfo); // same layouts for the actions above

    exec.RegisterImportHandler("GetSystemMetrics", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t idx = 0; if (!e.Pop32(cpu, idx)) return false;
        uint32_t sw = 0, sh = 0;
        GetHostPrimaryDisplaySize(sw, sh);
        cpu.regs[0] = GuestSystemMetric(idx, sw, sh);
        return true;
    });

    // ---- Clipboard ----
    exec.RegisterImportHandler("OpenClipboard", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0; if (!e.Pop32(cpu, hwnd)) return false; (void)hwnd;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e);
        if (g_clip.open && g_clip.open_tid != e.CurrentThreadId()) { // another thread holds it
            SetLastError(kErrorAccessDenied);
            cpu.regs[0] = 0u; return true;
        }
        g_clip.open = true;
        g_clip.open_tid = e.CurrentThreadId();
        g_clip.changed_in_session = false;
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("CloseClipboard", [](Cpu& cpu, Exec& e) -> bool {
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e);
        if (!g_clip.open) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        g_clip.open = false;
        if (g_clip.changed_in_session) NotifyViewer(g_clip, e);
        g_clip.changed_in_session = false;
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("EmptyClipboard", [](Cpu& cpu, Exec& e) -> bool {
        std::lock_guard<std::mutex> lock(g_clip.mu);
        auto cb = SyncClip(g_clip, e);
        if (!g_clip.open) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        DropHandles(g_clip, e);
        cb->Clear();
        g_clip.synced = cb->ChangeCount();
        g_clip.changed_in_session = true;
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("SetClipboardData", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0, mem = 0; if (!e.Pop32(cpu, fmt) || !e.Pop32(cpu, mem)) return false;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        auto cb = SyncClip(g_clip, e);
        if (!g_clip.open) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        if (IsTextFormat(fmt) && mem) {
            std::string utf8;
            if (!ReadGuestText(e, fmt, mem, utf8)) { SetLastError(kErrorInvalidParameter); cpu.regs[0] = 0u; return true; }
            // The pasteboard holds one string: a program that offers CF_TEXT and CF_UNICODETEXT sends the same text twice.
            cb->SetText(utf8);
            g_clip.synced = cb->ChangeCount();
            // Handles made from the previous text no longer match what the pasteboard holds.
            for (uint32_t f : {kCfText, kCfOemText, kCfUnicodeText}) {
                auto it = g_clip.handles.find(f);
                if (it != g_clip.handles.end() && f != fmt && g_clip.synthesized.count(f)) {
                    e.HeapFreeBlock(it->second);
                    g_clip.handles.erase(it);
                    g_clip.synthesized.erase(f);
                }
            }
        }
        auto old = g_clip.handles.find(fmt);
        if (old != g_clip.handles.end() && old->second && old->second != mem) e.HeapFreeBlock(old->second);
        g_clip.synthesized.erase(fmt);
        g_clip.handles[fmt] = mem;
        g_clip.changed_in_session = true;
        cpu.regs[0] = mem; return true;
    });
    exec.RegisterImportHandler("GetClipboardData", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0; if (!e.Pop32(cpu, fmt)) return false;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        auto cb = SyncClip(g_clip, e);
        if (!g_clip.open) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        auto it = g_clip.handles.find(fmt);
        if (it != g_clip.handles.end()) { cpu.regs[0] = it->second; return true; }
        std::string text;
        if (IsTextFormat(fmt) && cb->GetText(text)) {
            // Windows converts between the text formats on demand; so do we, from the pasteboard string.
            const uint32_t h = MakeGuestText(e, fmt, NormalizeNewlinesToLf(text));
            if (h) { g_clip.handles[fmt] = h; g_clip.synthesized.insert(fmt); }
            cpu.regs[0] = h; return true;
        }
        cpu.regs[0] = 0u; return true;
    });
    exec.RegisterImportHandler("IsClipboardFormatAvailable", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0; if (!e.Pop32(cpu, fmt)) return false;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        auto cb = SyncClip(g_clip, e);
        bool avail = g_clip.handles.count(fmt) != 0;
        std::string text;
        if (!avail && IsTextFormat(fmt)) avail = cb->GetText(text);
        cpu.regs[0] = avail ? 1u : 0u; return true;
    });
    exec.RegisterImportHandler("SetClipboardViewer", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0; if (!e.Pop32(cpu, hwnd)) return false;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e);
        // Returns the next viewer in the chain (0 when this is the first), as the game must forward to it.
        const uint32_t next = g_clip.viewers.empty() ? 0u : g_clip.viewers.front();
        g_clip.viewers.insert(g_clip.viewers.begin(), hwnd);
        e.PostHostWindowEvent(0x0308u /* WM_DRAWCLIPBOARD: Windows sends one on registration */, 0u, 0u);
        cpu.regs[0] = next; return true;
    });
    exec.RegisterImportHandler("ChangeClipboardChain", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0, next = 0; if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, next)) return false; (void)next;
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e);
        auto it = std::find(g_clip.viewers.begin(), g_clip.viewers.end(), hwnd);
        const bool found = it != g_clip.viewers.end();
        if (found) g_clip.viewers.erase(it);
        cpu.regs[0] = found ? 1u : 0u; return true;
    });

    // ---- GUID strings ----
    exec.RegisterImportHandler("IIDFromString", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t str = 0, out = 0; if (!e.Pop32(cpu, str) || !e.Pop32(cpu, out)) return false;
        if (!out) { cpu.regs[0] = kEInvalidArg; return true; }
        uint8_t g[16]{};
        if (!str) { e.WriteGuestBytes(out, g, 16); cpu.regs[0] = 0u; return true; } // NULL string: GUID_NULL, S_OK
        std::u16string s;
        for (uint32_t i = 0; i < 64; ++i) {
            uint16_t ch = 0;
            if (!e.ReadGuestBytes(str + i * 2u, &ch, 2) || ch == 0) break;
            s.push_back(static_cast<char16_t>(ch));
        }
        const bool ok = ParseGuidString(s, g);
        if (!ok) std::memset(g, 0, 16);
        e.WriteGuestBytes(out, g, 16);
        cpu.regs[0] = ok ? 0u : kCoEIidString; return true;
    });
    exec.RegisterImportHandler("CLSIDFromString", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t str = 0, out = 0; if (!e.Pop32(cpu, str) || !e.Pop32(cpu, out)) return false;
        if (!out) { cpu.regs[0] = kEInvalidArg; return true; }
        uint8_t g[16]{};
        if (!str) { e.WriteGuestBytes(out, g, 16); cpu.regs[0] = 0u; return true; }
        std::u16string s;
        for (uint32_t i = 0; i < 64; ++i) {
            uint16_t ch = 0;
            if (!e.ReadGuestBytes(str + i * 2u, &ch, 2) || ch == 0) break;
            s.push_back(static_cast<char16_t>(ch));
        }
        // A string without braces would be a ProgID looked up in the registry; none are registered.
        const bool ok = ParseGuidString(s, g);
        if (!ok) std::memset(g, 0, 16);
        e.WriteGuestBytes(out, g, 16);
        cpu.regs[0] = ok ? 0u : kCoEClassString; return true;
    });
    exec.RegisterImportHandler("StringFromGUID2", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t guid = 0, buf = 0, cch = 0;
        if (!e.Pop32(cpu, guid) || !e.Pop32(cpu, buf) || !e.Pop32(cpu, cch)) return false;
        uint8_t g[16]{};
        if (!guid || !e.ReadGuestBytes(guid, g, 16)) { cpu.regs[0] = 0u; return true; }
        const std::u16string s = FormatGuid(g);
        const uint32_t need = static_cast<uint32_t>(s.size()) + 1u; // 39 with the terminator
        if (!buf || cch < need) { cpu.regs[0] = 0u; return true; } // too small: 0 and nothing written
        std::vector<uint16_t> w(need, 0);
        for (size_t i = 0; i < s.size(); ++i) w[i] = s[i];
        e.WriteGuestBytes(buf, w.data(), w.size() * 2u);
        cpu.regs[0] = need; return true;
    });

    // ---- Special folders ----
    exec.RegisterImportHandler("SHGetSpecialFolderLocation", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0, csidl = 0, ppidl = 0;
        if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, csidl) || !e.Pop32(cpu, ppidl)) return false;
        std::string path;
        if (!ppidl) { cpu.regs[0] = kEInvalidArg; return true; }
        if (!GuestSpecialFolderPath(csidl, path)) { e.WriteGuestU32(ppidl, 0u); cpu.regs[0] = kEInvalidArg; return true; }
        const uint32_t pidl = e.GuestAlloc(8u); // our PIDLs are {CSIDL, 0}; only SHGetPathFromIDList reads them
        if (pidl) e.WriteGuestU32(pidl, csidl & 0xFFu);
        e.WriteGuestU32(ppidl, pidl);
        cpu.regs[0] = pidl ? 0u : 0x8007000Eu; // S_OK / E_OUTOFMEMORY
        return true;
    });
    for (const bool wide : {false, true}) {
        exec.RegisterImportHandler(wide ? "SHGetPathFromIDListW" : "SHGetPathFromIDListA", [wide](Cpu& cpu, Exec& e) -> bool {
            uint32_t pidl = 0, buf = 0; if (!e.Pop32(cpu, pidl) || !e.Pop32(cpu, buf)) return false;
            uint32_t csidl = 0;
            std::string path;
            if (!pidl || !buf || !e.ReadGuestU32(pidl, csidl) || !GuestSpecialFolderPath(csidl, path)) { cpu.regs[0] = 0u; return true; }
            WriteGuestPath(e, buf, path, wide);
            cpu.regs[0] = 1u; return true;
        });
        exec.RegisterImportHandler(wide ? "SHGetFolderPathW" : "SHGetFolderPathA", [wide](Cpu& cpu, Exec& e) -> bool {
            uint32_t hwnd = 0, csidl = 0, tok = 0, flags = 0, buf = 0;
            if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, csidl) || !e.Pop32(cpu, tok) ||
                !e.Pop32(cpu, flags) || !e.Pop32(cpu, buf)) return false;
            std::string path;
            if (!buf || !GuestSpecialFolderPath(csidl, path)) { cpu.regs[0] = kEInvalidArg; return true; }
            // CSIDL_FLAG_CREATE is accepted but creates nothing: the VFS creates directories on first write.
            WriteGuestPath(e, buf, path, wide);
            cpu.regs[0] = 0u; return true;
        });
        exec.RegisterImportHandler(wide ? "SHGetSpecialFolderPathW" : "SHGetSpecialFolderPathA", [wide](Cpu& cpu, Exec& e) -> bool {
            uint32_t hwnd = 0, buf = 0, csidl = 0, create = 0;
            if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, buf) || !e.Pop32(cpu, csidl) || !e.Pop32(cpu, create)) return false;
            std::string path;
            if (!buf || !GuestSpecialFolderPath(csidl, path)) { cpu.regs[0] = 0u; return true; }
            WriteGuestPath(e, buf, path, wide);
            cpu.regs[0] = 1u; return true;
        });
    }
    exec.RegisterImportHandler("SHGetMalloc", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t pp = 0; if (!e.Pop32(cpu, pp)) return false;
        if (!pp) { cpu.regs[0] = kEInvalidArg; return true; }
        const uint32_t obj = GetImalloc(e);
        e.WriteGuestU32(pp, obj);
        cpu.regs[0] = obj ? 0u : 0x8007000Eu; // S_OK / E_OUTOFMEMORY
        return true;
    });
}

} // namespace macky
