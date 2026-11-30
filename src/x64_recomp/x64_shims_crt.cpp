#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>

#include <sys/stat.h>
#include <unistd.h>

namespace macky {

namespace {

using R = X64CpuState;

// winerror.h
constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorFileNotFound = 2;
constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint32_t kErrorNotEnoughMemory = 8;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorModNotFound = 126;
constexpr uint32_t kErrorProcNotFound = 127;
constexpr uint32_t kErrorEnvvarNotFound = 203;
constexpr uint32_t kErrorInvalidAddress = 487;

// TEB64 offsets.
constexpr uint64_t kTebLastError = 0x68;
constexpr uint64_t kTebTlsSlots = 0x1480;     // 64 inline TLS slots
constexpr int kTlsSlots = 64;

// Opaque handles (never dereferenced by the guest).
constexpr uint64_t kProcessHeapHandle = 0x00000000'7FFC0000ull;
constexpr uint64_t kCurrentProcessPseudo = ~0ull;      // (HANDLE)-1
constexpr uint64_t kCurrentThreadPseudo = ~0ull - 1;   // (HANDLE)-2

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string AbsoluteWindowsPath(const std::string& cwd, std::string p);

struct State {
    X64CrtShimConfig cfg;
    std::string command_line;
    std::string current_dir; // Windows path, no trailing backslash (except "C:\")
    // Guest copies (allocated lazily on the guest heap).
    uint64_t cmdline_a = 0, cmdline_w = 0;
    uint64_t argc_va = 0, argv_va = 0, wargv_va = 0;
    uint64_t environ_va = 0, wenviron_va = 0;
    uint64_t commode_va = 0, fmode_va = 0, errno_va = 0, doserrno_va = 0;
    uint64_t module_path_a = 0, module_path_w = 0;
    // Thread-locale / app state.
    int app_type = 0;
    int fmode = 0;
    int new_mode = 0;
    int thread_locale = 0; // _configthreadlocale: 0 = not yet changed (reports _DISABLE_PER_THREAD_LOCALE)
    uint64_t invalid_parameter_handler = 0;
    uint64_t purecall_handler = 0;
    uint64_t terminate_handler = 0;
    uint64_t new_handler = 0;
    uint64_t usermatherr = 0;
    uint64_t tls_exe_atexit_callback = 0;
    uint64_t unhandled_exception_filter = 0;
    uint32_t error_mode = 0;
    // atexit lists (process-wide, _crt_atexit / _crt_at_quick_exit).
    std::vector<uint64_t> atexit_fns;
    std::vector<uint64_t> at_quick_exit_fns;
    // TLS.
    bool tls_used[kTlsSlots] = {};
    uint64_t next_heap_handle = kProcessHeapHandle + 0x10000;
    // Kernel objects (events, mutexes, semaphores). Handles are multiples of 4 from 0x100.
    struct KObject {
        enum Kind { Event, Mutex, Semaphore, Thread } kind = Event;
        bool manual_reset = false;
        bool signaled = false;
        int64_t count = 0, max_count = 0; // semaphore
        uint32_t owner = 0, recursion = 0; // mutex
        uint32_t thread_id = 0;            // thread
        std::string name;
        int refs = 1;
    };
    std::unordered_map<uint64_t, std::shared_ptr<KObject>> handles;
    uint64_t next_handle = 0x100;
    uint32_t next_thread_id = X64HybridExecutor::kGuestThreadId + 4;

    // Host path for a Windows path through cfg.path_map; empty when no prefix matches.
    std::string HostPath(const std::string& win) const {
        const std::string abs = AbsoluteWindowsPath(current_dir, win);
        const std::string low = Lower(abs);
        size_t best = 0;
        std::string host;
        for (const auto& [prefix, dir] : cfg.path_map) {
            std::string pl = Lower(prefix);
            while (pl.size() > 3 && pl.back() == '\\') pl.pop_back();
            const bool match = low == pl || (low.rfind(pl, 0) == 0 && (pl.back() == '\\' || low[pl.size()] == '\\'));
            if (match && pl.size() >= best) {
                best = pl.size();
                std::string rest = abs.substr(pl.size());
                for (char& c : rest) if (c == '\\') c = '/';
                host = dir + rest;
            }
        }
        return host;
    }
};

// ---- guest memory helpers ----

uint64_t Ret(X64CpuState& cpu, uint64_t v) {
    cpu.gpr[R::RAX] = v;
    return v;
}

uint32_t ReadU32(const X64HybridExecutor& ex, uint64_t va) {
    uint32_t v = 0;
    ex.ReadU32(va, v);
    return v;
}

std::u16string ReadW(const X64HybridExecutor& ex, uint64_t va, size_t max_len = 4096) {
    std::u16string s;
    for (size_t i = 0; i < max_len; ++i) {
        uint16_t c = 0;
        if (!ex.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

std::string Narrow(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) s.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return s;
}

std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w.push_back(static_cast<char16_t>(c));
    return w;
}

uint64_t AllocString(X64HybridExecutor& ex, const std::string& s) {
    const uint64_t va = ex.HeapAlloc(s.size() + 1, true);
    if (va) ex.WriteMem(va, s.data(), s.size());
    return va;
}

uint64_t AllocWString(X64HybridExecutor& ex, const std::u16string& w) {
    const uint64_t va = ex.HeapAlloc(2 * (w.size() + 1), true);
    if (va) ex.WriteMem(va, w.data(), 2 * w.size());
    return va;
}

uint64_t AllocInt(X64HybridExecutor& ex, uint32_t v) {
    const uint64_t va = ex.HeapAlloc(4, true);
    if (va) ex.WriteU32(va, v);
    return va;
}

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(X64HybridExecutor::kTebVa + kTebLastError, code); }

// Copies n bytes guest -> guest, through host pointers when both ranges sit in one segment.
bool GuestMove(X64HybridExecutor& ex, uint64_t dst, uint64_t src, uint64_t n) {
    if (n == 0) return true;
    uint8_t* d = ex.Memory().Translate(dst, n);
    const uint8_t* s = ex.Memory().Translate(src, n);
    if (d && s) {
        std::memmove(d, s, n);
        return true;
    }
    std::vector<uint8_t> tmp(n);
    return ex.ReadMem(src, tmp.data(), n) && ex.WriteMem(dst, tmp.data(), n);
}

bool GuestFill(X64HybridExecutor& ex, uint64_t dst, uint8_t value, uint64_t n) {
    if (n == 0) return true;
    if (uint8_t* d = ex.Memory().Translate(dst, n)) {
        std::memset(d, value, n);
        return true;
    }
    std::vector<uint8_t> tmp(n, value);
    return ex.WriteMem(dst, tmp.data(), n);
}

// Virtual clock of the executor (shared with KUSER_SHARED_DATA).
uint64_t VirtualMicros(State&, X64HybridExecutor& ex) { return ex.VirtualMicros(); }
constexpr uint64_t kFileTimeOrigin = X64HybridExecutor::kFileTimeOrigin;

std::string NormalizeDll(std::string name) {
    name = Lower(name);
    const size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.find('.') == std::string::npos) name += ".dll";
    return name;
}

bool IsSystemDll(const std::string& dll) {
    return dll == "kernel32.dll" || dll == "kernelbase.dll" || dll == "ntdll.dll";
}

// Absolute Windows path for `p` (drive-relative and relative paths resolved against cwd, "." and
// ".." collapsed, '/' accepted as a separator).
std::string AbsoluteWindowsPath(const std::string& cwd, std::string p) {
    for (char& c : p) if (c == '/') c = '\\';
    if (p.rfind("\\\\?\\", 0) == 0) p = p.substr(4);
    std::string full;
    if (p.size() >= 2 && p[1] == ':') full = p.size() >= 3 && p[2] == '\\' ? p : cwd + "\\" + p.substr(2);
    else if (!p.empty() && p[0] == '\\') full = cwd.substr(0, 2) + p;
    else full = cwd + "\\" + p;
    std::vector<std::string> parts;
    size_t i = 3;
    std::string drive = full.substr(0, 2);
    while (i <= full.size()) {
        size_t j = full.find('\\', i);
        if (j == std::string::npos) j = full.size();
        std::string part = full.substr(i, j - i);
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != ".") parts.push_back(part);
        i = j + 1;
    }
    std::string out = drive + "\\";
    for (size_t k = 0; k < parts.size(); ++k) out += (k ? "\\" : "") + parts[k];
    return out;
}

// Windows command-line splitting (CommandLineToArgvW / CRT rules for quotes and backslashes).
std::vector<std::string> SplitCommandLine(const std::string& cl) {
    std::vector<std::string> out;
    size_t i = 0;
    // argv[0]: quoted or up to the first blank, no backslash processing.
    while (i < cl.size() && (cl[i] == ' ' || cl[i] == '\t')) ++i;
    std::string a0;
    if (i < cl.size() && cl[i] == '"') {
        ++i;
        while (i < cl.size() && cl[i] != '"') a0.push_back(cl[i++]);
        if (i < cl.size()) ++i;
    } else {
        while (i < cl.size() && cl[i] != ' ' && cl[i] != '\t') a0.push_back(cl[i++]);
    }
    out.push_back(a0);
    for (;;) {
        while (i < cl.size() && (cl[i] == ' ' || cl[i] == '\t')) ++i;
        if (i >= cl.size()) break;
        std::string arg;
        bool in_quotes = false;
        while (i < cl.size()) {
            if (!in_quotes && (cl[i] == ' ' || cl[i] == '\t')) break;
            size_t bs = 0;
            while (i < cl.size() && cl[i] == '\\') { ++bs; ++i; }
            if (i < cl.size() && cl[i] == '"') {
                arg.append(bs / 2, '\\');
                if (bs % 2) { arg.push_back('"'); ++i; continue; }
                if (in_quotes && i + 1 < cl.size() && cl[i + 1] == '"') { arg.push_back('"'); i += 2; continue; }
                in_quotes = !in_quotes;
                ++i;
                continue;
            }
            arg.append(bs, '\\');
            if (i < cl.size() && (in_quotes || (cl[i] != ' ' && cl[i] != '\t'))) arg.push_back(cl[i++]);
        }
        out.push_back(arg);
    }
    return out;
}

// _control87 view of MXCSR (x64: the x87 precision field always reads _PC_53).
uint32_t ControlWordFromMxcsr(uint32_t mx) {
    uint32_t cw = 0x10000; // _PC_53
    if (mx & (1u << 7)) cw |= 0x10;     // _EM_INVALID
    if (mx & (1u << 8)) cw |= 0x80000;  // _EM_DENORMAL
    if (mx & (1u << 9)) cw |= 0x08;     // _EM_ZERODIVIDE
    if (mx & (1u << 10)) cw |= 0x04;    // _EM_OVERFLOW
    if (mx & (1u << 11)) cw |= 0x02;    // _EM_UNDERFLOW
    if (mx & (1u << 12)) cw |= 0x01;    // _EM_INEXACT
    static const uint32_t kRc[4] = {0x000, 0x100, 0x200, 0x300}; // near, down, up, chop
    cw |= kRc[(mx >> 13) & 3];
    if (mx & (1u << 15)) cw |= 0x01000000; // _DN_FLUSH
    return cw;
}

uint32_t MxcsrFromControlWord(uint32_t mx, uint32_t cw) {
    mx &= ~0xFF80u;
    if (cw & 0x10) mx |= 1u << 7;
    if (cw & 0x80000) mx |= 1u << 8;
    if (cw & 0x08) mx |= 1u << 9;
    if (cw & 0x04) mx |= 1u << 10;
    if (cw & 0x02) mx |= 1u << 11;
    if (cw & 0x01) mx |= 1u << 12;
    mx |= ((cw >> 8) & 3) << 13;
    if (cw & 0x01000000) mx |= 1u << 15;
    return mx;
}

} // namespace

void RegisterX64CrtAndKernelBaseShims(X64HybridExecutor& ex, const X64CrtShimConfig& config) {
    auto st = std::make_shared<State>();
    st->cfg = config;
    ex.SetMainModulePath(config.module_path);
    st->command_line = config.command_line.empty() ? "\"" + config.module_path + "\"" : config.command_line;
    // Steam starts the game with the working directory set to the install folder.
    st->current_dir = config.current_directory;
    if (st->current_dir.empty()) {
        const size_t slash = config.module_path.find_last_of('\\');
        st->current_dir = slash == std::string::npos ? "C:\\" : config.module_path.substr(0, slash);
        if (st->current_dir.size() == 2) st->current_dir += '\\';
    }
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };

    // Lazily materialized guest strings / ints.
    auto cmdline_a = [st](X64HybridExecutor& e) {
        if (!st->cmdline_a) st->cmdline_a = AllocString(e, st->command_line);
        return st->cmdline_a;
    };
    auto cmdline_w = [st](X64HybridExecutor& e) {
        if (!st->cmdline_w) st->cmdline_w = AllocWString(e, Widen(st->command_line));
        return st->cmdline_w;
    };
    auto errno_va = [st](X64HybridExecutor& e) {
        if (!st->errno_va) st->errno_va = AllocInt(e, 0);
        return st->errno_va;
    };

    // =========================================================================================
    // UCRT: startup (api-ms-win-crt-runtime-l1-1-0)

    // _initterm_e(first, last): calls each non-null int(*)(void); stops at the first non-zero.
    X64CrtShimStats* stats = config.stats;
    // _initterm_e(first, last): calls each non-null int(*)(void); stops at the first non-zero.
    reg("_initterm_e", [stats](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t first = e.Arg(0), last = e.Arg(1);
        if (stats) {
            for (uint64_t p = first; p < last; p += 8) {
                uint64_t fn = 0;
                if (e.ReadU64(p, fn) && fn) ++stats->initterm_e_total;
            }
        }
        for (uint64_t p = first; p < last; p += 8) {
            uint64_t fn = 0;
            if (!e.ReadU64(p, fn)) return false;
            if (fn == 0) continue;
            if (stats) stats->current_initializer = fn;
            const uint64_t r = e.CallGuest(fn, {}) & 0xFFFFFFFFull;
            if (e.GuestCallFailed()) return false;
            if (stats) ++stats->initterm_e_done;
            if (r != 0) { Ret(cpu, r); return true; }
        }
        Ret(cpu, 0);
        return true;
    });
    // _initterm(first, last): calls each non-null void(*)(void).
    reg("_initterm", [stats](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t first = e.Arg(0), last = e.Arg(1);
        if (stats) {
            for (uint64_t p = first; p < last; p += 8) {
                uint64_t fn = 0;
                if (e.ReadU64(p, fn) && fn) ++stats->initterm_total;
            }
        }
        for (uint64_t p = first; p < last; p += 8) {
            uint64_t fn = 0;
            if (!e.ReadU64(p, fn)) return false;
            if (fn == 0) continue;
            if (stats) stats->current_initializer = fn;
            e.CallGuest(fn, {});
            if (e.GuestCallFailed()) return false;
            if (stats) ++stats->initterm_done;
        }
        return true;
    });
    // _onexit_table_t { _PVFV* _first; _PVFV* _last; _PVFV* _end; }
    reg("_initialize_onexit_table", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t t = e.Arg(0);
        if (t == 0) { Ret(cpu, static_cast<uint32_t>(-1)); return true; }
        uint64_t first = 0;
        e.ReadU64(t, first);
        if (first == 0) { // already initialized tables are left alone
            e.WriteU64(t, 0); e.WriteU64(t + 8, 0); e.WriteU64(t + 16, 0);
        }
        Ret(cpu, 0);
        return true;
    });
    reg("_register_onexit_function", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t t = e.Arg(0), fn = e.Arg(1);
        uint64_t first = 0, last = 0, end = 0;
        if (t == 0 || !e.ReadU64(t, first) || !e.ReadU64(t + 8, last) || !e.ReadU64(t + 16, end)) {
            Ret(cpu, static_cast<uint32_t>(-1));
            return true;
        }
        if (last == end) { // grow: double (UCRT starts at 32 entries)
            const uint64_t count = first ? (end - first) / 8 : 0;
            const uint64_t ncount = count ? count * 2 : 32;
            const uint64_t nf = e.HeapReAlloc(first, ncount * 8, true);
            if (!nf) { Ret(cpu, static_cast<uint32_t>(-1)); return true; }
            last = nf + (last - first);
            first = nf;
            end = nf + ncount * 8;
        }
        e.WriteU64(last, fn);
        last += 8;
        e.WriteU64(t, first); e.WriteU64(t + 8, last); e.WriteU64(t + 16, end);
        Ret(cpu, 0);
        return true;
    });
    reg("_execute_onexit_table", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t t = e.Arg(0);
        uint64_t first = 0, last = 0;
        e.ReadU64(t, first);
        e.ReadU64(t + 8, last);
        e.WriteU64(t, 0); e.WriteU64(t + 8, 0); e.WriteU64(t + 16, 0);
        for (uint64_t p = last; p > first;) {
            p -= 8;
            uint64_t fn = 0;
            e.ReadU64(p, fn);
            if (fn) e.CallGuest(fn, {});
            if (e.GuestCallFailed()) return false;
        }
        e.HeapFree(first);
        Ret(cpu, 0);
        return true;
    });
    reg("_crt_atexit", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        st->atexit_fns.push_back(e.Arg(0));
        Ret(cpu, 0);
        return true;
    });
    reg("_crt_at_quick_exit", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        st->at_quick_exit_fns.push_back(e.Arg(0));
        Ret(cpu, 0);
        return true;
    });
    reg("_register_thread_local_exe_atexit_callback", [st](X64CpuState&, X64HybridExecutor& e) {
        st->tls_exe_atexit_callback = e.Arg(0);
        return true;
    });
    // _configure_narrow_argv(_crt_argv_mode): builds __argc / __argv from the command line.
    reg("_configure_narrow_argv", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t mode = e.Arg(0) & 0xFFFFFFFFull; // 0 none, 1 unexpanded, 2 expanded
        if (mode == 0) { Ret(cpu, 0); return true; }
        if (mode > 2) { e.WriteU32(st->errno_va ? st->errno_va : (st->errno_va = AllocInt(e, 0)), 22); Ret(cpu, 22); return true; }
        std::vector<std::string> args = SplitCommandLine(st->command_line);
        if (!args.empty()) args[0] = st->cfg.module_path; // argv[0] comes from GetModuleFileNameA
        const uint64_t argv = e.HeapAlloc(8 * (args.size() + 1), true);
        for (size_t i = 0; i < args.size(); ++i) e.WriteU64(argv + 8 * i, AllocString(e, args[i]));
        st->argv_va = argv;
        if (!st->argc_va) st->argc_va = AllocInt(e, 0);
        e.WriteU32(st->argc_va, static_cast<uint32_t>(args.size()));
        Ret(cpu, 0);
        return true;
    });
    reg("_initialize_narrow_environment", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->environ_va) {
            const uint64_t env = e.HeapAlloc(8 * (st->cfg.environment.size() + 1), true);
            for (size_t i = 0; i < st->cfg.environment.size(); ++i) e.WriteU64(env + 8 * i, AllocString(e, st->cfg.environment[i]));
            st->environ_va = env;
        }
        Ret(cpu, 0);
        return true;
    });
    reg("__p___argc", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->argc_va) st->argc_va = AllocInt(e, 0);
        Ret(cpu, st->argc_va);
        return true;
    });
    reg("__p___argv", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        static_assert(sizeof(uint64_t) == 8, "");
        // Returns char*** : a cell holding the argv pointer.
        uint64_t cell = e.HeapAlloc(8, true);
        e.WriteU64(cell, st->argv_va);
        Ret(cpu, cell);
        return true;
    });
    // _get_narrow_winmain_command_line: the command line past the program name and blanks.
    reg("_get_narrow_winmain_command_line", [st, cmdline_a](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t base = cmdline_a(e);
        const std::string& cl = st->command_line;
        size_t i = 0;
        bool in_quotes = false;
        while (i < cl.size()) {
            if (cl[i] == '"') in_quotes = !in_quotes;
            else if (!in_quotes && (cl[i] == ' ' || cl[i] == '\t')) break;
            ++i;
        }
        while (i < cl.size() && (cl[i] == ' ' || cl[i] == '\t')) ++i;
        Ret(cpu, base + i);
        return true;
    });
    reg("_set_app_type", [st](X64CpuState&, X64HybridExecutor& e) {
        st->app_type = static_cast<int>(e.Arg(0));
        return true;
    });
    reg("_set_fmode", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int m = static_cast<int>(e.Arg(0));
        if (m != 0x4000 && m != 0x8000 && m != 0x40000) { Ret(cpu, 22); return true; } // _O_TEXT/_O_BINARY/_O_WTEXT
        st->fmode = m;
        if (st->fmode_va) e.WriteU32(st->fmode_va, static_cast<uint32_t>(m));
        Ret(cpu, 0);
        return true;
    });
    reg("__p__fmode", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->fmode_va) st->fmode_va = AllocInt(e, static_cast<uint32_t>(st->fmode));
        Ret(cpu, st->fmode_va);
        return true;
    });
    reg("__p__commode", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->commode_va) st->commode_va = AllocInt(e, 0);
        Ret(cpu, st->commode_va);
        return true;
    });
    reg("_configthreadlocale", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int v = static_cast<int>(e.Arg(0));
        const int prev = st->thread_locale == 1 ? 1 : 2; // _ENABLE_PER_THREAD_LOCALE / _DISABLE_
        if (v == 1 || v == 2) st->thread_locale = v;
        else if (v != 0 && v != -1) { Ret(cpu, static_cast<uint32_t>(-1)); return true; }
        Ret(cpu, static_cast<uint32_t>(prev));
        return true;
    });
    reg("_set_new_mode", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int prev = st->new_mode;
        st->new_mode = static_cast<int>(e.Arg(0));
        Ret(cpu, static_cast<uint32_t>(prev));
        return true;
    });
    reg("__setusermatherr", [st](X64CpuState&, X64HybridExecutor& e) {
        st->usermatherr = e.Arg(0);
        return true;
    });
    reg("_set_invalid_parameter_handler", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->invalid_parameter_handler);
        st->invalid_parameter_handler = e.Arg(0);
        return true;
    });
    reg("_set_purecall_handler", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->purecall_handler);
        st->purecall_handler = e.Arg(0);
        return true;
    });
    reg("set_terminate", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->terminate_handler);
        st->terminate_handler = e.Arg(0);
        return true;
    });
    reg("_set_new_handler", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->new_handler);
        st->new_handler = e.Arg(0);
        return true;
    });
    reg("_set_abort_behavior", [](X64CpuState& cpu, X64HybridExecutor& e) {
        static uint32_t flags = 1; // _WRITE_ABORT_MSG (release CRT default)
        const uint32_t v = static_cast<uint32_t>(e.Arg(0)), mask = static_cast<uint32_t>(e.Arg(1));
        Ret(cpu, flags);
        flags = (flags & ~mask) | (v & mask);
        return true;
    });
    reg("_control87", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t nv = static_cast<uint32_t>(e.Arg(0)), mask = static_cast<uint32_t>(e.Arg(1)) & ~0x30000u; // no PC on x64
        uint32_t cw = ControlWordFromMxcsr(cpu.mxcsr);
        if (mask) {
            cw = (cw & ~mask) | (nv & mask);
            cpu.mxcsr = MxcsrFromControlWord(cpu.mxcsr, cw);
            cw = ControlWordFromMxcsr(cpu.mxcsr);
        }
        Ret(cpu, cw);
        return true;
    });
    reg("_clearfp", [](X64CpuState& cpu, X64HybridExecutor&) {
        // Status word from the MXCSR sticky flags (_SW_INEXACT 1, UNDERFLOW 2, OVERFLOW 4, ZERODIVIDE 8, INVALID 0x10, DENORMAL 0x80000).
        const uint32_t mx = cpu.mxcsr;
        uint32_t sw = 0;
        if (mx & 0x01) sw |= 0x10;
        if (mx & 0x02) sw |= 0x80000;
        if (mx & 0x04) sw |= 0x08;
        if (mx & 0x08) sw |= 0x04;
        if (mx & 0x10) sw |= 0x02;
        if (mx & 0x20) sw |= 0x01;
        cpu.mxcsr &= ~0x3Fu;
        Ret(cpu, sw);
        return true;
    });
    reg("_errno", [errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, errno_va(e));
        return true;
    });
    reg("_set_errno", [errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
        e.WriteU32(errno_va(e), static_cast<uint32_t>(e.Arg(0)));
        Ret(cpu, 0);
        return true;
    });
    reg("_getpid", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, X64HybridExecutor::kGuestProcessId);
        return true;
    });
    reg("signal", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const int sig = static_cast<int>(e.Arg(0));
        // SIGINT 2, SIGILL 4, SIGFPE 8, SIGSEGV 11, SIGTERM 15, SIGBREAK 21, SIGABRT 22 / 6.
        const bool valid = sig == 2 || sig == 4 || sig == 8 || sig == 11 || sig == 15 || sig == 21 || sig == 22 || sig == 6;
        Ret(cpu, valid ? 0 : static_cast<uint64_t>(-1)); // previous handler: SIG_DFL; SIG_ERR otherwise
        return true;
    });
    auto do_exit = [st](X64HybridExecutor& e, uint64_t code, bool run_atexit) {
        if (run_atexit) {
            while (!st->atexit_fns.empty()) {
                const uint64_t fn = st->atexit_fns.back();
                st->atexit_fns.pop_back();
                e.CallGuest(fn, {});
                if (e.GuestCallFailed()) return false;
            }
        }
        e.RequestExit(code & 0xFFFFFFFFull);
        return true;
    };
    reg("exit", [do_exit](X64CpuState&, X64HybridExecutor& e) { return do_exit(e, e.Arg(0), true); });
    reg("_exit", [do_exit](X64CpuState&, X64HybridExecutor& e) { return do_exit(e, e.Arg(0), false); });
    reg("quick_exit", [do_exit](X64CpuState&, X64HybridExecutor& e) { return do_exit(e, e.Arg(0), false); });
    reg("_cexit", [st](X64CpuState&, X64HybridExecutor& e) { // runs the atexit list, no exit
        while (!st->atexit_fns.empty()) {
            const uint64_t fn = st->atexit_fns.back();
            st->atexit_fns.pop_back();
            e.CallGuest(fn, {});
            if (e.GuestCallFailed()) return false;
        }
        return true;
    });
    reg("_c_exit", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("abort", [](X64CpuState&, X64HybridExecutor& e) { e.RequestExit(3); return true; });
    reg("terminate", [](X64CpuState&, X64HybridExecutor& e) { e.RequestExit(3); return true; });

    // =========================================================================================
    // UCRT heap (api-ms-win-crt-heap-l1-1-0)

    reg("malloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.HeapAlloc(e.Arg(0), false));
        return true;
    });
    reg("calloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(0), sz = e.Arg(1);
        if (sz && n > ~0ull / sz) { Ret(cpu, 0); return true; }
        Ret(cpu, e.HeapAlloc(n * sz, true));
        return true;
    });
    reg("realloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0), sz = e.Arg(1);
        if (p && sz == 0) { e.HeapFree(p); Ret(cpu, 0); return true; }
        Ret(cpu, e.HeapReAlloc(p, sz, false));
        return true;
    });
    reg("free", [](X64CpuState&, X64HybridExecutor& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0));
        return true;
    });
    reg("_msize", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.HeapSize(e.Arg(0)));
        return true;
    });
    // _aligned_malloc: [padding][original block pointer][aligned data], as the UCRT lays it out.
    reg("_aligned_malloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t size = e.Arg(0);
        uint64_t align = e.Arg(1);
        if (align == 0 || (align & (align - 1))) { Ret(cpu, 0); return true; }
        align = std::max<uint64_t>(align, 8);
        const uint64_t raw = e.HeapAlloc(size + align + 8, false);
        if (!raw) { Ret(cpu, 0); return true; }
        const uint64_t aligned = (raw + 8 + align - 1) & ~(align - 1);
        e.WriteU64(aligned - 8, raw);
        Ret(cpu, aligned);
        return true;
    });
    reg("_aligned_free", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        if (!p) return true;
        uint64_t raw = 0;
        return e.ReadU64(p - 8, raw) && e.HeapFree(raw);
    });

    // =========================================================================================
    // VCRUNTIME140 / UCRT string primitives

    reg("memset", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0);
        Ret(cpu, d);
        return GuestFill(e, d, static_cast<uint8_t>(e.Arg(1)), e.Arg(2));
    });
    reg("memcpy", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0);
        Ret(cpu, d);
        return GuestMove(e, d, e.Arg(1), e.Arg(2));
    });
    reg("memmove", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0);
        Ret(cpu, d);
        return GuestMove(e, d, e.Arg(1), e.Arg(2));
    });
    reg("memcmp", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(2);
        std::vector<uint8_t> a(n), b(n);
        if (!e.ReadMem(e.Arg(0), a.data(), n) || !e.ReadMem(e.Arg(1), b.data(), n)) return false;
        const int r = n ? std::memcmp(a.data(), b.data(), n) : 0;
        Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0)));
        return true;
    });
    reg("memchr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0), n = e.Arg(2);
        const uint8_t c = static_cast<uint8_t>(e.Arg(1));
        for (uint64_t i = 0; i < n; ++i) {
            uint8_t b = 0;
            if (!e.ReadMem(p + i, &b, 1)) return false;
            if (b == c) { Ret(cpu, p + i); return true; }
        }
        Ret(cpu, 0);
        return true;
    });
    reg("strlen", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        uint64_t n = 0;
        for (;; ++n) {
            char c = 0;
            if (!e.ReadMem(p + n, &c, 1)) return false;
            if (!c) break;
        }
        Ret(cpu, n);
        return true;
    });
    reg("strnlen", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0), max = e.Arg(1);
        uint64_t n = 0;
        for (; n < max; ++n) {
            char c = 0;
            if (!e.ReadMem(p + n, &c, 1)) return false;
            if (!c) break;
        }
        Ret(cpu, n);
        return true;
    });
    reg("wcslen", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        uint64_t n = 0;
        for (;; ++n) {
            uint16_t c = 0;
            if (!e.ReadMem(p + 2 * n, &c, 2)) return false;
            if (!c) break;
        }
        Ret(cpu, n);
        return true;
    });
    reg("strcmp", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), b = e.ReadCString(e.Arg(1), 1 << 20);
        const int r = std::strcmp(a.c_str(), b.c_str());
        Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0)));
        return true;
    });
    reg("strncmp", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(2);
        const std::string a = e.ReadCString(e.Arg(0), n), b = e.ReadCString(e.Arg(1), n);
        const int r = std::strncmp(a.c_str(), b.c_str(), n);
        Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0)));
        return true;
    });
    reg("strchr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const char c = static_cast<char>(e.Arg(1));
        for (uint64_t i = 0;; ++i) {
            char b = 0;
            if (!e.ReadMem(p + i, &b, 1)) return false;
            if (b == c) { Ret(cpu, p + i); return true; }
            if (!b) break;
        }
        Ret(cpu, 0);
        return true;
    });
    reg("strrchr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const char c = static_cast<char>(e.Arg(1));
        uint64_t found = 0;
        for (uint64_t i = 0;; ++i) {
            char b = 0;
            if (!e.ReadMem(p + i, &b, 1)) return false;
            if (b == c) found = p + i;
            if (!b) break;
        }
        Ret(cpu, found);
        return true;
    });

    // ---- C-locale ctype (ASCII; bytes >= 0x80 classify as nothing, as in the UCRT "C" locale) ----
    struct CType { const char* name; bool (*f)(int); };
    static const CType kCTypes[] = {
        {"isalpha", [](int c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }},
        {"isdigit", [](int c) { return c >= '0' && c <= '9'; }},
        {"isxdigit", [](int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }},
        {"isalnum", [](int c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }},
        {"isspace", [](int c) { return c == ' ' || (c >= 0x09 && c <= 0x0D); }},
        {"isupper", [](int c) { return c >= 'A' && c <= 'Z'; }},
        {"islower", [](int c) { return c >= 'a' && c <= 'z'; }},
        {"iscntrl", [](int c) { return (c >= 0 && c < 0x20) || c == 0x7F; }},
        {"isprint", [](int c) { return c >= 0x20 && c < 0x7F; }},
        {"isgraph", [](int c) { return c > 0x20 && c < 0x7F; }},
        {"ispunct", [](int c) { return c > 0x20 && c < 0x7F && !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')); }},
    };
    for (const CType& ct : kCTypes) {
        auto f = ct.f;
        reg(ct.name, [f](X64CpuState& cpu, X64HybridExecutor& e) {
            const int c = static_cast<int>(static_cast<int32_t>(e.Arg(0)));
            // UCRT masks: _ALPHA 0x103, _DIGIT 4, _SPACE 8, ... callers only test != 0.
            Ret(cpu, (c >= 0 && c < 0x80 && f(c)) ? 1 : 0);
            return true;
        });
        std::string wname = std::string("isw") + (ct.name + 2);
        reg(wname.c_str(), [f](X64CpuState& cpu, X64HybridExecutor& e) {
            const int c = static_cast<int>(e.Arg(0) & 0xFFFF);
            Ret(cpu, (c < 0x80 && f(c)) ? 1 : 0); // non-ASCII: no Unicode tables yet (ASCII-only answer)
            return true;
        });
    }
    reg("iswascii", [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, (e.Arg(0) & 0xFFFF) < 0x80 ? 1 : 0); return true; });
    auto lower_c = [](int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; };
    auto upper_c = [](int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; };
    reg("tolower", [lower_c](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, static_cast<uint32_t>(lower_c(static_cast<int32_t>(e.Arg(0))))); return true; });
    reg("toupper", [upper_c](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, static_cast<uint32_t>(upper_c(static_cast<int32_t>(e.Arg(0))))); return true; });
    reg("towlower", [lower_c](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, static_cast<uint32_t>(lower_c(static_cast<int>(e.Arg(0) & 0xFFFF)))); return true; });
    reg("towupper", [upper_c](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, static_cast<uint32_t>(upper_c(static_cast<int>(e.Arg(0) & 0xFFFF)))); return true; });

    // ---- narrow strings ----
    auto cmp_result = [](X64CpuState& cpu, int r) { Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0))); };
    auto icmp = [lower_c](const std::string& a, const std::string& b, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const int ca = i < a.size() ? lower_c(static_cast<unsigned char>(a[i])) : 0;
            const int cb = i < b.size() ? lower_c(static_cast<unsigned char>(b[i])) : 0;
            if (ca != cb) return ca - cb;
            if (ca == 0) return 0;
        }
        return 0;
    };
    reg("_stricmp", [icmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), b = e.ReadCString(e.Arg(1), 1 << 20);
        cmp_result(cpu, icmp(a, b, std::max(a.size(), b.size()) + 1));
        return true;
    });
    reg("_strnicmp", [icmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(2);
        const std::string a = e.ReadCString(e.Arg(0), n), b = e.ReadCString(e.Arg(1), n);
        cmp_result(cpu, icmp(a, b, n));
        return true;
    });
    reg("_strlwr", [lower_c](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        std::string v = e.ReadCString(p, 1 << 20);
        for (char& c : v) c = static_cast<char>(lower_c(static_cast<unsigned char>(c)));
        e.WriteMem(p, v.data(), v.size());
        Ret(cpu, p);
        return true;
    });
    reg("_strdup", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.Arg(0) ? AllocString(e, e.ReadCString(e.Arg(0), 1 << 20)) : 0);
        return true;
    });
    reg("strstr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string h = e.ReadCString(e.Arg(0), 1 << 20), n = e.ReadCString(e.Arg(1), 1 << 20);
        const size_t at = h.find(n);
        Ret(cpu, at == std::string::npos ? 0 : e.Arg(0) + at);
        return true;
    });
    reg("strspn", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), set = e.ReadCString(e.Arg(1), 4096);
        Ret(cpu, std::strspn(a.c_str(), set.c_str()));
        return true;
    });
    reg("strcspn", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), set = e.ReadCString(e.Arg(1), 4096);
        Ret(cpu, std::strcspn(a.c_str(), set.c_str()));
        return true;
    });
    reg("strpbrk", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), set = e.ReadCString(e.Arg(1), 4096);
        const size_t at = a.find_first_of(set);
        Ret(cpu, at == std::string::npos ? 0 : e.Arg(0) + at);
        return true;
    });
    reg("strncpy", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(2);
        const std::string src = e.ReadCString(e.Arg(1), n);
        std::vector<char> out(n, 0);
        std::memcpy(out.data(), src.data(), std::min<uint64_t>(src.size(), n));
        Ret(cpu, d);
        return e.WriteMem(d, out.data(), n);
    });
    // *_s copies: 0 on success; EINVAL (22) / ERANGE (34) with dst[0] = 0, as the UCRT does
    // (the invalid-parameter handler is not invoked here).
    reg("strcpy_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2);
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        if (!sp) { e.WriteMem(d, "", 1); Ret(cpu, 22); return true; }
        const std::string src = e.ReadCString(sp, 1 << 20);
        if (src.size() + 1 > n) { e.WriteMem(d, "", 1); Ret(cpu, 34); return true; }
        e.WriteMem(d, src.c_str(), src.size() + 1);
        Ret(cpu, 0);
        return true;
    });
    reg("strcat_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2);
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        const std::string cur = e.ReadCString(d, n);
        if (!sp) { e.WriteMem(d, "", 1); Ret(cpu, 22); return true; }
        if (cur.size() >= n) { e.WriteMem(d, "", 1); Ret(cpu, 22); return true; } // unterminated
        const std::string src = e.ReadCString(sp, 1 << 20);
        if (cur.size() + src.size() + 1 > n) { e.WriteMem(d, "", 1); Ret(cpu, 34); return true; }
        e.WriteMem(d + cur.size(), src.c_str(), src.size() + 1);
        Ret(cpu, 0);
        return true;
    });
    reg("strncpy_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2), count = e.Arg(3);
        if (count == 0 && !d && n == 0) { Ret(cpu, 0); return true; }
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        if (count == 0) { e.WriteMem(d, "", 1); Ret(cpu, 0); return true; }
        if (!sp) { e.WriteMem(d, "", 1); Ret(cpu, 22); return true; }
        const bool truncate = count == ~0ull; // _TRUNCATE
        std::string src = e.ReadCString(sp, truncate ? n : std::min<uint64_t>(count, 1 << 20));
        if (src.size() + 1 > n) {
            if (!truncate) { e.WriteMem(d, "", 1); Ret(cpu, 34); return true; }
            src.resize(n - 1);
            e.WriteMem(d, src.c_str(), src.size() + 1);
            Ret(cpu, 80); // STRUNCATE
            return true;
        }
        e.WriteMem(d, src.c_str(), src.size() + 1);
        Ret(cpu, 0);
        return true;
    });

    // ---- wide strings ----
    auto wlower = [](char16_t c) { return (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c; };
    auto wcmp = [wlower](const std::u16string& a, const std::u16string& b, size_t n, bool ci) {
        for (size_t i = 0; i < n; ++i) {
            char16_t ca = i < a.size() ? a[i] : 0, cb = i < b.size() ? b[i] : 0;
            if (ci) { ca = wlower(ca); cb = wlower(cb); }
            if (ca != cb) return static_cast<int>(ca) - static_cast<int>(cb);
            if (ca == 0) return 0;
        }
        return 0;
    };
    reg("wcscmp", [wcmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string a = ReadW(e, e.Arg(0), 1 << 20), b = ReadW(e, e.Arg(1), 1 << 20);
        cmp_result(cpu, wcmp(a, b, std::max(a.size(), b.size()) + 1, false));
        return true;
    });
    reg("wcsncmp", [wcmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(2);
        cmp_result(cpu, wcmp(ReadW(e, e.Arg(0), n), ReadW(e, e.Arg(1), n), n, false));
        return true;
    });
    reg("_wcsicmp", [wcmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string a = ReadW(e, e.Arg(0), 1 << 20), b = ReadW(e, e.Arg(1), 1 << 20);
        cmp_result(cpu, wcmp(a, b, std::max(a.size(), b.size()) + 1, true));
        return true;
    });
    reg("_wcsnicmp", [wcmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t n = e.Arg(2);
        cmp_result(cpu, wcmp(ReadW(e, e.Arg(0), n), ReadW(e, e.Arg(1), n), n, true));
        return true;
    });
    reg("wcsnlen", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, ReadW(e, e.Arg(0), e.Arg(1)).size());
        return true;
    });
    reg("wcschr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const char16_t c = static_cast<char16_t>(e.Arg(1));
        const std::u16string w = ReadW(e, p, 1 << 20);
        if (c == 0) { Ret(cpu, p + 2 * w.size()); return true; }
        const size_t at = w.find(c);
        Ret(cpu, at == std::u16string::npos ? 0 : p + 2 * at);
        return true;
    });
    reg("wcsrchr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const char16_t c = static_cast<char16_t>(e.Arg(1));
        const std::u16string w = ReadW(e, p, 1 << 20);
        if (c == 0) { Ret(cpu, p + 2 * w.size()); return true; }
        const size_t at = w.rfind(c);
        Ret(cpu, at == std::u16string::npos ? 0 : p + 2 * at);
        return true;
    });
    reg("wcsstr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string h = ReadW(e, e.Arg(0), 1 << 20), n = ReadW(e, e.Arg(1), 1 << 20);
        const size_t at = h.find(n);
        Ret(cpu, at == std::u16string::npos ? 0 : e.Arg(0) + 2 * at);
        return true;
    });
    reg("_wcsdup", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.Arg(0) ? AllocWString(e, ReadW(e, e.Arg(0), 1 << 20)) : 0);
        return true;
    });
    reg("wcscpy_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2);
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        const uint16_t z = 0;
        if (!sp) { e.WriteMem(d, &z, 2); Ret(cpu, 22); return true; }
        std::u16string src = ReadW(e, sp, 1 << 20);
        if (src.size() + 1 > n) { e.WriteMem(d, &z, 2); Ret(cpu, 34); return true; }
        src.push_back(0);
        e.WriteMem(d, src.data(), 2 * src.size());
        Ret(cpu, 0);
        return true;
    });
    reg("wcscat_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2);
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        const uint16_t z = 0;
        const std::u16string cur = ReadW(e, d, n);
        if (!sp || cur.size() >= n) { e.WriteMem(d, &z, 2); Ret(cpu, 22); return true; }
        std::u16string src = ReadW(e, sp, 1 << 20);
        if (cur.size() + src.size() + 1 > n) { e.WriteMem(d, &z, 2); Ret(cpu, 34); return true; }
        src.push_back(0);
        e.WriteMem(d + 2 * cur.size(), src.data(), 2 * src.size());
        Ret(cpu, 0);
        return true;
    });
    reg("wcsncpy_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2), count = e.Arg(3);
        const uint16_t z = 0;
        if (count == 0 && !d && n == 0) { Ret(cpu, 0); return true; }
        if (!d || n == 0) { Ret(cpu, 22); return true; }
        if (count == 0) { e.WriteMem(d, &z, 2); Ret(cpu, 0); return true; }
        if (!sp) { e.WriteMem(d, &z, 2); Ret(cpu, 22); return true; }
        const bool truncate = count == ~0ull;
        std::u16string src = ReadW(e, sp, truncate ? n : std::min<uint64_t>(count, 1 << 20));
        uint32_t rc = 0;
        if (src.size() + 1 > n) {
            if (!truncate) { e.WriteMem(d, &z, 2); Ret(cpu, 34); return true; }
            src.resize(n - 1);
            rc = 80;
        }
        src.push_back(0);
        e.WriteMem(d, src.data(), 2 * src.size());
        Ret(cpu, rc);
        return true;
    });
    reg("wmemcpy_s", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t d = e.Arg(0), n = e.Arg(1), sp = e.Arg(2), count = e.Arg(3);
        if (count == 0) { Ret(cpu, 0); return true; }
        if (!d) { Ret(cpu, 22); return true; }
        if (!sp || n < count) { GuestFill(e, d, 0, 2 * n); Ret(cpu, sp ? 34 : 22); return true; }
        Ret(cpu, 0);
        return GuestMove(e, d, sp, 2 * count);
    });

    // ---- numeric conversions (C locale), errno mirrored on overflow ----
    reg("atoi", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, static_cast<uint32_t>(static_cast<int32_t>(std::strtol(e.ReadCString(e.Arg(0), 4096).c_str(), nullptr, 10))));
        return true;
    });
    reg("atol", [](X64CpuState& cpu, X64HybridExecutor& e) {
        // Windows long is 32-bit: clamp like strtol does for LONG.
        long long v = std::strtoll(e.ReadCString(e.Arg(0), 4096).c_str(), nullptr, 10);
        v = std::max<long long>(INT32_MIN, std::min<long long>(INT32_MAX, v));
        Ret(cpu, static_cast<uint32_t>(static_cast<int32_t>(v)));
        return true;
    });
    auto ll_conv = [errno_va](X64CpuState& cpu, X64HybridExecutor& e, bool is_unsigned, int bits) {
        const uint64_t sp = e.Arg(0), endp = e.Arg(1);
        const int base = static_cast<int>(static_cast<int32_t>(e.Arg(2)));
        const std::string src = e.ReadCString(sp, 4096);
        char* end = nullptr;
        errno = 0;
        uint64_t v = 0;
        bool range = false;
        if (is_unsigned) {
            unsigned long long u = std::strtoull(src.c_str(), &end, base);
            range = errno == ERANGE;
            if (bits == 32) {
                // ULONG: values that do not fit (before negation) -> ULONG_MAX + ERANGE.
                const char* q = src.c_str();
                while (*q == ' ' || (*q >= 9 && *q <= 13)) ++q;
                const bool neg = *q == '-';
                const unsigned long long mag = neg ? (0ull - u) : u;
                if (range || mag > 0xFFFFFFFFull) { u = 0xFFFFFFFFull; range = true; }
                v = u & 0xFFFFFFFFull;
            } else {
                v = u;
            }
        } else {
            long long sv = std::strtoll(src.c_str(), &end, base);
            range = errno == ERANGE;
            if (bits == 32 && (sv > INT32_MAX || sv < INT32_MIN)) { sv = sv > 0 ? INT32_MAX : INT32_MIN; range = true; }
            v = bits == 32 ? static_cast<uint32_t>(static_cast<int32_t>(sv)) : static_cast<uint64_t>(sv);
        }
        if (range) e.WriteU32(errno_va(e), 34);
        if (endp) e.WriteU64(endp, sp + static_cast<uint64_t>(end - src.c_str()));
        Ret(cpu, v);
        return true;
    };
    reg("strtol", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, false, 32); });
    reg("strtoul", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, true, 32); });
    reg("strtoll", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, false, 64); });
    reg("strtoull", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, true, 64); });
    reg("_strtoi64", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, false, 64); });
    reg("_strtoui64", [ll_conv](X64CpuState& cpu, X64HybridExecutor& e) { return ll_conv(cpu, e, true, 64); });
    reg("atoll", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, static_cast<uint64_t>(std::strtoll(e.ReadCString(e.Arg(0), 4096).c_str(), nullptr, 10)));
        return true;
    });
    reg("_atoi64", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, static_cast<uint64_t>(std::strtoll(e.ReadCString(e.Arg(0), 4096).c_str(), nullptr, 10)));
        return true;
    });
    reg("_wtoi", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, static_cast<uint32_t>(static_cast<int32_t>(std::strtol(Narrow(ReadW(e, e.Arg(0), 4096)).c_str(), nullptr, 10))));
        return true;
    });
    // Doubles return in XMM0.
    auto ret_double = [](X64CpuState& cpu, double d) {
        std::memcpy(cpu.ymm[0], &d, 8);
        std::memset(cpu.ymm[0] + 8, 0, 8);
    };
    reg("atof", [ret_double](X64CpuState& cpu, X64HybridExecutor& e) {
        ret_double(cpu, std::strtod(e.ReadCString(e.Arg(0), 4096).c_str(), nullptr));
        return true;
    });
    reg("strtod", [ret_double, errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t sp = e.Arg(0), endp = e.Arg(1);
        const std::string src = e.ReadCString(sp, 4096);
        char* end = nullptr;
        errno = 0;
        const double d = std::strtod(src.c_str(), &end);
        if (errno == ERANGE) e.WriteU32(errno_va(e), 34);
        if (endp) e.WriteU64(endp, sp + static_cast<uint64_t>(end - src.c_str()));
        ret_double(cpu, d);
        return true;
    });

    // =========================================================================================
    // MSVCP140: the flat C helpers of the C++ runtime (no copy of msvcp140.dll ships with the game)

    reg("_Query_perf_frequency", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 10000000ull); // same 10 MHz as QueryPerformanceFrequency
        return true;
    });
    reg("_Query_perf_counter", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, VirtualMicros(*st, e) * 10);
        return true;
    });
    reg("_Thrd_id", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, X64HybridExecutor::kGuestThreadId);
        return true;
    });

    // =========================================================================================
    // kernel32 / api-ms-win-core: errors, process, startup

    reg("GetLastError", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, ReadU32(e, X64HybridExecutor::kTebVa + kTebLastError));
        return true;
    });
    reg("SetLastError", [](X64CpuState&, X64HybridExecutor& e) {
        SetLastError(e, static_cast<uint32_t>(e.Arg(0)));
        return true;
    });
    reg("SetErrorMode", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->error_mode);
        st->error_mode = static_cast<uint32_t>(e.Arg(0));
        return true;
    });
    reg("SetUnhandledExceptionFilter", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, st->unhandled_exception_filter);
        st->unhandled_exception_filter = e.Arg(0);
        return true;
    });
    reg("IsDebuggerPresent", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 0);
        return true;
    });
    reg("IsProcessorFeaturePresent", [](X64CpuState& cpu, X64HybridExecutor& e) {
        // Matches the CPUID the interpreter reports (SSE..SSE4.2, POPCNT, CX16, AVX; no AVX2).
        switch (static_cast<uint32_t>(e.Arg(0))) {
            case 3:  // PF_MMX_INSTRUCTIONS_AVAILABLE
            case 6:  // PF_XMMI_INSTRUCTIONS_AVAILABLE
            case 8:  // PF_RDTSC_INSTRUCTION_AVAILABLE
            case 10: // PF_XMMI64_INSTRUCTIONS_AVAILABLE
            case 12: // PF_NX_ENABLED
            case 13: // PF_SSE3_INSTRUCTIONS_AVAILABLE
            case 14: // PF_COMPARE_EXCHANGE128
            case 17: // PF_XSAVE_ENABLED
            case 23: // PF_FASTFAIL_AVAILABLE
            case 36: // PF_SSSE3_INSTRUCTIONS_AVAILABLE
            case 37: // PF_SSE4_1_INSTRUCTIONS_AVAILABLE
            case 38: // PF_SSE4_2_INSTRUCTIONS_AVAILABLE
            case 39: // PF_AVX_INSTRUCTIONS_AVAILABLE
                Ret(cpu, 1);
                break;
            default:
                Ret(cpu, 0);
                break;
        }
        return true;
    });
    reg("GetCurrentProcess", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, kCurrentProcessPseudo);
        return true;
    });
    reg("GetCurrentThread", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, kCurrentThreadPseudo);
        return true;
    });
    reg("GetCurrentProcessId", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, X64HybridExecutor::kGuestProcessId);
        return true;
    });
    reg("GetCurrentThreadId", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, X64HybridExecutor::kGuestThreadId);
        return true;
    });
    // STARTUPINFOW (x64: 104 bytes): cb only, as for a process started without STARTF_* flags.
    reg("GetStartupInfoW", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        return GuestFill(e, p, 0, 104) && e.WriteU32(p, 104);
    });
    reg("GetCommandLineA", [cmdline_a](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, cmdline_a(e));
        return true;
    });
    reg("GetCommandLineW", [cmdline_w](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, cmdline_w(e));
        return true;
    });
    reg("ExitProcess", [](X64CpuState&, X64HybridExecutor& e) {
        e.RequestExit(e.Arg(0) & 0xFFFFFFFFull);
        return true;
    });
    reg("TerminateProcess", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(0) != kCurrentProcessPseudo) { Ret(cpu, 0); SetLastError(e, kErrorInvalidHandle); return true; }
        e.RequestExit(e.Arg(1) & 0xFFFFFFFFull);
        return true;
    });
    reg("OutputDebugStringA", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("OutputDebugStringW", [](X64CpuState&, X64HybridExecutor&) { return true; });

    // ---- time ----
    reg("GetSystemTimeAsFileTime", [st](X64CpuState&, X64HybridExecutor& e) {
        return e.WriteU64(e.Arg(0), kFileTimeOrigin + VirtualMicros(*st, e) * 10);
    });
    reg("QueryPerformanceCounter", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 1);
        return e.WriteU64(e.Arg(0), VirtualMicros(*st, e) * 10); // 10 MHz
    });
    reg("QueryPerformanceFrequency", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 1);
        return e.WriteU64(e.Arg(0), 10000000ull);
    });
    reg("GetTickCount", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, (VirtualMicros(*st, e) / 1000) & 0xFFFFFFFFull);
        return true;
    });
    reg("GetTickCount64", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, VirtualMicros(*st, e) / 1000);
        return true;
    });

    // ---- system info ----
    // SYSTEM_INFO (x64, 48 bytes). CPU identity matches the interpreter's CPUID (family 6,
    // model 0x3C, stepping 3); the processor count is the host's logical CPU count.
    auto system_info = [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        if (n > 64) n = 64;
        uint8_t b[48]{};
        const uint16_t arch = 9;           // PROCESSOR_ARCHITECTURE_AMD64
        const uint32_t page = 0x1000;
        const uint64_t min_app = 0x10000, max_app = 0x00007FFFFFFEFFFFull;
        const uint64_t mask = n == 64 ? ~0ull : ((1ull << n) - 1);
        const uint32_t count = static_cast<uint32_t>(n), type = 8664, gran = 0x10000; // PROCESSOR_AMD_X8664
        const uint16_t level = 6, revision = 0x3C03;
        std::memcpy(b + 0, &arch, 2);
        std::memcpy(b + 4, &page, 4);
        std::memcpy(b + 8, &min_app, 8);
        std::memcpy(b + 16, &max_app, 8);
        std::memcpy(b + 24, &mask, 8);
        std::memcpy(b + 32, &count, 4);
        std::memcpy(b + 36, &type, 4);
        std::memcpy(b + 40, &gran, 4);
        std::memcpy(b + 44, &level, 2);
        std::memcpy(b + 46, &revision, 2);
        return e.WriteMem(p, b, sizeof(b));
    };
    reg("GetSystemInfo", system_info);
    reg("GetNativeSystemInfo", system_info);

    // ---- heap (kernel32) ----
    reg("GetProcessHeap", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, kProcessHeapHandle);
        return true;
    });
    // Every heap handle shares the executor's allocator (blocks are tracked by address).
    reg("HeapCreate", [st](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, st->next_heap_handle);
        st->next_heap_handle += 0x10000;
        return true;
    });
    reg("HeapDestroy", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 1);
        return true;
    });
    // ntdll heap entry points (kernel32 Heap* forward to them); listed in ntdll's export table so
    // code that resolves them by walking PEB->Ldr finds them.
    for (const char* fn : {"RtlAllocateHeap", "RtlFreeHeap", "RtlReAllocateHeap", "RtlSizeHeap", "RtlCreateHeap", "RtlDestroyHeap"}) {
        ex.AddLoaderExport("ntdll.dll", fn);
    }
    reg("RtlCreateHeap", [st](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, st->next_heap_handle);
        st->next_heap_handle += 0x10000;
        return true;
    });
    reg("RtlDestroyHeap", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 0); // NULL = success
        return true;
    });
    reg("RtlAllocateHeap", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.HeapAlloc(e.Arg(2), (e.Arg(1) & 0x8) != 0));
        return true;
    });
    reg("RtlFreeHeap", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(2);
        Ret(cpu, (p == 0 || e.HeapFree(p)) ? 1 : 0); // BOOLEAN
        return true;
    });
    reg("RtlReAllocateHeap", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t flags = e.Arg(1), p = e.Arg(2), sz = e.Arg(3);
        if (p == 0 || ((flags & 0x10) && sz > e.HeapSize(p))) { Ret(cpu, 0); return true; }
        Ret(cpu, e.HeapReAlloc(p, sz, (flags & 0x8) != 0));
        return true;
    });
    reg("RtlSizeHeap", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.HeapSize(e.Arg(2)));
        return true;
    });
    reg("HeapAlloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t r = e.HeapAlloc(e.Arg(2), (e.Arg(1) & 0x8) != 0); // HEAP_ZERO_MEMORY
        if (!r) SetLastError(e, kErrorNotEnoughMemory);
        Ret(cpu, r);
        return true;
    });
    reg("HeapReAlloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t flags = e.Arg(1), p = e.Arg(2), sz = e.Arg(3);
        if (p == 0) { Ret(cpu, 0); return true; }
        if ((flags & 0x10) && sz > e.HeapSize(p)) { Ret(cpu, 0); return true; } // HEAP_REALLOC_IN_PLACE_ONLY
        Ret(cpu, e.HeapReAlloc(p, sz, (flags & 0x8) != 0));
        return true;
    });
    reg("HeapFree", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(2);
        Ret(cpu, (p == 0 || e.HeapFree(p)) ? 1 : 0);
        return true;
    });
    reg("HeapSize", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.HeapSize(e.Arg(2)));
        return true;
    });
    reg("HeapValidate", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(2);
        Ret(cpu, (p == 0 || e.HeapSize(p) != ~0ull) ? 1 : 0);
        return true;
    });
    reg("HeapCompact", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 0x10000);
        return true;
    });
    reg("LocalAlloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(0) & 0x2) { Ret(cpu, 0); SetLastError(e, kErrorInvalidParameter); return true; } // LMEM_MOVEABLE: not modelled
        Ret(cpu, e.HeapAlloc(e.Arg(1), (e.Arg(0) & 0x40) != 0)); // LMEM_ZEROINIT
        return true;
    });
    reg("LocalFree", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        Ret(cpu, (p == 0 || e.HeapFree(p)) ? 0 : p);
        return true;
    });

    // ---- virtual memory ----
    reg("VirtualAlloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t r = e.VirtualAlloc(e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)));
        if (!r) SetLastError(e, e.Arg(0) ? kErrorInvalidAddress : kErrorNotEnoughMemory);
        Ret(cpu, r);
        return true;
    });
    reg("VirtualFree", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const bool ok = e.VirtualFree(e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)));
        if (!ok) SetLastError(e, kErrorInvalidParameter);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    reg("VirtualProtect", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint32_t old = 0;
        const bool ok = e.VirtualProtect(e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)), &old);
        if (ok && e.Arg(3)) e.WriteU32(e.Arg(3), old);
        if (!ok) SetLastError(e, kErrorInvalidAddress);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    reg("VirtualQuery", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t addr = e.Arg(0), out = e.Arg(1), len = e.Arg(2);
        X64HybridExecutor::MemoryInfo mi;
        if (len < 48 || !e.VirtualQuery(addr, mi)) {
            SetLastError(e, len < 48 ? kErrorInsufficientBuffer : kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        uint8_t b[48]{};
        std::memcpy(b + 0, &mi.base, 8);
        std::memcpy(b + 8, &mi.allocation_base, 8);
        std::memcpy(b + 16, &mi.allocation_protect, 4);
        std::memcpy(b + 24, &mi.region_size, 8);
        std::memcpy(b + 32, &mi.state, 4);
        std::memcpy(b + 36, &mi.protect, 4);
        std::memcpy(b + 40, &mi.type, 4);
        if (!e.WriteMem(out, b, sizeof(b))) return false;
        Ret(cpu, 48);
        return true;
    });

    // ---- TLS (TEB inline slots) ----
    reg("TlsAlloc", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        for (int i = 0; i < kTlsSlots; ++i) {
            if (!st->tls_used[i]) {
                st->tls_used[i] = true;
                e.WriteU64(X64HybridExecutor::kTebVa + kTebTlsSlots + 8 * i, 0);
                Ret(cpu, static_cast<uint64_t>(i));
                return true;
            }
        }
        Ret(cpu, 0xFFFFFFFFull); // TLS_OUT_OF_INDEXES
        return true;
    });
    reg("TlsFree", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t i = e.Arg(0) & 0xFFFFFFFFull;
        if (i >= kTlsSlots || !st->tls_used[i]) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        st->tls_used[i] = false;
        Ret(cpu, 1);
        return true;
    });
    reg("TlsGetValue", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t i = e.Arg(0) & 0xFFFFFFFFull;
        if (i >= kTlsSlots) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        uint64_t v = 0;
        e.ReadU64(X64HybridExecutor::kTebVa + kTebTlsSlots + 8 * i, v);
        SetLastError(e, kErrorSuccess);
        Ret(cpu, v);
        return true;
    });
    reg("TlsSetValue", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t i = e.Arg(0) & 0xFFFFFFFFull;
        if (i >= kTlsSlots) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        e.WriteU64(X64HybridExecutor::kTebVa + kTebTlsSlots + 8 * i, e.Arg(1));
        Ret(cpu, 1);
        return true;
    });

    // ---- synchronization (one guest thread: never contends) ----
    // CRITICAL_SECTION x64: DebugInfo(8) LockCount(4) RecursionCount(4) OwningThread(8) LockSemaphore(8) SpinCount(8)
    auto init_cs = [](X64HybridExecutor& e, uint64_t cs, uint64_t spin) {
        GuestFill(e, cs, 0, 40);
        e.WriteU64(cs, ~0ull);         // DebugInfo = -1 (no debug info, Windows 8+)
        e.WriteU32(cs + 8, 0xFFFFFFFFu); // LockCount = -1 (free)
        e.WriteU64(cs + 32, spin & 0x00FFFFFFull);
    };
    reg("InitializeCriticalSection", [init_cs](X64CpuState&, X64HybridExecutor& e) {
        init_cs(e, e.Arg(0), 0);
        return true;
    });
    reg("InitializeCriticalSectionAndSpinCount", [init_cs](X64CpuState& cpu, X64HybridExecutor& e) {
        init_cs(e, e.Arg(0), e.Arg(1));
        Ret(cpu, 1);
        return true;
    });
    reg("InitializeCriticalSectionEx", [init_cs](X64CpuState& cpu, X64HybridExecutor& e) {
        init_cs(e, e.Arg(0), e.Arg(1));
        Ret(cpu, 1);
        return true;
    });
    reg("DeleteCriticalSection", [](X64CpuState&, X64HybridExecutor& e) { return GuestFill(e, e.Arg(0), 0, 40); });
    auto enter_cs = [](X64HybridExecutor& e, uint64_t cs) {
        uint32_t rec = 0, lock = 0;
        uint64_t owner = 0;
        e.ReadU32(cs + 8, lock);
        e.ReadU32(cs + 12, rec);
        e.ReadU64(cs + 16, owner);
        if (owner == X64HybridExecutor::kGuestThreadId) {
            e.WriteU32(cs + 12, rec + 1);
        } else {
            e.WriteU64(cs + 16, X64HybridExecutor::kGuestThreadId);
            e.WriteU32(cs + 12, 1);
        }
        e.WriteU32(cs + 8, lock + 1);
    };
    reg("EnterCriticalSection", [enter_cs](X64CpuState&, X64HybridExecutor& e) {
        enter_cs(e, e.Arg(0));
        return true;
    });
    reg("TryEnterCriticalSection", [enter_cs](X64CpuState& cpu, X64HybridExecutor& e) {
        enter_cs(e, e.Arg(0));
        Ret(cpu, 1);
        return true;
    });
    reg("LeaveCriticalSection", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t cs = e.Arg(0);
        uint32_t rec = 0, lock = 0;
        e.ReadU32(cs + 8, lock);
        e.ReadU32(cs + 12, rec);
        if (rec == 0) return true;
        if (--rec == 0) e.WriteU64(cs + 16, 0);
        e.WriteU32(cs + 12, rec);
        e.WriteU32(cs + 8, lock - 1);
        return true;
    });
    // SRWLOCK: one pointer. Exclusive owner = 1; shared owners counted in steps of 0x10.
    reg("InitializeSRWLock", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 0); });
    reg("AcquireSRWLockExclusive", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 1); });
    reg("ReleaseSRWLockExclusive", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 0); });
    reg("TryAcquireSRWLockExclusive", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t v = 0;
        e.ReadU64(e.Arg(0), v);
        Ret(cpu, v == 0 ? 1 : 0);
        if (v == 0) e.WriteU64(e.Arg(0), 1);
        return true;
    });
    reg("AcquireSRWLockShared", [](X64CpuState&, X64HybridExecutor& e) {
        uint64_t v = 0;
        e.ReadU64(e.Arg(0), v);
        return e.WriteU64(e.Arg(0), v + 0x10);
    });
    reg("ReleaseSRWLockShared", [](X64CpuState&, X64HybridExecutor& e) {
        uint64_t v = 0;
        e.ReadU64(e.Arg(0), v);
        return e.WriteU64(e.Arg(0), v >= 0x10 ? v - 0x10 : 0);
    });
    reg("TryAcquireSRWLockShared", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t v = 0;
        e.ReadU64(e.Arg(0), v);
        const bool ok = (v & 1) == 0;
        if (ok) e.WriteU64(e.Arg(0), v + 0x10);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    reg("InitializeConditionVariable", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 0); });
    reg("WakeAllConditionVariable", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("WakeConditionVariable", [](X64CpuState&, X64HybridExecutor&) { return true; });
    // INIT_ONCE: 0 = not started, 1 = in progress, 2 = done (context stored in the upper bits).
    reg("InitOnceBeginInitialize", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t io = e.Arg(0), flags = e.Arg(1), pending = e.Arg(2), ctx = e.Arg(3);
        uint64_t v = 0;
        e.ReadU64(io, v);
        if ((v & 3) == 2) {
            if (pending) e.WriteU32(pending, 0);
            if (ctx) e.WriteU64(ctx, v & ~3ull);
            Ret(cpu, 1);
            return true;
        }
        if (flags & 2) { // INIT_ONCE_CHECK_ONLY
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        e.WriteU64(io, 1);
        if (pending) e.WriteU32(pending, 1);
        Ret(cpu, 1);
        return true;
    });
    reg("InitOnceComplete", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t io = e.Arg(0), flags = e.Arg(1), ctx = e.Arg(2);
        e.WriteU64(io, (flags & 4) ? 0 : ((ctx & ~3ull) | 2)); // INIT_ONCE_INIT_FAILED resets
        Ret(cpu, 1);
        return true;
    });
    // ---- kernel objects ----
    auto new_handle = [st](std::shared_ptr<State::KObject> obj) {
        const uint64_t h = st->next_handle;
        st->next_handle += 4;
        st->handles[h] = std::move(obj);
        return h;
    };
    // Named objects: opening an existing name returns a new handle to it + ERROR_ALREADY_EXISTS.
    auto find_named = [st](const std::string& name, State::KObject::Kind kind) -> std::shared_ptr<State::KObject> {
        if (name.empty()) return nullptr;
        for (auto& [h, o] : st->handles) {
            if (o->name == name && o->kind == kind) return o;
        }
        return nullptr;
    };
    constexpr uint32_t kErrorAlreadyExists = 183;
    auto create_event = [new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, bool manual, bool initial, const std::string& name) {
        if (auto o = find_named(name, State::KObject::Event)) {
            ++o->refs;
            Ret(cpu, new_handle(o));
            SetLastError(e, kErrorAlreadyExists);
            return true;
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Event;
        o->manual_reset = manual;
        o->signaled = initial;
        o->name = name;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("CreateEventW", [create_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = e.Arg(3) ? Narrow(ReadW(e, e.Arg(3))) : std::string();
        return create_event(cpu, e, e.Arg(1) != 0, e.Arg(2) != 0, name);
    });
    reg("CreateEventA", [create_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = e.Arg(3) ? e.ReadCString(e.Arg(3)) : std::string();
        return create_event(cpu, e, e.Arg(1) != 0, e.Arg(2) != 0, name);
    });
    reg("CreateEventExW", [create_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = e.Arg(1) ? Narrow(ReadW(e, e.Arg(1))) : std::string();
        const uint64_t flags = e.Arg(2); // CREATE_EVENT_MANUAL_RESET 1, CREATE_EVENT_INITIAL_SET 2
        return create_event(cpu, e, (flags & 1) != 0, (flags & 2) != 0, name);
    });
    auto create_mutex = [new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, bool owned, const std::string& name) {
        if (auto o = find_named(name, State::KObject::Mutex)) {
            ++o->refs;
            Ret(cpu, new_handle(o));
            SetLastError(e, kErrorAlreadyExists);
            return true;
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Mutex;
        o->signaled = !owned;
        if (owned) { o->owner = X64HybridExecutor::kGuestThreadId; o->recursion = 1; }
        o->name = name;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("CreateMutexW", [create_mutex](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_mutex(cpu, e, e.Arg(1) != 0, e.Arg(2) ? Narrow(ReadW(e, e.Arg(2))) : std::string());
    });
    reg("CreateMutexA", [create_mutex](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_mutex(cpu, e, e.Arg(1) != 0, e.Arg(2) ? e.ReadCString(e.Arg(2)) : std::string());
    });
    auto create_semaphore = [new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, int64_t initial, int64_t max, const std::string& name) {
        if (max <= 0 || initial < 0 || initial > max) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        if (auto o = find_named(name, State::KObject::Semaphore)) {
            ++o->refs;
            Ret(cpu, new_handle(o));
            SetLastError(e, kErrorAlreadyExists);
            return true;
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Semaphore;
        o->count = initial;
        o->max_count = max;
        o->name = name;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("CreateSemaphoreW", [create_semaphore](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_semaphore(cpu, e, static_cast<int32_t>(e.Arg(1)), static_cast<int32_t>(e.Arg(2)), e.Arg(3) ? Narrow(ReadW(e, e.Arg(3))) : std::string());
    });
    reg("CreateSemaphoreA", [create_semaphore](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_semaphore(cpu, e, static_cast<int32_t>(e.Arg(1)), static_cast<int32_t>(e.Arg(2)), e.Arg(3) ? e.ReadCString(e.Arg(3)) : std::string());
    });
    auto get_obj = [st](uint64_t h) -> std::shared_ptr<State::KObject> {
        auto it = st->handles.find(h);
        return it == st->handles.end() ? nullptr : it->second;
    };
    reg("SetEvent", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = get_obj(e.Arg(0));
        if (!o || o->kind != State::KObject::Event) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        o->signaled = true;
        Ret(cpu, 1);
        return true;
    });
    reg("ResetEvent", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = get_obj(e.Arg(0));
        if (!o || o->kind != State::KObject::Event) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        o->signaled = false;
        Ret(cpu, 1);
        return true;
    });
    reg("ReleaseMutex", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = get_obj(e.Arg(0));
        if (!o || o->kind != State::KObject::Mutex) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (o->owner != X64HybridExecutor::kGuestThreadId) { SetLastError(e, 288); Ret(cpu, 0); return true; } // ERROR_NOT_OWNER
        if (--o->recursion == 0) { o->owner = 0; o->signaled = true; }
        Ret(cpu, 1);
        return true;
    });
    reg("ReleaseSemaphore", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = get_obj(e.Arg(0));
        const int64_t n = static_cast<int32_t>(e.Arg(1));
        if (!o || o->kind != State::KObject::Semaphore) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (n <= 0 || o->count + n > o->max_count) { SetLastError(e, 298); Ret(cpu, 0); return true; } // ERROR_TOO_MANY_POSTS
        if (e.Arg(2)) e.WriteU32(e.Arg(2), static_cast<uint32_t>(o->count));
        o->count += n;
        Ret(cpu, 1);
        return true;
    });
    reg("CloseHandle", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end()) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        --it->second->refs;
        st->handles.erase(it);
        Ret(cpu, 1);
        return true;
    });
    // One guest thread: an unsignaled object can only be signaled by this thread, so a wait that
    // would block forever stops the run (reported as ShimFailed with the handle) instead of hanging.
    auto try_acquire = [](State::KObject& o) {
        switch (o.kind) {
            case State::KObject::Event:
                if (!o.signaled) return false;
                if (!o.manual_reset) o.signaled = false;
                return true;
            case State::KObject::Thread:
                return false; // never runs, never exits
            case State::KObject::Mutex:
                if (o.owner != 0 && o.owner != X64HybridExecutor::kGuestThreadId) return false;
                o.owner = X64HybridExecutor::kGuestThreadId;
                ++o.recursion;
                o.signaled = false;
                return true;
            default:
                if (o.count <= 0) return false;
                --o.count;
                return true;
        }
    };
    auto wait_one = [get_obj, try_acquire](X64CpuState& cpu, X64HybridExecutor& e, uint64_t h, uint32_t timeout) {
        auto o = get_obj(h);
        if (!o) {
            if (h == kCurrentProcessPseudo || h == kCurrentThreadPseudo) { Ret(cpu, 0x102); return true; } // never signaled while running
            SetLastError(e, kErrorInvalidHandle);
            Ret(cpu, 0xFFFFFFFFull); // WAIT_FAILED
            return true;
        }
        if (try_acquire(*o)) { Ret(cpu, 0); return true; } // WAIT_OBJECT_0
        if (timeout != 0xFFFFFFFFu) { Ret(cpu, 0x102); return true; } // WAIT_TIMEOUT
        return false; // INFINITE wait on an object no other thread can signal
    };
    reg("WaitForSingleObject", [wait_one](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_one(cpu, e, e.Arg(0), static_cast<uint32_t>(e.Arg(1)));
    });
    reg("WaitForSingleObjectEx", [wait_one](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_one(cpu, e, e.Arg(0), static_cast<uint32_t>(e.Arg(1)));
    });

    // ---- threads: recorded, never scheduled (single-threaded executor) ----
    auto create_thread = [st, stats, new_handle](X64HybridExecutor& e, uint64_t start, uint64_t param, uint64_t tid_out) {
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Thread;
        const uint64_t h = new_handle(o);
        const uint32_t id = st->next_thread_id;
        st->next_thread_id += 4;
        o->thread_id = id;
        if (tid_out) e.WriteU32(tid_out, id);
        if (stats) stats->threads.push_back({start, param, h, id});
        return h;
    };
    reg("CreateThread", [create_thread](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, create_thread(e, e.Arg(2), e.Arg(3), e.Arg(5)));
        return true;
    });
    reg("_beginthreadex", [create_thread](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(2) == 0) { Ret(cpu, 0); return true; } // EINVAL
        Ret(cpu, create_thread(e, e.Arg(2), e.Arg(3), e.Arg(5)));
        return true;
    });
    reg("ResumeThread", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = get_obj(e.Arg(0));
        Ret(cpu, o && o->kind == State::KObject::Thread ? 1 : 0xFFFFFFFFull); // previous suspend count
        return true;
    });
    reg("SetThreadPriority", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 1); return true; });
    reg("GetThreadPriority", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; }); // THREAD_PRIORITY_NORMAL
    reg("SetThreadDescription", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; }); // S_OK
    reg("SetThreadAffinityMask", [](X64CpuState& cpu, X64HybridExecutor&) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        if (n > 63) n = 63;
        Ret(cpu, (1ull << n) - 1); // previous mask: all processors
        return true;
    });
    reg("SetThreadIdealProcessor", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    reg("GetThreadId", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        if (h == kCurrentThreadPseudo) { Ret(cpu, X64HybridExecutor::kGuestThreadId); return true; }
        auto o = get_obj(h);
        if (!o || o->kind != State::KObject::Thread) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        Ret(cpu, o->thread_id);
        return true;
    });

    // SLIST_HEADER (16 bytes): empty list = all zero.
    reg("InitializeSListHead", [](X64CpuState&, X64HybridExecutor& e) { return GuestFill(e, e.Arg(0), 0, 16); });

    // ---- modules ----
    auto module_path = [st](X64HybridExecutor& e, bool wide) {
        if (wide) {
            if (!st->module_path_w) st->module_path_w = AllocWString(e, Widen(st->cfg.module_path));
            return st->module_path_w;
        }
        if (!st->module_path_a) st->module_path_a = AllocString(e, st->cfg.module_path);
        return st->module_path_a;
    };
    (void)module_path;
    auto get_module = [st](X64HybridExecutor& e, const std::string& name) -> uint64_t {
        const std::string dll = NormalizeDll(name);
        if (dll == NormalizeDll(st->cfg.module_path)) return e.ImageBase();
        if (uint64_t b = e.LoaderModuleBase(dll)) return b;
        if (IsSystemDll(dll)) return e.AddLoaderModule(dll);
        return 0;
    };
    reg("GetModuleHandleW", [get_module](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const uint64_t h = p ? get_module(e, Narrow(ReadW(e, p))) : e.ImageBase();
        if (!h) SetLastError(e, kErrorModNotFound);
        Ret(cpu, h);
        return true;
    });
    reg("GetModuleHandleA", [get_module](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        const uint64_t h = p ? get_module(e, e.ReadCString(p)) : e.ImageBase();
        if (!h) SetLastError(e, kErrorModNotFound);
        Ret(cpu, h);
        return true;
    });
    reg("GetModuleHandleExW", [get_module](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t flags = e.Arg(0), p = e.Arg(1), out = e.Arg(2);
        uint64_t h = 0;
        if (flags & 4) { // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            X64HybridExecutor::MemoryInfo mi;
            if (e.VirtualQuery(p, mi) && mi.type == X64HybridExecutor::kMemImage) h = mi.allocation_base;
        } else {
            h = p ? get_module(e, Narrow(ReadW(e, p))) : e.ImageBase();
        }
        if (out) e.WriteU64(out, h);
        if (!h) SetLastError(e, kErrorModNotFound);
        Ret(cpu, h ? 1 : 0);
        return true;
    });
    auto write_module_name = [st](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t h = e.Arg(0), buf = e.Arg(1), size = e.Arg(2) & 0xFFFFFFFFull;
        std::string name;
        if (h == 0 || h == e.ImageBase()) {
            name = st->cfg.module_path;
        } else {
            const std::string dll = e.LoaderModuleName(h);
            if (dll.empty()) { SetLastError(e, kErrorModNotFound); Ret(cpu, 0); return true; }
            name = "C:\\Windows\\System32\\" + dll;
        }
        // Truncates to size - 1 characters plus NUL and reports ERROR_INSUFFICIENT_BUFFER.
        const uint64_t n = std::min<uint64_t>(name.size(), size ? size - 1 : 0);
        if (size == 0) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
        if (wide) {
            std::u16string w = Widen(name.substr(0, n));
            w.push_back(0);
            e.WriteMem(buf, w.data(), 2 * w.size());
        } else {
            e.WriteMem(buf, name.data(), n);
            e.WriteMem(buf + n, "", 1);
        }
        if (n < name.size()) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, size); }
        else { SetLastError(e, kErrorSuccess); Ret(cpu, n); }
        return true;
    };
    reg("GetModuleFileNameW", [write_module_name](X64CpuState& cpu, X64HybridExecutor& e) { return write_module_name(cpu, e, true); });
    reg("GetModuleFileNameA", [write_module_name](X64CpuState& cpu, X64HybridExecutor& e) { return write_module_name(cpu, e, false); });
    // GetProcAddress on a system / imported DLL hands out a trampoline: a call without a shim
    // stops the run as UnsupportedImport with the real name.
    reg("GetProcAddress", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), name_va = e.Arg(1);
        const std::string dll = e.LoaderModuleName(h);
        if (dll.empty() || h == e.ImageBase()) { SetLastError(e, h == e.ImageBase() ? kErrorProcNotFound : kErrorModNotFound); Ret(cpu, 0); return true; }
        const std::string fn = name_va < 0x10000 ? "#" + std::to_string(name_va) : e.ReadCString(name_va);
        Ret(cpu, e.AddImportTrampoline(dll, fn));
        return true;
    });
    auto load_library = [get_module](X64CpuState& cpu, X64HybridExecutor& e, const std::string& name) {
        const uint64_t h = get_module(e, name);
        if (!h) SetLastError(e, kErrorModNotFound);
        Ret(cpu, h);
        return true;
    };
    reg("LoadLibraryA", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, e.ReadCString(e.Arg(0))); });
    reg("LoadLibraryW", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, Narrow(ReadW(e, e.Arg(0)))); });
    reg("LoadLibraryExA", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, e.ReadCString(e.Arg(0))); });
    reg("LoadLibraryExW", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, Narrow(ReadW(e, e.Arg(0)))); });
    reg("FreeLibrary", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 1);
        return true;
    });

    // ---- AppModel: a Steam install is not a packaged (MSIX) app ----
    for (const char* fn : {"GetCurrentPackagePath", "GetCurrentPackageFullName", "GetCurrentPackageId",
                           "GetCurrentPackageInfo", "GetCurrentPackageFamilyName", "GetCurrentApplicationUserModelId"}) {
        reg(fn, [](X64CpuState& cpu, X64HybridExecutor&) {
            Ret(cpu, 15700); // APPMODEL_ERROR_NO_PACKAGE
            return true;
        });
    }

    // ---- current directory ----
    // GetCurrentDirectory: with a large enough buffer returns the length without the NUL;
    // otherwise the required size including the NUL.
    reg("GetCurrentDirectoryW", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t size = e.Arg(0) & 0xFFFFFFFFull, buf = e.Arg(1);
        std::u16string w = Widen(st->current_dir);
        if (size < w.size() + 1 || buf == 0) { Ret(cpu, w.size() + 1); return true; }
        w.push_back(0);
        e.WriteMem(buf, w.data(), 2 * w.size());
        Ret(cpu, w.size() - 1);
        return true;
    });
    reg("GetCurrentDirectoryA", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t size = e.Arg(0) & 0xFFFFFFFFull, buf = e.Arg(1);
        const std::string& d = st->current_dir;
        if (size < d.size() + 1 || buf == 0) { Ret(cpu, d.size() + 1); return true; }
        e.WriteMem(buf, d.c_str(), d.size() + 1);
        Ret(cpu, d.size());
        return true;
    });

    // ---- files (read-only view through path_map) ----
    auto file_attributes = [st](X64CpuState& cpu, X64HybridExecutor& e, const std::string& win) {
        const std::string host = st->HostPath(win);
        struct stat sb {};
        const bool found = !host.empty() && ::stat(host.c_str(), &sb) == 0;
        if (st->cfg.trace_files) std::fprintf(stderr, "[x64 files] GetFileAttributes \"%s\" -> \"%s\" %s\n", win.c_str(), host.c_str(), found ? "found" : "missing");
        if (!found) {
            // ERROR_PATH_NOT_FOUND when the parent folder is missing too.
            const size_t slash = host.find_last_of('/');
            struct stat pb {};
            const bool parent = !host.empty() && slash != std::string::npos && ::stat(host.substr(0, slash).c_str(), &pb) == 0;
            SetLastError(e, parent ? kErrorFileNotFound : 3);
            Ret(cpu, 0xFFFFFFFFull); // INVALID_FILE_ATTRIBUTES
            return true;
        }
        uint32_t attr = S_ISDIR(sb.st_mode) ? 0x10 : 0x20; // FILE_ATTRIBUTE_DIRECTORY / _ARCHIVE
        if (!(sb.st_mode & S_IWUSR)) attr |= 0x1;            // FILE_ATTRIBUTE_READONLY
        Ret(cpu, attr);
        return true;
    };
    reg("GetFileAttributesW", [file_attributes](X64CpuState& cpu, X64HybridExecutor& e) { return file_attributes(cpu, e, Narrow(ReadW(e, e.Arg(0)))); });
    reg("GetFileAttributesA", [file_attributes](X64CpuState& cpu, X64HybridExecutor& e) { return file_attributes(cpu, e, e.ReadCString(e.Arg(0))); });

    // ---- environment ----
    reg("GetEnvironmentVariableW", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = Lower(Narrow(ReadW(e, e.Arg(0))));
        const uint64_t buf = e.Arg(1), size = e.Arg(2) & 0xFFFFFFFFull;
        for (const std::string& kv : st->cfg.environment) {
            const size_t eq = kv.find('=');
            if (eq == std::string::npos || Lower(kv.substr(0, eq)) != name) continue;
            const std::u16string v = Widen(kv.substr(eq + 1));
            if (size < v.size() + 1) { Ret(cpu, v.size() + 1); return true; }
            std::u16string z = v;
            z.push_back(0);
            e.WriteMem(buf, z.data(), 2 * z.size());
            Ret(cpu, v.size());
            return true;
        }
        SetLastError(e, kErrorEnvvarNotFound);
        Ret(cpu, 0);
        return true;
    });
    (void)kErrorFileNotFound;
}

} // namespace macky
