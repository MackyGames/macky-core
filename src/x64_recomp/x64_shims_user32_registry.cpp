// advapi32 registry and user32 window / DPI shims for PE32+ guests (see the header).
//
// The registry is macky/win32_registry.hpp, shared with the x86 shims; this file only moves
// arguments between guest memory and that API (Win64 ABI, sign-extended root keys, UTF-16).

#include "macky/x64_recomp/x64_shims_user32_registry.hpp"

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/win32_window.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorInvalidWindowHandle = 1400;
constexpr size_t kMaxData = 1u << 20; // largest value buffer copied in one call

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(X64HybridExecutor::kTebVa + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

std::u16string ReadW(const X64HybridExecutor& e, uint64_t va, size_t max_len = 4096) {
    std::u16string s;
    for (size_t i = 0; va && i < max_len; ++i) {
        char16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(c);
    }
    return s;
}

// Root keys are 32-bit constants that a 64-bit HKEY carries sign-extended.
HKEY ToHkey(uint64_t v) {
    if ((v >> 32) == 0xFFFFFFFFull && (v & 0x80000000ull)) v &= 0xFFFFFFFFull;
    return reinterpret_cast<HKEY>(static_cast<uintptr_t>(v));
}
uint64_t FromHkey(HKEY h) {
    const auto v = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
    return (v & 0xFFFFFFFF80000000ull) == 0x80000000ull ? v | 0xFFFFFFFF00000000ull : v;
}

bool ReadDword(const X64HybridExecutor& e, uint64_t va, DWORD& v) { return va && e.ReadU32(va, v); }

// ---- registry ----------------------------------------------------------------------------------

struct RegState {
    std::once_flag seeded;
    X64RegistryIdentityFn identity;
};

WindowsRegistryIdentity DefaultIdentity() {
    WindowsRegistryIdentity id;
    dxgi::DxgiFactory f;
    std::unique_ptr<dxgi::DxgiAdapter> a;
    if (f.EnumAdapters(0, &a) == dxgi::S_OK && a) {
        dxgi::DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        id.gpu_name = a->Name();
        id.gpu_vendor_id = d.VendorId;
    }
    return id;
}

// Value data: the guest buffer is copied to the host and back (at most kMaxData bytes).
struct DataBuf {
    uint64_t va = 0, cb_va = 0;
    DWORD cb = 0;
    std::vector<BYTE> host;
    DataBuf(const X64HybridExecutor& e, uint64_t data, uint64_t cb_ptr) : va(data), cb_va(cb_ptr) {
        ReadDword(e, cb_va, cb);
        if (va) host.resize(std::max<size_t>(1, std::min<size_t>(cb, kMaxData)));
        if (va && cb_va) cb = static_cast<DWORD>(std::min<size_t>(cb, host.size()));
    }
    LPBYTE Data() { return va ? host.data() : nullptr; }
    LPDWORD Cb() { return cb_va ? &cb : nullptr; }
    void Finish(X64HybridExecutor& e, LSTATUS st) {
        if (cb_va && (st == 0 || st == static_cast<LSTATUS>(ERROR_MORE_DATA))) e.WriteU32(cb_va, cb);
        if (st == 0 && va && cb) e.WriteMem(va, host.data(), cb);
    }
};

// The registry state of each executor, so the NT registry syscalls seed the store the same way.
std::mutex g_reg_mu;
std::map<const X64HybridExecutor*, std::weak_ptr<RegState>> g_reg;

void RegisterRegistry(X64HybridExecutor& ex, X64RegistryIdentityFn identity) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<RegState>();
    st->identity = identity ? std::move(identity) : X64RegistryIdentityFn(DefaultIdentity);
    {
        std::lock_guard<std::mutex> lock(g_reg_mu);
        g_reg[&ex] = st;
    }
    auto seed = [st] { std::call_once(st->seeded, [&] { SeedWindowsRegistry(st->identity()); }); };
    // Every registry export: seed once, run, return the LSTATUS in EAX.
    auto reg = [&ex, seed](const char* name, std::function<LSTATUS(X64HybridExecutor&)> body) {
        H h = [seed, body](X64CpuState& cpu, X64HybridExecutor& e) {
            seed();
            Ret(cpu, static_cast<uint32_t>(body(e)));
            return true;
        };
        ex.RegisterImport(name, h);
        ex.RegisterImport(std::string("advapi32.dll!") + name, h);
        ex.RegisterImport(std::string("kernelbase.dll!") + name, h);
    };
    auto put_hkey = [](X64HybridExecutor& e, uint64_t va, LSTATUS s, HKEY k) {
        if (s == 0 && va) e.WriteU64(va, FromHkey(k));
        return s;
    };

    // LSTATUS RegOpenKeyEx(hKey, lpSubKey, ulOptions, samDesired, phkResult)
    reg("RegOpenKeyExA", [put_hkey](X64HybridExecutor& e) {
        const uint64_t sub = e.Arg(1), out = e.Arg(4);
        const std::string s = sub ? e.ReadCString(sub, 4096) : "";
        HKEY k = nullptr;
        return put_hkey(e, out, RegOpenKeyExA(ToHkey(e.Arg(0)), sub ? s.c_str() : nullptr, 0, 0, out ? &k : nullptr), k);
    });
    reg("RegOpenKeyExW", [put_hkey](X64HybridExecutor& e) {
        const uint64_t sub = e.Arg(1), out = e.Arg(4);
        const std::u16string s = ReadW(e, sub);
        HKEY k = nullptr;
        return put_hkey(e, out, RegOpenKeyExW(ToHkey(e.Arg(0)), sub ? s.c_str() : nullptr, 0, 0, out ? &k : nullptr), k);
    });
    // LSTATUS RegCreateKeyEx(hKey, lpSubKey, Reserved, lpClass, dwOptions, samDesired, lpSA, phkResult, lpdwDisposition)
    auto create = [put_hkey](bool wide) {
        return [put_hkey, wide](X64HybridExecutor& e) {
            const uint64_t sub = e.Arg(1), out = e.Arg(7), disp_va = e.Arg(8);
            HKEY k = nullptr;
            DWORD disp = 0;
            LSTATUS s;
            if (wide) {
                const std::u16string w = ReadW(e, sub);
                s = RegCreateKeyExW(ToHkey(e.Arg(0)), sub ? w.c_str() : nullptr, 0, 0, out ? &k : nullptr, &disp);
            } else {
                const std::string a = sub ? e.ReadCString(sub, 4096) : "";
                s = RegCreateKeyExA(ToHkey(e.Arg(0)), sub ? a.c_str() : nullptr, 0, nullptr, 0, 0, nullptr,
                                    out ? &k : nullptr, &disp);
            }
            if (s == 0 && disp_va) e.WriteU32(disp_va, disp);
            return put_hkey(e, out, s, k);
        };
    };
    reg("RegCreateKeyExA", create(false));
    reg("RegCreateKeyExW", create(true));
    // LSTATUS RegQueryValueEx(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData)
    auto query = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            const uint64_t name = e.Arg(1), type_va = e.Arg(3);
            if (e.Arg(2)) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            DataBuf d(e, e.Arg(4), e.Arg(5));
            if (d.va && !d.cb_va) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            DWORD type = 0;
            LSTATUS s;
            if (wide) {
                const std::u16string n = ReadW(e, name);
                s = RegQueryValueExW(ToHkey(e.Arg(0)), name ? n.c_str() : nullptr, nullptr, &type, d.Data(), d.Cb());
            } else {
                const std::string n = name ? e.ReadCString(name, 4096) : "";
                s = RegQueryValueExA(ToHkey(e.Arg(0)), name ? n.c_str() : nullptr, nullptr, &type, d.Data(), d.Cb());
            }
            if (type_va && (s == 0 || s == static_cast<LSTATUS>(ERROR_MORE_DATA))) e.WriteU32(type_va, type);
            d.Finish(e, s);
            return s;
        };
    };
    reg("RegQueryValueExA", query(false));
    reg("RegQueryValueExW", query(true));
    // LSTATUS RegSetValueEx(hKey, lpValueName, Reserved, dwType, lpData, cbData)
    auto set = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            const uint64_t name = e.Arg(1), data_va = e.Arg(4);
            const auto type = static_cast<DWORD>(e.Arg(3));
            const auto cb = static_cast<DWORD>(std::min<uint64_t>(e.Arg(5) & 0xFFFFFFFFull, kMaxData));
            std::vector<BYTE> data(cb);
            if (cb && (!data_va || !e.ReadMem(data_va, data.data(), cb))) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            const BYTE* p = cb ? data.data() : nullptr;
            if (wide) {
                const std::u16string n = ReadW(e, name);
                return RegSetValueExW(ToHkey(e.Arg(0)), name ? n.c_str() : nullptr, 0, type, p, cb);
            }
            const std::string n = name ? e.ReadCString(name, 4096) : "";
            return RegSetValueExA(ToHkey(e.Arg(0)), name ? n.c_str() : nullptr, 0, type, p, cb);
        };
    };
    reg("RegSetValueExA", set(false));
    reg("RegSetValueExW", set(true));
    reg("RegCloseKey", [](X64HybridExecutor& e) { return RegCloseKey(ToHkey(e.Arg(0))); });

    // LSTATUS RegEnumKeyEx(hKey, dwIndex, lpName, lpcchName, lpReserved, lpClass, lpcchClass, lpftLastWriteTime)
    auto enum_key = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            const uint64_t name_va = e.Arg(2), cch_va = e.Arg(3), cch_class = e.Arg(6), ft = e.Arg(7);
            DWORD cch = 0;
            if (!ReadDword(e, cch_va, cch) || !name_va) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            cch = std::min<DWORD>(cch, 4096);
            const auto index = static_cast<DWORD>(e.Arg(1));
            LSTATUS s;
            if (wide) {
                std::vector<char16_t> buf(std::max<DWORD>(cch, 1));
                s = RegEnumKeyExW(ToHkey(e.Arg(0)), index, buf.data(), &cch);
                if (s == 0) e.WriteMem(name_va, buf.data(), 2 * (cch + 1));
            } else {
                std::vector<char> buf(std::max<DWORD>(cch, 1));
                s = RegEnumKeyExA(ToHkey(e.Arg(0)), index, buf.data(), &cch);
                if (s == 0) e.WriteMem(name_va, buf.data(), cch + 1);
            }
            if (s == 0 || s == static_cast<LSTATUS>(ERROR_MORE_DATA)) e.WriteU32(cch_va, cch);
            if (s == 0 && cch_class) e.WriteU32(cch_class, 0);
            if (s == 0 && ft) e.WriteU64(ft, 0);
            return s;
        };
    };
    reg("RegEnumKeyExA", enum_key(false));
    reg("RegEnumKeyExW", enum_key(true));
    // LSTATUS RegEnumValue(hKey, dwIndex, lpValueName, lpcchValueName, lpReserved, lpType, lpData, lpcbData)
    auto enum_value = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            const uint64_t name_va = e.Arg(2), cch_va = e.Arg(3), type_va = e.Arg(5);
            DWORD cch = 0;
            if (!ReadDword(e, cch_va, cch) || !name_va) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            cch = std::min<DWORD>(cch, 32768);
            DataBuf d(e, e.Arg(6), e.Arg(7));
            const auto index = static_cast<DWORD>(e.Arg(1));
            DWORD type = 0;
            LSTATUS s;
            if (wide) {
                std::vector<char16_t> buf(std::max<DWORD>(cch, 1));
                s = RegEnumValueW(ToHkey(e.Arg(0)), index, buf.data(), &cch, &type, d.Data(), d.Cb());
                if (s == 0) e.WriteMem(name_va, buf.data(), 2 * (cch + 1));
            } else {
                std::vector<char> buf(std::max<DWORD>(cch, 1));
                s = RegEnumValueA(ToHkey(e.Arg(0)), index, buf.data(), &cch, &type, d.Data(), d.Cb());
                if (s == 0) e.WriteMem(name_va, buf.data(), cch + 1);
            }
            if (s == 0) e.WriteU32(cch_va, cch);
            if (type_va && (s == 0 || s == static_cast<LSTATUS>(ERROR_MORE_DATA))) e.WriteU32(type_va, type);
            d.Finish(e, s);
            return s;
        };
    };
    reg("RegEnumValueA", enum_value(false));
    reg("RegEnumValueW", enum_value(true));
    // LSTATUS RegQueryInfoKey(hKey, lpClass, lpcchClass, lpReserved, lpcSubKeys, lpcbMaxSubKeyLen,
    //   lpcbMaxClassLen, lpcValues, lpcbMaxValueNameLen, lpcbMaxValueLen, lpcbSecurityDescriptor, lpftLastWriteTime)
    auto info = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            RegKeyInfo ki;
            const LSTATUS s = RegQueryInfoKey(ToHkey(e.Arg(0)), wide, &ki);
            if (s != 0) return s;
            DWORD cch_class = 0;
            if (e.Arg(1) && ReadDword(e, e.Arg(2), cch_class) && cch_class) e.WriteMem(e.Arg(1), "\0", wide ? 2 : 1);
            const DWORD outs[12] = {0, 0, 0, 0, ki.subkeys, ki.max_subkey_len, 0, ki.values, ki.max_value_name_len,
                                    ki.max_value_len, 0, 0};
            if (e.Arg(2)) e.WriteU32(e.Arg(2), 0);
            for (int i = 4; i <= 10; ++i)
                if (const uint64_t va = e.Arg(i)) e.WriteU32(va, outs[i]);
            if (const uint64_t ft = e.Arg(11)) e.WriteU64(ft, 0);
            return s;
        };
    };
    reg("RegQueryInfoKeyA", info(false));
    reg("RegQueryInfoKeyW", info(true));
    // LSTATUS RegGetValue(hkey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData)
    auto get_value = [](bool wide) {
        return [wide](X64HybridExecutor& e) {
            const uint64_t sub = e.Arg(1), val = e.Arg(2), type_va = e.Arg(4);
            const auto flags = static_cast<DWORD>(e.Arg(3));
            DataBuf d(e, e.Arg(5), e.Arg(6));
            if (d.va && !d.cb_va) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            const DWORD in_cb = d.cb;
            DWORD type = 0;
            LSTATUS s;
            if (wide) {
                const std::u16string su = ReadW(e, sub), v = ReadW(e, val);
                s = RegGetValueW(ToHkey(e.Arg(0)), sub ? su.c_str() : nullptr, val ? v.c_str() : nullptr, flags, &type,
                                 d.Data(), d.Cb());
            } else {
                const std::string su = sub ? e.ReadCString(sub, 4096) : "", v = val ? e.ReadCString(val, 4096) : "";
                s = RegGetValueA(ToHkey(e.Arg(0)), sub ? su.c_str() : nullptr, val ? v.c_str() : nullptr, flags, &type,
                                 d.Data(), d.Cb());
            }
            if (type_va && (s == 0 || s == static_cast<LSTATUS>(ERROR_MORE_DATA))) e.WriteU32(type_va, type);
            if (s != 0 && (flags & RRF_ZEROONFAILURE) && d.va && in_cb) {
                const std::vector<BYTE> zero(in_cb, 0);
                e.WriteMem(d.va, zero.data(), zero.size());
            }
            d.Finish(e, s);
            return s;
        };
    };
    reg("RegGetValueA", get_value(false));
    reg("RegGetValueW", get_value(true));
    // LSTATUS RegOpenCurrentUser(samDesired, phkResult): HKEY_CURRENT_USER (one user).
    reg("RegOpenCurrentUser", [put_hkey](X64HybridExecutor& e) {
        if (!e.Arg(1)) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
        return put_hkey(e, e.Arg(1), static_cast<LSTATUS>(ERROR_SUCCESS), HKEY_CURRENT_USER);
    });
    // LSTATUS RegConnectRegistry(lpMachineName, hKey, phkResult): only this machine (NULL / empty name).
    auto connect = [put_hkey](bool wide) {
        return [put_hkey, wide](X64HybridExecutor& e) {
            const uint64_t m = e.Arg(0);
            const bool local = !m || (wide ? ReadW(e, m).empty() : e.ReadCString(m, 256).empty());
            if (!local) return static_cast<LSTATUS>(53); // ERROR_BAD_NETPATH
            if (!e.Arg(2)) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
            return put_hkey(e, e.Arg(2), static_cast<LSTATUS>(ERROR_SUCCESS), ToHkey(e.Arg(1)));
        };
    };
    reg("RegConnectRegistryA", connect(false));
    reg("RegConnectRegistryW", connect(true));

    // BOOL GetUserName(lpBuffer, pcbBuffer): "macky", as the x86 shim; pcbBuffer counts the NUL.
    auto user = [](bool wide) {
        return [wide](X64CpuState& cpu, X64HybridExecutor& e) {
            static const char kUser[] = "macky";
            const uint64_t buf = e.Arg(0), pcb = e.Arg(1);
            DWORD n = 0;
            if (!ReadDword(e, pcb, n)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            const DWORD need = sizeof(kUser);
            e.WriteU32(pcb, need);
            if (n < need || !buf) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
            if (wide) {
                const std::u16string w = RegistryWiden(std::string(kUser, need));
                e.WriteMem(buf, w.data(), 2 * w.size());
            } else {
                e.WriteMem(buf, kUser, need);
            }
            Ret(cpu, 1);
            return true;
        };
    };
    ex.RegisterImport("GetUserNameA", user(false));
    ex.RegisterImport("GetUserNameW", user(true));
}

// ---- user32: DPI and window rectangles -----------------------------------------------------------

constexpr uint64_t kDesktopHwnd = 0x10010; // what GetDesktopWindow hands out
constexpr uint64_t kDpiUnaware = ~0ull;     // DPI_AWARENESS_CONTEXT_UNAWARE (-1)
constexpr uint64_t kDpiSystemAware = ~0ull - 1; // DPI_AWARENESS_CONTEXT_SYSTEM_AWARE (-2)

struct UiState {
    std::mutex mutex;
    std::vector<dxgi::DxgiOutputInfo> outputs;
    std::chrono::steady_clock::time_point taken;
    bool dpi_aware = false;
    uint64_t thread_context = kDpiUnaware;
    X64WindowRectFn window_rect;

    // Primary output: rectangle (pixels) and dpi. Snapshot refreshed once a second.
    void Primary(int32_t rect[4], uint32_t* dpi) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto now = std::chrono::steady_clock::now();
        if (outputs.empty() || now - taken > std::chrono::seconds(1)) {
            outputs = dxgi::EnumerateOutputs();
            taken = now;
        }
        if (outputs.empty()) {
            const int32_t r[4] = {0, 0, 1920, 1080};
            std::memcpy(rect, r, sizeof(r));
            if (dpi) *dpi = 96;
            return;
        }
        const dxgi::DxgiOutputInfo& o = outputs.front();
        rect[0] = o.left;
        rect[1] = o.top;
        rect[2] = o.right;
        rect[3] = o.bottom;
        if (dpi) *dpi = o.dpi ? o.dpi : 96;
    }
    // Window rectangle in screen pixels; false for NULL.
    bool WindowRect(uint64_t hwnd, int32_t r[4]) {
        if (!hwnd) return false;
        if (hwnd != kDesktopHwnd && window_rect && window_rect(hwnd, r)) return true;
        Primary(r, nullptr);
        return true;
    }
};

void RegisterUser32(X64HybridExecutor& ex, X64WindowRectFn window_rect) {
    auto ui = std::make_shared<UiState>();
    ui->window_rect = std::move(window_rect);
    auto reg = [&ex](const char* name, X64HybridExecutor::ImportHandler h) {
        ex.RegisterImport(name, h);
        ex.RegisterImport(std::string("user32.dll!") + name, h);
    };

    // BOOL SetProcessDPIAware(void): from now on DPI queries answer the panel's real dpi.
    reg("SetProcessDPIAware", [ui](X64CpuState& cpu, X64HybridExecutor&) {
        std::lock_guard<std::mutex> lock(ui->mutex);
        ui->dpi_aware = true;
        ui->thread_context = kDpiSystemAware;
        Ret(cpu, 1);
        return true;
    });
    // BOOL SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT): any aware context (-2..-5) counts.
    reg("SetProcessDpiAwarenessContext", [ui](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t c = e.Arg(0);
        if (c < ~0ull - 4) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::lock_guard<std::mutex> lock(ui->mutex);
        ui->dpi_aware = c != kDpiUnaware;
        ui->thread_context = c;
        Ret(cpu, 1);
        return true;
    });
    // DPI_AWARENESS_CONTEXT SetThreadDpiAwarenessContext(ctx): returns the previous context.
    reg("SetThreadDpiAwarenessContext", [ui](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t c = e.Arg(0);
        if (c < ~0ull - 4) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::lock_guard<std::mutex> lock(ui->mutex);
        Ret(cpu, ui->thread_context);
        ui->thread_context = c;
        return true;
    });
    // UINT GetDpiForSystem(void) / GetDpiForWindow(HWND): 96 until the process is DPI aware.
    auto dpi = [ui](bool window) {
        return [ui, window](X64CpuState& cpu, X64HybridExecutor& e) {
            if (window && !e.Arg(0)) { SetLastError(e, kErrorInvalidWindowHandle); Ret(cpu, 0); return true; }
            int32_t r[4];
            uint32_t d = 96;
            ui->Primary(r, &d);
            bool aware;
            {
                std::lock_guard<std::mutex> lock(ui->mutex);
                aware = ui->dpi_aware;
            }
            Ret(cpu, aware ? d : 96);
            return true;
        };
    };
    reg("GetDpiForSystem", dpi(false));
    reg("GetDpiForWindow", dpi(true));

    reg("GetDesktopWindow", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, kDesktopHwnd); return true; });
    reg("IsIconic", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });

    // BOOL GetWindowRect(HWND, LPRECT) / GetClientRect(HWND, LPRECT): client = {0, 0, w, h}.
    auto rect = [ui](bool client) {
        return [ui, client](X64CpuState& cpu, X64HybridExecutor& e) {
            int32_t r[4];
            // A window of the user32 table (x64_shims_user32_windows): its real rectangle / client area.
            const auto table = X64WindowingOf(e);
            const bool known = table && (client ? table->ClientScreenRect(e.Arg(0), r) : table->WindowRect(e.Arg(0), r));
            if (!known && !ui->WindowRect(e.Arg(0), r)) { SetLastError(e, kErrorInvalidWindowHandle); Ret(cpu, 0); return true; }
            if (client) {
                r[2] -= r[0];
                r[3] -= r[1];
                r[0] = r[1] = 0;
            }
            if (!e.Arg(1) || !e.WriteMem(e.Arg(1), r, 16)) { SetLastError(e, 998); Ret(cpu, 0); return true; }
            Ret(cpu, 1);
            return true;
        };
    };
    reg("GetWindowRect", rect(false));
    reg("GetClientRect", rect(true));

    // Client origin in screen pixels (no frame: the window's top-left). NULL = the desktop (0, 0).
    auto origin = [ui](const X64HybridExecutor& e, uint64_t hwnd, int32_t* x, int32_t* y) {
        int32_t r[4] = {};
        const auto table = X64WindowingOf(e);
        if (table && table->ClientScreenRect(hwnd, r)) {
            *x = r[0];
            *y = r[1];
            return;
        }
        if (hwnd && hwnd != kDesktopHwnd) ui->WindowRect(hwnd, r);
        *x = hwnd == kDesktopHwnd ? 0 : r[0];
        *y = hwnd == kDesktopHwnd ? 0 : r[1];
    };
    // BOOL ClientToScreen / ScreenToClient(HWND, LPPOINT)
    auto to_screen = [origin](int sign) {
        return [origin, sign](X64CpuState& cpu, X64HybridExecutor& e) {
            int32_t p[2];
            if (!e.Arg(0) || !e.Arg(1) || !e.ReadMem(e.Arg(1), p, 8)) { Ret(cpu, 0); return true; }
            int32_t x, y;
            origin(e, e.Arg(0), &x, &y);
            p[0] += sign * x;
            p[1] += sign * y;
            e.WriteMem(e.Arg(1), p, 8);
            Ret(cpu, 1);
            return true;
        };
    };
    reg("ClientToScreen", to_screen(1));
    reg("ScreenToClient", to_screen(-1));
    // int MapWindowPoints(hFrom, hTo, LPPOINT, cPoints): MAKELONG(dx, dy).
    reg("MapWindowPoints", [origin](X64CpuState& cpu, X64HybridExecutor& e) {
        int32_t fx, fy, tx, ty;
        origin(e, e.Arg(0), &fx, &fy);
        origin(e, e.Arg(1), &tx, &ty);
        const int32_t dx = fx - tx, dy = fy - ty;
        const uint64_t pts = e.Arg(2);
        const auto n = static_cast<uint32_t>(e.Arg(3));
        for (uint32_t i = 0; pts && i < n && i < 0x10000; ++i) {
            int32_t p[2];
            if (!e.ReadMem(pts + 8ull * i, p, 8)) break;
            p[0] += dx;
            p[1] += dy;
            e.WriteMem(pts + 8ull * i, p, 8);
        }
        Ret(cpu, (static_cast<uint32_t>(dy & 0xFFFF) << 16) | static_cast<uint32_t>(dx & 0xFFFF));
        return true;
    });

    // BOOL AdjustWindowRect(LPRECT, style, bMenu) / AdjustWindowRectEx(..., exStyle): the frame of the
    // window model (win32wnd::FrameInsets), read from the one GetSystemMetrics table (SM_CXSIZEFRAME 4,
    // SM_CXBORDER 1, SM_CYCAPTION 23). The menu bar is not added (SM_CYMENU is not reported).
    auto adjust = [](X64CpuState& cpu, X64HybridExecutor& e) {
        int32_t r[4];
        if (!e.Arg(0) || !e.ReadMem(e.Arg(0), r, 16)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        int32_t in[4];
        win32wnd::FrameInsets(static_cast<uint32_t>(e.Arg(1)), in);
        r[0] -= in[0];
        r[1] -= in[1];
        r[2] += in[2];
        r[3] += in[3];
        e.WriteMem(e.Arg(0), r, 16);
        Ret(cpu, 1);
        return true;
    };
    reg("AdjustWindowRect", adjust);
    reg("AdjustWindowRectEx", adjust);

    reg("IsRectEmpty", [](X64CpuState& cpu, X64HybridExecutor& e) {
        int32_t r[4];
        Ret(cpu, !e.Arg(0) || !e.ReadMem(e.Arg(0), r, 16) || r[2] <= r[0] || r[3] <= r[1] ? 1 : 0);
        return true;
    });
    reg("SetRectEmpty", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const int32_t z[4] = {};
        Ret(cpu, e.Arg(0) && e.WriteMem(e.Arg(0), z, 16) ? 1 : 0);
        return true;
    });
}

} // namespace

void X64EnsureRegistrySeeded(const X64HybridExecutor& ex) {
    std::shared_ptr<RegState> st;
    {
        std::lock_guard<std::mutex> lock(g_reg_mu);
        auto it = g_reg.find(&ex);
        if (it != g_reg.end()) st = it->second.lock();
    }
    if (st) {
        std::call_once(st->seeded, [&] { SeedWindowsRegistry(st->identity()); });
    } else {
        static std::once_flag fallback;
        std::call_once(fallback, [] { SeedWindowsRegistry(DefaultIdentity()); });
    }
}

void RegisterX64User32AndRegistryShims(X64HybridExecutor& ex, X64WindowRectFn window_rect,
                                       X64RegistryIdentityFn identity) {
    RegisterRegistry(ex, std::move(identity));
    RegisterUser32(ex, std::move(window_rect));
}

} // namespace macky
