// USER32 / OLE32 / SHELL32 "system" shims: SystemParametersInfo, GetSystemMetrics, the Win32
// clipboard over the host pasteboard, GUID strings, special folders and IMalloc.
#include "x86_shims_ui_system.hpp"

#include "x86_com.hpp"
#include "macky/host_dialog.hpp"
#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_ui_system.hpp"
#include "macky/win32_window.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kErrorAccessDenied = 5u;
constexpr uint32_t kErrorClipboardNotOpen = 1418u;
constexpr uint32_t kEInvalidArg = 0x80070057u;
constexpr uint32_t kCoEIidString = 0x80040151u;
constexpr uint32_t kCoEClassString = 0x800401F3u;

// ---------------------------------------------------------------------------------------------
// SystemParametersInfo: the shared implementation (macky/win32_ui_system.hpp) over guest memory.
// ---------------------------------------------------------------------------------------------
bool SystemParametersInfo(HybridCpuState& cpu, X86HybridExecutor& exec) {
    uint32_t a[4]{};
    for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
    SpiMemory mem;
    mem.read = [&exec](uint64_t va, void* out, size_t n) { return exec.ReadGuestBytes(static_cast<uint32_t>(va), out, n); };
    mem.write = [&exec](uint64_t va, const void* in, size_t n) {
        return exec.WriteGuestBytes(static_cast<uint32_t>(va), in, n);
    };
    uint32_t sw = 0, sh = 0;
    GetHostPrimaryDisplaySize(sw, sh); // the virtual desktop every x86 screen API reports
    const int32_t work[4] = {0, 0, static_cast<int32_t>(sw), static_cast<int32_t>(sh)};
    const SpiResult r = GuestSystemParametersInfo(a[0], a[1], a[2], mem, work, false);
    SetLastError(r.ok ? 0u : r.error);
    cpu.regs[0] = r.ok ? 1u : 0u;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Clipboard: the process clipboard of the window model (win32wnd::Clipboard, one per executor,
// NSPasteboard behind it) plus the guest memory blocks this executor handed out per format.
// ---------------------------------------------------------------------------------------------
using win32wnd::Clipboard;

struct ClipHandles {
    std::mutex mu;
    const X86HybridExecutor* exec = nullptr;
    int64_t synced = -1;                  // host change count the handles below belong to
    std::map<uint32_t, uint32_t> handles; // format -> guest memory handle (set by the guest or made by us)
    std::set<uint32_t> synthesized;       // formats whose handle we allocated
};
ClipHandles g_clip;

void DropHandles(ClipHandles& c, X86HybridExecutor& exec) {
    for (const auto& [fmt, h] : c.handles) if (h) exec.HeapFreeBlock(h);
    c.handles.clear();
    c.synthesized.clear();
}

// Binds the handles to this executor; anything the pasteboard changed behind our back (another app
// copied something) invalidates the handles we hold.
void SyncClip(ClipHandles& c, X86HybridExecutor& exec, const win32wnd::HostWindowHooks& hooks) {
    const int64_t cc = exec.GuestClipboard().ChangeCount(hooks);
    if (c.exec != &exec) {
        c.handles.clear();
        c.synthesized.clear();
        c.exec = &exec;
        c.synced = cc;
        return;
    }
    if (cc != c.synced) {
        DropHandles(c, exec);
        c.synced = cc;
    }
}

std::vector<uint8_t> ReadGuestBlock(X86HybridExecutor& exec, uint32_t h) {
    uint32_t size = exec.HeapBlockSize(h);
    if (size == 0xFFFFFFFFu) size = 1u << 16; // not a heap block of ours: read up to the NUL
    std::vector<uint8_t> bytes;
    for (uint32_t i = 0; i < size; i += 256) {
        uint8_t chunk[256];
        const uint32_t n = std::min<uint32_t>(256u, size - i);
        if (!exec.ReadGuestBytes(h + i, chunk, n)) break;
        bytes.insert(bytes.end(), chunk, chunk + n);
    }
    return bytes;
}

uint32_t MakeGuestText(X86HybridExecutor& exec, uint32_t fmt, const std::u16string& host_text) {
    const std::vector<uint8_t> bytes = Clipboard::TextToGuest(fmt, host_text);
    const uint32_t h = exec.HeapAllocBlock(static_cast<uint32_t>(bytes.size()), true);
    if (h) exec.WriteGuestBytes(h, bytes.data(), bytes.size());
    return h;
}

bool HostText(X86HybridExecutor& exec, const win32wnd::HostWindowHooks& hooks, std::u16string& text) {
    return exec.GuestClipboard().GetText(&text, hooks) && !text.empty();
}

// WM_DRAWCLIPBOARD goes to the first viewer of the chain (each viewer forwards it to the next one).
void NotifyViewers(X86HybridExecutor& exec) {
    const std::vector<uint64_t> v = exec.GuestClipboard().Viewers();
    if (v.empty()) return;
    win32wnd::Message m;
    m.hwnd = v.front();
    m.message = win32wnd::WM_DRAWCLIPBOARD;
    m.time = static_cast<uint32_t>(exec.PeekVirtualMicros() / 1000u);
    exec.HostInput().CursorPos(&m.pt_x, &m.pt_y);
    exec.Windows().PostToWindow(exec.CurrentThreadId(), m);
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

void PollHostClipboard(X86HybridExecutor& exec) {
    Clipboard& cb = exec.GuestClipboard();
    if (cb.Viewers().empty()) return;
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    if (!cb.HostPollDue(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count()))) return;
    if (cb.TakeHostChange(exec.Windows().Hooks())) NotifyViewers(exec);
}

void ResetUiSystemStateForTests() {
    ResetGuestSpiSettings();
    std::lock_guard<std::mutex> lock(g_clip.mu);
    g_clip.exec = nullptr;
    g_clip.synced = -1;
    g_clip.handles.clear();
    g_clip.synthesized.clear();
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
    // Win32 rules from the model: one thread has it open at a time, EmptyClipboard / SetClipboardData /
    // GetClipboardData need it open by the caller. Text formats meet NSPasteboard's one string
    // (Clipboard::TextFromGuest / TextToGuest: cp1252 or UTF-16, CRLF <-> LF); other formats keep the
    // guest's block in process.
    exec.RegisterImportHandler("OpenClipboard", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0; if (!e.Pop32(cpu, hwnd)) return false;
        const auto hooks = e.Windows().Hooks();
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e, hooks);
        if (!e.GuestClipboard().Open(hwnd, e.CurrentThreadId())) { // another thread holds it
            SetLastError(kErrorAccessDenied);
            cpu.regs[0] = 0u; return true;
        }
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("CloseClipboard", [](Cpu& cpu, Exec& e) -> bool {
        bool changed = false;
        if (!e.GuestClipboard().Close(e.CurrentThreadId(), &changed)) {
            SetLastError(kErrorClipboardNotOpen);
            cpu.regs[0] = 0u; return true;
        }
        if (changed) NotifyViewers(e);
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("EmptyClipboard", [](Cpu& cpu, Exec& e) -> bool {
        const auto hooks = e.Windows().Hooks();
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e, hooks);
        if (!e.GuestClipboard().Empty(e.CurrentThreadId())) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        DropHandles(g_clip, e);
        e.GuestClipboard().SetText(u"", hooks);
        g_clip.synced = e.GuestClipboard().ChangeCount(hooks);
        cpu.regs[0] = 1u; return true;
    });
    exec.RegisterImportHandler("SetClipboardData", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0, mem = 0; if (!e.Pop32(cpu, fmt) || !e.Pop32(cpu, mem)) return false;
        const auto hooks = e.Windows().Hooks();
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e, hooks);
        Clipboard& cb = e.GuestClipboard();
        if (!cb.IsOpenBy(e.CurrentThreadId())) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        if (Clipboard::IsTextFormat(fmt) && mem) {
            const std::vector<uint8_t> bytes = ReadGuestBlock(e, mem);
            // The pasteboard holds one string: a program that offers CF_TEXT and CF_UNICODETEXT sends the same text twice.
            cb.SetText(Clipboard::TextFromGuest(fmt, bytes.data(), bytes.size()), hooks);
            g_clip.synced = cb.ChangeCount(hooks);
            // Handles made from the previous text no longer match what the pasteboard holds.
            for (uint32_t f : {Clipboard::CF_TEXT, Clipboard::CF_OEMTEXT, Clipboard::CF_UNICODETEXT}) {
                auto it = g_clip.handles.find(f);
                if (it != g_clip.handles.end() && f != fmt && g_clip.synthesized.count(f)) {
                    e.HeapFreeBlock(it->second);
                    g_clip.handles.erase(it);
                    g_clip.synthesized.erase(f);
                }
            }
        } else {
            cb.SetData(fmt, {}); // the contents changed (the viewers hear of it at CloseClipboard)
        }
        auto old = g_clip.handles.find(fmt);
        if (old != g_clip.handles.end() && old->second && old->second != mem) e.HeapFreeBlock(old->second);
        g_clip.synthesized.erase(fmt);
        g_clip.handles[fmt] = mem;
        cpu.regs[0] = mem; return true;
    });
    exec.RegisterImportHandler("GetClipboardData", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0; if (!e.Pop32(cpu, fmt)) return false;
        const auto hooks = e.Windows().Hooks();
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e, hooks);
        if (!e.GuestClipboard().IsOpenBy(e.CurrentThreadId())) { SetLastError(kErrorClipboardNotOpen); cpu.regs[0] = 0u; return true; }
        auto it = g_clip.handles.find(fmt);
        if (it != g_clip.handles.end()) { cpu.regs[0] = it->second; return true; }
        std::u16string text;
        if (Clipboard::IsTextFormat(fmt) && HostText(e, hooks, text)) {
            // Windows converts between the text formats on demand; so do we, from the pasteboard string.
            const uint32_t h = MakeGuestText(e, fmt, text);
            if (h) { g_clip.handles[fmt] = h; g_clip.synthesized.insert(fmt); }
            cpu.regs[0] = h; return true;
        }
        cpu.regs[0] = 0u; return true;
    });
    exec.RegisterImportHandler("IsClipboardFormatAvailable", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t fmt = 0; if (!e.Pop32(cpu, fmt)) return false;
        const auto hooks = e.Windows().Hooks();
        std::lock_guard<std::mutex> lock(g_clip.mu);
        SyncClip(g_clip, e, hooks);
        bool avail = g_clip.handles.count(fmt) != 0;
        std::u16string text;
        if (!avail && Clipboard::IsTextFormat(fmt)) avail = HostText(e, hooks, text);
        cpu.regs[0] = avail ? 1u : 0u; return true;
    });
    exec.RegisterImportHandler("SetClipboardViewer", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0; if (!e.Pop32(cpu, hwnd)) return false;
        // Returns the next viewer in the chain (0 when this is the first), as the game must forward to it.
        const uint64_t next = e.GuestClipboard().AddViewer(hwnd);
        e.GuestClipboard().NoteHostChange(e.Windows().Hooks()); // this WM_DRAWCLIPBOARD covers what the pasteboard holds now
        NotifyViewers(e); // Windows sends the new viewer a WM_DRAWCLIPBOARD on registration
        cpu.regs[0] = static_cast<uint32_t>(next); return true;
    });
    exec.RegisterImportHandler("ChangeClipboardChain", [](Cpu& cpu, Exec& e) -> bool {
        uint32_t hwnd = 0, next = 0; if (!e.Pop32(cpu, hwnd) || !e.Pop32(cpu, next)) return false; (void)next;
        cpu.regs[0] = e.GuestClipboard().RemoveViewer(hwnd) ? 1u : 0u; return true;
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
