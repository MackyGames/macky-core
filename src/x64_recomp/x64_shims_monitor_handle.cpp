// user32 monitors and kernel32 DuplicateHandle for PE32+ guests (see the header).
//
// Monitors come from dxgi::EnumerateOutputs(), the list IDXGIOutput is built from, so a game that
// asks DXGI for an output's Monitor/DeviceName and then GetMonitorInfo gets one consistent answer.
// Nothing here talks to CoreGraphics itself.

#include "macky/x64_recomp/x64_shims_monitor_handle.hpp"

#include "macky/x64_recomp/x64_shims_imagehlp.hpp"

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/win32_ui_system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint32_t kErrorNotEnoughMemory = 8;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorNoAccess = 998;
constexpr uint32_t kErrorInvalidMonitorHandle = 1461;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008;
constexpr uint32_t kStatusInvalidParameter = 0xC000000D;
constexpr uint32_t kStatusAccessViolation = 0xC0000005;

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(ex.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

// ---- monitors ----------------------------------------------------------------------------------

struct Monitor {
    uint64_t handle = 0;
    std::string device;   // "\\.\DISPLAYn"
    int32_t rect[4] = {}; // left, top, right, bottom (pixels, virtual desktop)
};

// The only place that reads the screen list: dxgi::EnumerateOutputs() today. When DXGI moves the
// list to a shared helper, replace the call on the first line of this function.
std::vector<dxgi::DxgiOutputInfo> ScreenSource() { return dxgi::EnumerateOutputs(); }

// ScreenSource() may copy every display mode list: keep one snapshot and refresh it once a
// second so per-frame MonitorFromWindow calls stay cheap yet a plugged-in display shows up.
class MonitorList {
public:
    const std::vector<Monitor>& Get() {
        const auto now = std::chrono::steady_clock::now();
        if (monitors_.empty() || now - taken_ > std::chrono::seconds(1)) {
            monitors_.clear();
            for (const dxgi::DxgiOutputInfo& o : ScreenSource()) {
                Monitor m;
                m.handle = o.monitor;
                m.device = o.device_name;
                m.rect[0] = o.left;
                m.rect[1] = o.top;
                m.rect[2] = o.right;
                m.rect[3] = o.bottom;
                monitors_.push_back(std::move(m));
            }
            taken_ = now;
        }
        return monitors_;
    }
    const Monitor* Find(uint64_t handle) {
        for (const Monitor& m : Get())
            if (m.handle == handle) return &m;
        return nullptr;
    }

private:
    std::vector<Monitor> monitors_;
    std::chrono::steady_clock::time_point taken_;
};

int64_t IntersectArea(const int32_t a[4], const int32_t b[4]) {
    const int64_t w = std::min(a[2], b[2]) - static_cast<int64_t>(std::max(a[0], b[0]));
    const int64_t h = std::min(a[3], b[3]) - static_cast<int64_t>(std::max(a[1], b[1]));
    return w > 0 && h > 0 ? w * h : 0;
}

// Squared distance between two rectangles (0 when they touch or overlap).
int64_t RectDistance2(const int32_t a[4], const int32_t b[4]) {
    const int64_t dx = std::max<int64_t>({0, static_cast<int64_t>(b[0]) - a[2], static_cast<int64_t>(a[0]) - b[2]});
    const int64_t dy = std::max<int64_t>({0, static_cast<int64_t>(b[1]) - a[3], static_cast<int64_t>(a[1]) - b[3]});
    return dx * dx + dy * dy;
}

constexpr uint32_t kDefaultToPrimary = 1, kDefaultToNearest = 2;

// MONITOR_DEFAULTTO* when the rectangle does not overlap any monitor.
uint64_t ByFlags(MonitorList& list, const int32_t rect[4], uint32_t flags) {
    const std::vector<Monitor>& ms = list.Get();
    if (ms.empty()) return 0;
    if (flags == kDefaultToPrimary) return ms.front().handle;
    if (flags == kDefaultToNearest) {
        const Monitor* best = &ms.front();
        int64_t best_d = RectDistance2(rect, best->rect);
        for (const Monitor& m : ms) {
            const int64_t d = RectDistance2(rect, m.rect);
            if (d < best_d) { best = &m; best_d = d; }
        }
        return best->handle;
    }
    return 0; // MONITOR_DEFAULTTONULL (and any other value)
}

// The monitor with the largest overlap (ties: the earlier one, the primary first). An empty
// rectangle (a point) belongs to the monitor that contains its top-left corner.
uint64_t FromRect(MonitorList& list, const int32_t rect[4], uint32_t flags) {
    const std::vector<Monitor>& ms = list.Get();
    const bool empty = rect[2] <= rect[0] || rect[3] <= rect[1];
    const Monitor* best = nullptr;
    int64_t best_area = 0;
    for (const Monitor& m : ms) {
        if (empty) {
            if (rect[0] >= m.rect[0] && rect[0] < m.rect[2] && rect[1] >= m.rect[1] && rect[1] < m.rect[3]) return m.handle;
            continue;
        }
        const int64_t a = IntersectArea(rect, m.rect);
        if (a > best_area) { best = &m; best_area = a; }
    }
    return best ? best->handle : ByFlags(list, rect, flags);
}

bool ReadRect(X64HybridExecutor& e, uint64_t va, int32_t rect[4]) { return va && e.ReadMem(va, rect, 16); }

void RegisterMonitors(X64HybridExecutor& ex, X64WindowRectFn window_rect) {
    using H = X64HybridExecutor::ImportHandler;
    auto list = std::make_shared<MonitorList>();
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };

    // HMONITOR MonitorFromPoint(POINT pt, DWORD flags): the POINT travels by value in RCX (x low, y high).
    reg("MonitorFromPoint", [list](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t pt = e.Arg(0);
        const auto x = static_cast<int32_t>(pt & 0xFFFFFFFFull), y = static_cast<int32_t>(pt >> 32);
        const int32_t r[4] = {x, y, x, y};
        Ret(cpu, FromRect(*list, r, static_cast<uint32_t>(e.Arg(1))));
        return true;
    });
    // HMONITOR MonitorFromRect(LPCRECT, DWORD flags)
    reg("MonitorFromRect", [list](X64CpuState& cpu, X64HybridExecutor& e) {
        int32_t r[4];
        if (!ReadRect(e, e.Arg(0), r)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, FromRect(*list, r, static_cast<uint32_t>(e.Arg(1))));
        return true;
    });
    // HMONITOR MonitorFromWindow(HWND, DWORD flags): a window with no known rectangle falls to flags.
    reg("MonitorFromWindow", [list, window_rect](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t hwnd = e.Arg(0);
        const auto flags = static_cast<uint32_t>(e.Arg(1));
        int32_t r[4] = {};
        bool known = false;
        if (hwnd) {
            if (window_rect) {
                known = window_rect(hwnd, r);
            } else if (!list->Get().empty()) {
                std::memcpy(r, list->Get().front().rect, sizeof(r)); // every window lives on the primary monitor
                known = true;
            }
        }
        Ret(cpu, known ? FromRect(*list, r, flags) : ByFlags(*list, r, flags));
        return true;
    });

    // BOOL GetMonitorInfoA/W(HMONITOR, LPMONITORINFO): MONITORINFO is 40 bytes (cbSize, rcMonitor,
    // rcWork, dwFlags); the EX form adds szDevice[32] (CCHDEVICENAME) as CHAR (72) or WCHAR (104).
    // rcWork = rcMonitor (no taskbar), as the x86 shim.
    auto get_monitor_info = [list](bool wide) {
        return [list, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t mi = e.Arg(1);
            uint32_t cb = 0;
            if (!mi || !e.ReadU32(mi, cb) || (cb != 40 && cb != (wide ? 104u : 72u))) {
                SetLastError(e, kErrorInvalidParameter);
                Ret(cpu, 0);
                return true;
            }
            const Monitor* m = list->Find(e.Arg(0));
            if (!m) {
                SetLastError(e, kErrorInvalidMonitorHandle);
                Ret(cpu, 0);
                return true;
            }
            uint8_t buf[104] = {};
            std::memcpy(buf, &cb, 4);
            std::memcpy(buf + 4, m->rect, 16);                // rcMonitor
            std::memcpy(buf + 20, m->rect, 16);               // rcWork
            const uint32_t flags = m == &list->Get().front() ? 1u : 0u; // MONITORINFOF_PRIMARY
            std::memcpy(buf + 36, &flags, 4);
            if (cb > 40) {
                for (size_t i = 0; i < m->device.size() && i < 31; ++i) {
                    if (wide) {
                        const uint16_t c = static_cast<unsigned char>(m->device[i]);
                        std::memcpy(buf + 40 + 2 * i, &c, 2);
                    } else {
                        buf[40 + i] = static_cast<uint8_t>(m->device[i]);
                    }
                }
            }
            if (!e.WriteMem(mi + 4, buf + 4, cb - 4)) { SetLastError(e, kErrorNoAccess); Ret(cpu, 0); return true; }
            Ret(cpu, 1);
            return true;
        };
    };
    reg("GetMonitorInfoW", get_monitor_info(true));
    reg("GetMonitorInfoA", get_monitor_info(false));

    // BOOL EnumDisplayMonitors(HDC, LPCRECT clip, MONITORENUMPROC, LPARAM): with no DC model every HDC
    // is the screen, so the rectangle handed to the callback is the monitor's own (intersected with
    // `clip` when given; a monitor outside it is skipped). Stops at the first callback that returns 0.
    //
    // AoMRT_s.exe's anti-tamper runs code from inside that callback which resolves kernel32!SetConsoleCtrlHandler by name
    // hash over the loader's export tables (a miss is cached as 0 and tail-jumped to: rip 0). Publishing the export at
    // registration would change the tables the game walks during startup (the step budget of the earlier clock check
    // moves), so it happens here, once, at the first EnumDisplayMonitors, the first moment the game can need it.
    // The same goes for the OpenEvent / OpenMutex / OpenSemaphore and file-mapping families (x64_shims_crt.cpp): the anti-tamper thread that
    // starts a little later resolves OpenEventW (hash 0xfdf4656c5923183c, L"DBWIN_BUFFER_READY") the same way.
    auto published = std::make_shared<bool>(false);
    auto enum_monitors = [list, published](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!*published) {
            *published = true;
            for (const char* fn : {"SetConsoleCtrlHandler", "OpenEventW", "OpenEventA", "OpenMutexW", "OpenMutexA",
                                   "OpenSemaphoreW", "OpenSemaphoreA", "OpenFileMappingW", "OpenFileMappingA",
                                   "CreateFileMappingW", "CreateFileMappingA", "MapViewOfFile", "MapViewOfFileEx",
                                   "UnmapViewOfFile", "BaseGetNamedObjectDirectory", "ReadProcessMemory",
                                   "WriteProcessMemory"}) {
                e.AddLoaderExport("kernel32.dll", fn);
                e.AddLoaderExport("kernelbase.dll", fn);
            }
            // ntdll: the callback resolves the DLL-notification pair by hash (a miss is tail-jumped to: rip 0). Names start
            // with Ldr, so they do not take part in the Nt*/Zw* syscall numbering.
            e.AddLoaderExport("ntdll.dll", "LdrRegisterDllNotification");
            e.AddLoaderExport("ntdll.dll", "LdrUnregisterDllNotification");
            // dbghelp / imagehlp / ntdll image helpers: the callback resolves ImageNtHeader (FNV-1a 0xa943136a665deafd, wrapper
            // 0x1438c7350, called from 0x1438b1b4d with an image base) the same way; a miss is tail-jumped to: rip 0.
            PublishX64ImageHlpExports(e);
            // user32: the anti-tamper's window-scanning thread (0x1020) resolves GetShellWindow (hash 0x5baf20486d6dc273,
            // wrapper 0x1438c61c8, cached at 0x1453fe960) and its siblings the same way: a miss is cached as 0 and tail-jumped to.
            // None of these is imported by the exe, so they are exported here, after the clock check, not at registration.
            for (const char* fn : {"GetShellWindow", "GetWindowThreadProcessId", "IsWindowVisible", "GetParent", "GetAncestor",
                                   "GetWindow", "IsWindowEnabled", "IsZoomed", "GetWindowTextA", "GetWindowTextW",
                                   "GetWindowTextLengthA", "GetWindowTextLengthW", "CallWindowProcA", "CallWindowProcW",
                                   "GetDesktopWindow", "GetWindowRect", "GetClientRect", "ClientToScreen", "ScreenToClient",
                                   "GetCursorPos", "SetCursorPos", "SetCapture", "GetForegroundWindow", "GetKeyState",
                                   "GetAsyncKeyState", "ShowWindow"}) {
                e.AddLoaderExport("user32.dll", fn);
            }
        }
        const uint64_t hdc = e.Arg(0), clip_va = e.Arg(1), fn = e.Arg(2), data = e.Arg(3);
        int32_t clip[4];
        const bool has_clip = clip_va != 0;
        if (has_clip && !ReadRect(e, clip_va, clip)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        if (!fn) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const std::vector<Monitor> ms = list->Get(); // copy: the callback may run long enough to refresh it
        const uint64_t rc_va = e.HeapAlloc(16, true);
        if (!rc_va) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        bool all_true = true;
        for (const Monitor& m : ms) {
            int32_t r[4];
            std::memcpy(r, m.rect, sizeof(r));
            if (has_clip) {
                r[0] = std::max(r[0], clip[0]);
                r[1] = std::max(r[1], clip[1]);
                r[2] = std::min(r[2], clip[2]);
                r[3] = std::min(r[3], clip[3]);
                if (r[2] <= r[0] || r[3] <= r[1]) continue;
            }
            e.WriteMem(rc_va, r, 16);
            const uint64_t cont = e.CallGuest(fn, {m.handle, hdc, rc_va, data});
            if (e.GuestCallFailed()) { e.HeapFree(rc_va); return false; }
            if ((cont & 0xFFFFFFFFull) == 0) { all_true = false; break; }
        }
        e.HeapFree(rc_va);
        Ret(cpu, all_true ? 1 : 0);
        return true;
    };
    reg("EnumDisplayMonitors", enum_monitors);
    reg("user32.dll!EnumDisplayMonitors", enum_monitors);
    reg("api-ms-win-ntuser-sysparams-l1-1-0.dll!EnumDisplayMonitors", enum_monitors);

    // int GetSystemMetrics(int): the table shared with the x86 executor (GuestSystemMetric,
    // win32_ui_system.hpp) with the primary output of this monitor list as the screen; the virtual
    // desktop entries (76..80) are the union of the monitors.
    reg("GetSystemMetrics", [list](X64CpuState& cpu, X64HybridExecutor& e) {
        const auto idx = static_cast<int32_t>(e.Arg(0));
        const std::vector<Monitor>& ms = list->Get();
        int32_t v[4] = {0, 0, 0, 0}; // virtual desktop: union of the monitors
        for (size_t i = 0; i < ms.size(); ++i) {
            v[0] = i ? std::min(v[0], ms[i].rect[0]) : ms[i].rect[0];
            v[1] = i ? std::min(v[1], ms[i].rect[1]) : ms[i].rect[1];
            v[2] = i ? std::max(v[2], ms[i].rect[2]) : ms[i].rect[2];
            v[3] = i ? std::max(v[3], ms[i].rect[3]) : ms[i].rect[3];
        }
        const int32_t pw = ms.empty() ? 0 : ms.front().rect[2] - ms.front().rect[0];
        const int32_t ph = ms.empty() ? 0 : ms.front().rect[3] - ms.front().rect[1];
        int32_t r = 0;
        switch (idx) {
            case 76: r = v[0]; break;                            // SM_XVIRTUALSCREEN
            case 77: r = v[1]; break;                            // SM_YVIRTUALSCREEN
            case 78: r = v[2] - v[0]; break;                     // SM_CXVIRTUALSCREEN
            case 79: r = v[3] - v[1]; break;                     // SM_CYVIRTUALSCREEN
            case 80: r = static_cast<int32_t>(ms.size()); break; // SM_CMONITORS
            default:
                r = idx < 0 ? 0 : static_cast<int32_t>(GuestSystemMetric(static_cast<uint32_t>(idx), static_cast<uint32_t>(pw),
                                                                          static_cast<uint32_t>(ph)));
                break;
        }
        Ret(cpu, static_cast<uint64_t>(static_cast<uint32_t>(r)));
        return true;
    });
}

// ---- DuplicateHandle ---------------------------------------------------------------------------

constexpr uint32_t kDuplicateCloseSource = 1;

void RegisterHandles(X64HybridExecutor& ex, X64HandleOps ops) {
    using H = X64HybridExecutor::ImportHandler;
    auto o = std::make_shared<X64HandleOps>(std::move(ops));

    // BOOL DuplicateHandle(hSourceProcess, hSource, hTargetProcess, LPHANDLE lpTarget, DWORD access,
    //                      BOOL inherit, DWORD options). Only this process: the table has no other.
    // The new handle shares the object (state, position, name); closing either leaves the other.
    // `access` and `inherit` are not tracked (handles carry no access mask), so SAME_ACCESS and an
    // explicit mask behave alike.
    H dup = [o](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t src_proc = e.Arg(0), src = e.Arg(1), dst_proc = e.Arg(2), out = e.Arg(3);
        const auto options = static_cast<uint32_t>(e.Arg(6));
        auto fail = [&](uint32_t err) { SetLastError(e, err); Ret(cpu, 0); return true; };
        if (!o->is_current_process(src_proc) || !o->is_current_process(dst_proc)) return fail(kErrorInvalidHandle);
        const bool close_source = (options & kDuplicateCloseSource) != 0;
        if (!out) {
            // No target handle: only meaningful with DUPLICATE_CLOSE_SOURCE (it just closes `src`).
            if (!close_source) return fail(kErrorInvalidParameter);
            const uint32_t err = o->close(src);
            if (err) return fail(err);
            Ret(cpu, 1);
            return true;
        }
        uint64_t h = 0;
        if (const uint32_t err = o->duplicate(src, close_source, &h)) return fail(err);
        if (!e.WriteU64(out, h)) {
            o->close(h);
            return fail(kErrorNoAccess);
        }
        Ret(cpu, 1);
        return true;
    };
    ex.RegisterImport("DuplicateHandle", dup);
    ex.RegisterImport("kernel32.dll!DuplicateHandle", dup);
    ex.RegisterImport("kernelbase.dll!DuplicateHandle", dup);
    ex.RegisterImport("api-ms-win-core-handle-l1-1-0.dll!DuplicateHandle", dup);

    // NTSTATUS NtDuplicateObject(SourceProcess, SourceHandle, TargetProcess, PHANDLE Target, Access,
    //                            Attributes, Options): same semantics; DUPLICATE_CLOSE_SOURCE is bit 0.
    ex.RegisterSyscall("NtDuplicateObject", [o](X64HybridExecutor& e) -> uint32_t {
        const uint64_t src_proc = e.SyscallArg(0), src = e.SyscallArg(1), dst_proc = e.SyscallArg(2), out = e.SyscallArg(3);
        const auto options = static_cast<uint32_t>(e.SyscallArg(6));
        if (!o->is_current_process(src_proc) || !o->is_current_process(dst_proc)) return kStatusInvalidHandle;
        const bool close_source = (options & kDuplicateCloseSource) != 0;
        if (!out) {
            if (!close_source) return kStatusInvalidParameter;
            return o->close(src) ? kStatusInvalidHandle : 0;
        }
        uint64_t h = 0;
        if (o->duplicate(src, close_source, &h)) return kStatusInvalidHandle;
        if (!e.WriteU64(out, h)) {
            o->close(h);
            return kStatusAccessViolation;
        }
        return 0;
    });
}

} // namespace

void RegisterX64MonitorAndHandleShims(X64HybridExecutor& ex, X64HandleOps handles, X64WindowRectFn window_rect) {
    RegisterX64ImageHlpShims(ex);
    RegisterMonitors(ex, std::move(window_rect));
    RegisterHandles(ex, std::move(handles));
}

} // namespace macky
