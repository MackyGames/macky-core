// user32 monitors and kernel32 DuplicateHandle for PE32+ guests (see the header).
//
// Monitors come from dxgi::EnumerateOutputs(), the list IDXGIOutput is built from, so a game that
// asks DXGI for an output's Monitor/DeviceName and then GetMonitorInfo gets one consistent answer.
// Nothing here talks to CoreGraphics itself.

#include "macky/x64_recomp/x64_shims_monitor_handle.hpp"

#include "macky/x64_recomp/x64_shims_console.hpp"
#include "macky/x64_recomp/x64_shims_imagehlp.hpp"

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/win32_ui_system.hpp"

#include <algorithm>
#include <cctype>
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
    uint32_t rotation = 1; // DXGI_MODE_ROTATION_* (1 = identity)
    struct Mode { uint32_t width, height, hz; };
    Mode current{};        // the current mode (hz rounded to the nearest integer)
    std::vector<Mode> modes; // EnumDisplaySettings order: width, height, refresh ascending, no duplicates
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
                m.rotation = o.rotation;
                const auto hz = [](const dxgi::DXGI_RATIONAL& r) {
                    return r.Denominator ? static_cast<uint32_t>((r.Numerator + r.Denominator / 2) / r.Denominator) : 60u;
                };
                m.current = {o.width, o.height, hz(o.refresh)};
                for (const auto& d : o.modes) {
                    const Monitor::Mode md{d.Width, d.Height, hz(d.RefreshRate)};
                    const bool dup = std::any_of(m.modes.begin(), m.modes.end(), [&](const Monitor::Mode& x) {
                        return x.width == md.width && x.height == md.height && x.hz == md.hz;
                    });
                    if (!dup) m.modes.push_back(md);
                }
                if (m.modes.empty() && m.current.width) m.modes.push_back(m.current);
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

// ---- EnumDisplayDevices / EnumDisplaySettings ----------------------------------------------------

std::string ReadWide(X64HybridExecutor& e, uint64_t va, size_t max_chars = 256) {
    std::string out;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return out;
}

bool IEquals(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

// Writes `s` as a NUL-terminated CHAR / WCHAR array of `cap` elements at `buf` (truncated, always terminated).
void PutString(uint8_t* buf, size_t cap, const std::string& s, bool wide) {
    const size_t n = std::min(s.size(), cap - 1);
    for (size_t i = 0; i < n; ++i) {
        if (wide) { const uint16_t c = static_cast<unsigned char>(s[i]); std::memcpy(buf + 2 * i, &c, 2); }
        else buf[i] = static_cast<uint8_t>(s[i]);
    }
}
void Put32(uint8_t* buf, size_t off, uint32_t v) { std::memcpy(buf + off, &v, 4); }
void Put16(uint8_t* buf, size_t off, uint16_t v) { std::memcpy(buf + off, &v, 2); }

constexpr uint32_t kEddGetDeviceInterfaceName = 1;
constexpr uint32_t kDisplayDeviceAttachedToDesktop = 1, kDisplayDevicePrimary = 4, kDisplayDeviceActive = 1, kDisplayDeviceAttached = 2;
constexpr int32_t kEnumCurrentSettings = -1, kEnumRegistrySettings = -2;
constexpr uint32_t kDmPosition = 0x20, kDmDisplayOrientation = 0x80, kDmBitsPerPel = 0x40000, kDmPelsWidth = 0x80000,
                   kDmPelsHeight = 0x100000, kDmDisplayFrequency = 0x400000;

void RegisterDisplayDevices(X64HybridExecutor& ex, std::shared_ptr<MonitorList> list) {
    using H = X64HybridExecutor::ImportHandler;
    const auto reg3 = [&](const char* fn, const H& h) {
        ex.RegisterImport(fn, h);
        ex.RegisterImport(std::string("user32.dll!") + fn, h);
        ex.RegisterImport(std::string("api-ms-win-ntuser-sysparams-l1-1-0.dll!") + fn, h);
    };

    // BOOL EnumDisplayDevicesA/W(lpDevice, iDevNum, PDISPLAY_DEVICE, dwFlags). lpDevice NULL lists the adapters (one per
    // output, "\\.\DISPLAYn"); a device name lists the monitors attached to it (one, iDevNum 0, "\\.\DISPLAYn\Monitor0").
    // cb must cover everything up to DeviceKey (A: 296, W: 584 bytes); DeviceKey is written when cb covers it too (A: 424,
    // W: 840). Past the last device -> FALSE with the last error untouched (loops end on it); a bad pointer or cb, or an
    // unknown device name -> FALSE with ERROR_INVALID_PARAMETER. EDD_GET_DEVICE_INTERFACE_NAME makes a monitor's DeviceID
    // its interface path.
    const auto enum_devices = [list](bool wide) -> H {
        return [list, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t dev_va = e.Arg(0), out = e.Arg(2);
            const auto index = static_cast<uint32_t>(e.Arg(1));
            const auto flags = static_cast<uint32_t>(e.Arg(3));
            const size_t ch = wide ? 2 : 1;
            const size_t o_str = 4 + 32 * ch, o_state = o_str + 128 * ch, o_id = o_state + 4, o_key = o_id + 128 * ch, full = o_key + 128 * ch;
            auto fail = [&](uint32_t err) { if (err) SetLastError(e, err); Ret(cpu, 0); return true; };
            uint32_t cb = 0;
            if (!out || !e.ReadU32(out, cb) || cb < o_key) return fail(kErrorInvalidParameter);
            const std::vector<Monitor>& ms = list->Get();
            const Monitor* adapter = nullptr;
            size_t adapter_index = 0;
            if (dev_va) {
                const std::string name = wide ? ReadWide(e, dev_va) : e.ReadCString(dev_va, 256);
                for (size_t i = 0; i < ms.size(); ++i)
                    if (IEquals(ms[i].device, name)) { adapter = &ms[i]; adapter_index = i; break; }
                if (!adapter) return fail(kErrorInvalidParameter);
                if (index != 0) return fail(0); // one monitor per adapter
            } else {
                if (index >= ms.size()) return fail(0);
                adapter = &ms[index];
                adapter_index = index;
            }
            std::vector<uint8_t> buf(full, 0);
            Put32(buf.data(), 0, cb);
            const std::string idx = std::to_string(adapter_index);
            const std::string four = std::string(4 - std::min<size_t>(4, idx.size()), '0') + idx;
            if (!dev_va) {
                PutString(buf.data() + 4, 32, adapter->device, wide);
                PutString(buf.data() + o_str, 128, "Apple GPU", wide);
                Put32(buf.data(), o_state, kDisplayDeviceAttachedToDesktop | (adapter_index == 0 ? kDisplayDevicePrimary : 0u));
                PutString(buf.data() + o_id, 128, "PCI\\VEN_106B&DEV_0000&SUBSYS_00000000&REV_00", wide);
                PutString(buf.data() + o_key, 128,
                          "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video\\{5D2F8A1B-7E60-4B6A-9C3E-A7C9B8E24F1D}\\" + four, wide);
            } else {
                PutString(buf.data() + 4, 32, adapter->device + "\\Monitor0", wide);
                PutString(buf.data() + o_str, 128, "Generic PnP Monitor", wide);
                Put32(buf.data(), o_state, kDisplayDeviceActive | kDisplayDeviceAttached);
                PutString(buf.data() + o_id, 128,
                          (flags & kEddGetDeviceInterfaceName)
                              ? "\\\\?\\DISPLAY#Default_Monitor#1&0&UID" + idx + "#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"
                              : "MONITOR\\DEFAULT_MONITOR\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\" + four,
                          wide);
                PutString(buf.data() + o_key, 128,
                          "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Class\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\" + four, wide);
            }
            if (!e.WriteMem(out + 4, buf.data() + 4, std::min<size_t>(cb, full) - 4)) return fail(kErrorInvalidParameter);
            Ret(cpu, 1);
            return true;
        };
    };
    reg3("EnumDisplayDevicesA", enum_devices(false));
    reg3("EnumDisplayDevicesW", enum_devices(true));

    // BOOL EnumDisplaySettings[Ex]A/W(lpszDeviceName, iModeNum, LPDEVMODE, [dwFlags]). NULL names the primary display.
    // iModeNum 0.. walks the modes of the output (32 bpp, width/height/refresh ascending); ENUM_CURRENT_SETTINGS (-1) and
    // ENUM_REGISTRY_SETTINGS (-2) give the current mode, with position and orientation. The end of the list -> FALSE with
    // the last error untouched. DEVMODEA is 156 bytes, DEVMODEW 220; dmSize and dmDriverExtra are written back.
    const auto enum_settings = [list](bool wide) -> H {
        return [list, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t name_va = e.Arg(0), out = e.Arg(2);
            const auto mode = static_cast<int32_t>(e.Arg(1));
            const size_t ch = wide ? 2 : 1;
            // Offsets that follow dmFormName[32] move by 32 * ch bytes.
            const size_t o_fields = 32 * ch + 8, o_pos = o_fields + 4;
            const size_t o_orientation = o_pos + 8, o_formname = o_orientation + 8 + 2 * 5; // color, duplex, yres, tt, collate
            const size_t o_logpix = o_formname + 32 * ch, o_bpp = o_logpix + 2, o_w = o_bpp + 4, o_h = o_w + 4, o_flags = o_h + 4,
                         o_freq = o_flags + 4, full = o_freq + 4 + 8 * 4; // ICM method/intent, media, dither, reserved x2, panning x2
            auto fail = [&](uint32_t err) { if (err) SetLastError(e, err); Ret(cpu, 0); return true; };
            if (!out) return fail(kErrorInvalidParameter);
            const std::vector<Monitor>& ms = list->Get();
            const Monitor* m = nullptr;
            if (name_va) {
                const std::string name = wide ? ReadWide(e, name_va) : e.ReadCString(name_va, 256);
                for (const Monitor& c : ms) if (IEquals(c.device, name)) { m = &c; break; }
                if (!m) return fail(kErrorInvalidParameter);
            } else if (!ms.empty()) {
                m = &ms.front();
            }
            if (!m) return fail(kErrorInvalidParameter);
            const bool current = mode == kEnumCurrentSettings || mode == kEnumRegistrySettings;
            if (!current && (mode < 0 || static_cast<size_t>(mode) >= m->modes.size())) return fail(mode < 0 ? kErrorInvalidParameter : 0);
            const Monitor::Mode& md = current ? m->current : m->modes[static_cast<size_t>(mode)];
            std::vector<uint8_t> buf(full, 0);
            PutString(buf.data(), 32, m->device, wide);
            Put16(buf.data(), 32 * ch, 0x0401);                          // dmSpecVersion (DM_SPECVERSION)
            Put16(buf.data(), 32 * ch + 4, static_cast<uint16_t>(full)); // dmSize
            uint32_t fields = kDmBitsPerPel | kDmPelsWidth | kDmPelsHeight | kDmDisplayFrequency;
            if (current) {
                fields |= kDmPosition | kDmDisplayOrientation;
                Put32(buf.data(), o_pos, static_cast<uint32_t>(m->rect[0]));
                Put32(buf.data(), o_pos + 4, static_cast<uint32_t>(m->rect[1]));
                Put32(buf.data(), o_orientation, m->rotation >= 2 && m->rotation <= 4 ? m->rotation - 1 : 0); // DMDO_DEFAULT/90/180/270
            }
            Put32(buf.data(), o_fields, fields);
            Put32(buf.data(), o_bpp, 32);
            Put32(buf.data(), o_w, md.width);
            Put32(buf.data(), o_h, md.height);
            Put32(buf.data(), o_freq, md.hz);
            if (!e.WriteMem(out, buf.data(), full)) return fail(kErrorInvalidParameter);
            Ret(cpu, 1);
            return true;
        };
    };
    reg3("EnumDisplaySettingsA", enum_settings(false));
    reg3("EnumDisplaySettingsW", enum_settings(true));
    reg3("EnumDisplaySettingsExA", enum_settings(false));
    reg3("EnumDisplaySettingsExW", enum_settings(true));
}

void RegisterMonitors(X64HybridExecutor& ex, X64WindowRectFn window_rect) {
    using H = X64HybridExecutor::ImportHandler;
    auto list = std::make_shared<MonitorList>();
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    RegisterDisplayDevices(ex, list);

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
                                   "WriteProcessMemory", "PowerCreateRequest", "PowerSetRequest", "PowerClearRequest",
                                   "SetThreadExecutionState"}) {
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
            // kernel32 console family: the main thread (0x1437ec9c7) resolves GetConsoleWindow (hash 0xb7e62d30110fc1b0, wrapper
            // 0x1438c4ed0) the same way; a miss is cached as 0 and tail-jumped to: rip 0.
            PublishX64ConsoleExports(e);
            // user32: the anti-tamper's window-scanning thread (0x1020) resolves GetShellWindow (hash 0x5baf20486d6dc273,
            // wrapper 0x1438c61c8, cached at 0x1453fe960) and its siblings the same way: a miss is cached as 0 and tail-jumped to.
            // None of these is imported by the exe, so they are exported here, after the clock check, not at registration.
            for (const char* fn : {"GetShellWindow", "GetWindowThreadProcessId", "IsWindowVisible", "GetParent", "GetAncestor",
                                   "GetWindow", "IsWindowEnabled", "IsZoomed", "GetWindowTextA", "GetWindowTextW",
                                   "GetWindowTextLengthA", "GetWindowTextLengthW", "CallWindowProcA", "CallWindowProcW",
                                   "GetDesktopWindow", "GetWindowRect", "GetClientRect", "ClientToScreen", "ScreenToClient",
                                   "GetCursorPos", "SetCursorPos", "SetCapture", "GetForegroundWindow", "GetKeyState",
                                   "GetAsyncKeyState", "ShowWindow",
                                   // window enumeration: wrapper 0x1438c43a0 resolves EnumWindows (hash 0xd2be6263b1398dbd) from the
                                   // callback thread 0x1028; GetClassNameW (0x51321b68af96ef7f) is its sibling
                                   "EnumWindows", "EnumChildWindows", "EnumThreadWindows", "GetClassNameA", "GetClassNameW",
                                   // the EnumWindows callback reads each window's style (GetWindowLongPtrA, hash 0x40d99f84f85ef56c, with
                                   // GWL_STYLE on Progman) and layered state (GetLayeredWindowAttributes, 0x066adc4512ee3090)
                                   "GetWindowLongA", "GetWindowLongW", "GetWindowLongPtrA", "GetWindowLongPtrW",
                                   "GetLayeredWindowAttributes", "IsWindow", "IsChild", "GetWindowPlacement",
                                   // display enumeration: wrapper 0x1438c4058 resolves EnumDisplayDevicesW (hash 0x27ec59b77a77ed0a)
                                   "EnumDisplayDevicesA", "EnumDisplayDevicesW", "EnumDisplaySettingsA", "EnumDisplaySettingsW",
                                   "EnumDisplaySettingsExA", "EnumDisplaySettingsExW"}) {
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
