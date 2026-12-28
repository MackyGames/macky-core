#include "macky/win32_vfs.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_files.hpp"
#include "macky/x64_recomp/x64_exceptions.hpp"
#include "macky/x64_recomp/x64_nt_registry.hpp"
#include "macky/win32_registry.hpp"
#include "macky/x64_recomp/x64_random.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_locale.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_iostream.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_ppl.hpp"
#include "macky/x64_recomp/x64_shims_threadpool.hpp"
#include "macky/x64_recomp/x64_shims_fibers.hpp"
#include "macky/x64_recomp/x64_shims_win32_ops.hpp"
#include "macky/x64_recomp/x64_shims_win32_sysmisc.hpp"
#include "macky/x64_recomp/x64_shims_vcruntime_rtti.hpp"
#include "macky/x64_recomp/x64_shims_monitor_handle.hpp"
#include "macky/x64_recomp/x64_shims_locale.hpp"
#include "macky/x64_recomp/x64_shims_crt_convert.hpp"
#include "macky/x64_recomp/x64_shims_crt_env.hpp"
#include "macky/x64_recomp/x64_shims_crt_errmsg.hpp"
#include "macky/x64_recomp/x64_shims_crt_fs.hpp"
#include "macky/x64_recomp/x64_shims_crt_stdio.hpp"
#include "macky/x64_recomp/x64_shims_bugsplat.hpp"
#include "macky/x64_recomp/x64_shims_steam_api.hpp"
#include "macky/x64_recomp/x64_shims_iphlpapi.hpp"
#include "macky/x64_recomp/x64_shims_bcrypt.hpp"
#include "macky/x64_recomp/x64_shims_crypt32.hpp"
#include "macky/x64_recomp/x64_shims_sspi.hpp"
#include "macky/x64_recomp/x64_shims_winhttp.hpp"
#include "macky/x64_recomp/x64_shims_wininet.hpp"
#include "macky/x64_recomp/x64_shims_ws2_32.hpp"
#include "macky/x64_recomp/x64_shims_sysinfo.hpp"
#include "macky/x64_recomp/x64_shims_gdi32.hpp"
#include "macky/x64_recomp/x64_shims_console.hpp"
#include "macky/x64_recomp/x64_shims_imm32.hpp"
#include "macky/x64_recomp/x64_shims_user32_registry.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_winrt.hpp"
#include "macky/x64_recomp/x64_shims_shell32.hpp"
#include "macky/x64_recomp/x64_shims_osversion.hpp"
#include "macky/x64_recomp/x64_shims_msxml_sax.hpp"
#include "macky/x64_recomp/x64_shims_wic.hpp"
#include "macky/x64_recomp/x64_shims_oleaut32.hpp"
#include "macky/x64_recomp/x64_shims_wasapi.hpp"
#include "macky/x64_recomp/x64_shims_winmm.hpp"
#include "macky/x64_recomp/x64_shims_xinput.hpp"
#include "macky/x64_recomp/x64_shims_version.hpp"
#include "macky/x64_recomp/x64_time.hpp"

#include "macky/x64_recomp/x64_paths.hpp"
#include "macky/x64_recomp/x64_printf.hpp"
#include "x64_guest_locks.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

namespace macky {

namespace {

using R = X64CpuState;

// winerror.h
constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorFileNotFound = 2;
constexpr uint32_t kErrorAccessDenied = 5;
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
constexpr uint64_t kProcessHeapHandle = X64HybridExecutor::kHeapHeaderVa; // mapped _HEAP header (== PEB.ProcessHeap)
constexpr uint64_t kCurrentProcessPseudo = ~0ull;      // (HANDLE)-1
constexpr uint64_t kCurrentThreadPseudo = ~0ull - 1;   // (HANDLE)-2

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct State {
    X64RandomFill random_fill; // byte source of the random family (CoCreateGuid draws from it)
    X64CrtShimConfig cfg;
    std::vector<uint64_t> ctrl_handlers; // SetConsoleCtrlHandler routines, in the order they were added
    bool ctrl_ignore = false;            // SetConsoleCtrlHandler(NULL, TRUE)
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
    // strtok / wcstok continuation pointers, per guest thread (the UCRT keeps them in the thread's _ptd).
    std::mutex tok_mu;
    std::unordered_map<uint32_t, uint64_t> tok_a, tok_w;
    uint64_t invalid_parameter_handler = 0;
    uint64_t signal_handlers[24] = {}; // signal(): SIG_DFL (0) / SIG_IGN (1) / handler, by signal number
    uint64_t purecall_handler = 0;
    uint64_t terminate_handler = 0;
    uint64_t new_handler = 0;
    uint64_t usermatherr = 0;
    uint64_t tls_exe_atexit_callback = 0;
    uint32_t error_mode = 0;
    // atexit lists (process-wide, _crt_atexit / _crt_at_quick_exit).
    std::vector<uint64_t> atexit_fns;
    std::vector<uint64_t> at_quick_exit_fns;
    // TLS.
    bool tls_used[kTlsSlots] = {};
    int heaps_created = 0; // slots of the heap-header region handed out (slot 0 is the process heap)
    // Kernel objects (events, mutexes, semaphores). Handles are multiples of 4 from 0x100.
    // An open host file (read-only: the shims never write to the host). Shared by every handle
    // to the same file object, closed with the last one.
    struct HostFile {
        int fd = -1;
        std::shared_ptr<X64PipeState> pipe; // an end of a CreatePipe
        ~HostFile() { if (fd >= 0) ::close(fd); }
    };
    struct KObject {
        enum Kind { Event, Mutex, Semaphore, Thread, Section, File, Volume, VolumeFind, Process, Token, Directory, PowerRequest, FileFind, ChildProcess } kind = Event;
        bool manual_reset = false;
        bool signaled = false;
        int64_t count = 0, max_count = 0; // semaphore
        uint32_t owner = 0, recursion = 0; // mutex
        bool abandoned = false;            // mutex whose owner thread ended (the next wait gets WAIT_ABANDONED)
        uint32_t thread_id = 0;            // thread (signaled once it ended, with exit_code)
        uint32_t exit_code = 0x103;        // thread: STILL_ACTIVE while it runs
        // Section backed by the paging file: contents live here while no view is mapped.
        std::vector<uint8_t> section_bytes;
        uint32_t section_protect = 0;
        uint64_t section_view = 0;         // base of the mapped view, 0 when unmapped
        uint64_t section_view_size = 0;    // bytes of the section that view shows
        // Section over a file (CreateFileMapping with a file handle): the contents stay in the file, each view reads its
        // range when it is mapped and writes it back when it is unmapped (file_views).
        std::shared_ptr<HostFile> section_file;
        uint64_t section_file_size = 0;
        // File object (NtCreateFile / NtOpenFile).
        std::shared_ptr<HostFile> file;
        std::shared_ptr<X64ChildProcess> child; // ChildProcess: both handles of PROCESS_INFORMATION, signaled once it ended
        bool file_busy = false;            // a ReadFile is at the disk, maybe without the token
        GuestFileLookup file_info;         // what was opened (host path, stat at open time)
        uint32_t file_access = 0;          // granted ACCESS_MASK (generic rights mapped)
        bool file_synchronous = false;     // FILE_SYNCHRONOUS_IO_(NON)ALERT: keeps a position
        uint64_t file_position = 0;        // CurrentByteOffset
        // The handle was opened on a path inside writable_prefixes (the only files WriteFile / SetEndOfFile / SetFileTime may
        // change); everything else, the install directory above all, stays read-only whatever access the guest asked for.
        bool host_writable = false;
        // FindFirstFile handle: the entries listed at the first call and the next one to return.
        std::vector<GuestFindEntry> find_entries;
        size_t find_next = 0;
        std::string name;
        uint32_t power_counts[4] = {};     // PowerRequest: active count per POWER_REQUEST_TYPE (display, system, away mode, execution)
        std::string dir_path;              // Directory: the object directory it opened (\BaseNamedObjects, \Sessions\1\BaseNamedObjects)
        int refs = 1;
    };
    std::unordered_map<uint64_t, std::shared_ptr<KObject>> handles;
    // ntdll!LdrRegisterDllNotification registrations: cookie -> (callback, context). Stored only: no LoadLibrary / FreeLibrary
    // path fires LDR_DLL_NOTIFICATION_FUNCTION yet (the guest is never told about later loads).
    struct DllNotification { uint64_t fn = 0, context = 0; };
    std::unordered_map<uint64_t, DllNotification> dll_notifications;
    uint64_t next_dll_notification_cookie = 0x00007FF600A10000ull; // opaque, never 0; a list-entry-like pointer on Windows
    // kernel32!CreateTimerQueue family. A queue is served by ONE guest worker thread (started with the first timer, the guest
    // thread of the executor: its own TEB and stack, it runs the callbacks through CallGuest) that waits on the virtual clock for
    // the earliest due timer. Everything is touched under the serial token only.
    struct TimerQueue;
    struct TimerQueueTimer {
        uint64_t handle = 0;
        std::shared_ptr<TimerQueue> queue;
        uint64_t callback = 0, param = 0;
        uint64_t due_us = 0;          // VirtualNow() units
        uint32_t period_ms = 0;
        bool active = false;          // armed (a one-shot is disarmed once it fired; INFINITE due time never arms)
        int running = 0;              // callbacks of this timer executing now
        uint64_t completion = 0;      // event handle DeleteTimerQueueTimer asked to signal when the last callback ends
    };
    struct TimerQueue {
        uint64_t handle = 0;          // 0 = the process default queue (never deleted)
        bool deleted = false;         // DeleteTimerQueue[Ex] ran: the handle is invalid, the worker leaves
        bool dirty = false;           // a timer was added or changed: the worker recomputes its deadline
        bool worker_started = false;
        uint32_t worker_tid = 0;
        int running = 0;              // callbacks executing now (every timer)
        uint64_t completion = 0;      // DeleteTimerQueueEx event, signaled when the last callback ends
        std::vector<std::shared_ptr<TimerQueueTimer>> timers;
    };
    std::unordered_map<uint64_t, std::shared_ptr<TimerQueue>> timer_queues;        // by handle (default queue under 0)
    std::unordered_map<uint64_t, std::shared_ptr<TimerQueueTimer>> timer_handles;  // by timer handle
    uint64_t named_object_dir = 0;        // kernelbase's cached handle to the session's BaseNamedObjects (BaseGetNamedObjectDirectory)
    std::vector<uint32_t> hidden_threads; // NtSetInformationThread(ThreadHideFromDebugger)
    // Per-process settings kept by NtSetInformationProcess and read back by NtQueryInformationProcess.
    struct ProcessSettings {
        uint64_t instrumentation_callback = 0;   // ProcessInstrumentationCallback (0x28): recorded, never invoked
        uint32_t instrumentation_version = 0;
        uint32_t default_hard_error_mode = 0;    // ProcessDefaultHardErrorMode (0x0c)
        uint8_t alignment_fault_fixup = 0;       // ProcessEnableAlignmentFaultFixup (0x11)
        uint8_t priority_class = 2;              // PROCESS_PRIORITY_CLASS_NORMAL
        uint8_t priority_foreground = 0;
        uint64_t affinity_mask = 0;              // 0 = every processor (as ProcessBasicInformation reports)
        uint32_t priority_boost_disabled = 0;    // ProcessPriorityBoost (0x16)
        uint32_t break_on_termination = 0;       // ProcessBreakOnTermination (0x1d)
        uint32_t execute_flags = 0x1;            // MEM_EXECUTE_OPTION_DISABLE (DEP on, as for a 64-bit process)
        uint32_t mitigation[16] = {};            // PROCESS_MITIGATION_POLICY -> flags DWORD
        uint32_t power_control_mask = 0, power_state_mask = 0; // ProcessPowerThrottlingState (0x4d)
        bool working_set_watch_enabled = false;  // ProcessWorkingSetWatch (0x0f): page-fault tracking, never records an entry
    } proc;
    // Condition variables (Win32 CONDITION_VARIABLE and msvcp140 _Cnd_t), keyed by guest address. Each sleeper
    // takes a ticket; a wake moves the oldest ticket (or all of them) from `waiting` to `woken`. Only the holder of
    // the execution token touches them.
    struct CondVar {
        uint64_t next_ticket = 1;
        std::deque<uint64_t> waiting;
        std::unordered_set<uint64_t> woken;
    };
    std::unordered_map<uint64_t, CondVar> condvars;
    std::unordered_map<uint32_t, std::vector<std::pair<uint64_t, uint64_t>>> cnd_at_exit; // thread id -> (cnd, mtx) to notify at exit
    std::unordered_map<uint64_t, std::shared_ptr<KObject>> section_views; // view base -> section
    struct FileView {
        std::shared_ptr<HostFile> file;
        uint64_t dev = 0, inode = 0;      // identity of the file, whichever handle or mapping it came from
        uint64_t offset = 0, size = 0;
        bool writable = false;            // FILE_MAP_WRITE: written back; read-only and copy-on-write views are not
    };
    std::unordered_map<uint64_t, FileView> file_views;                    // view base -> range of a file
    uint64_t NewHandle(std::shared_ptr<KObject> obj) {
        const uint64_t h = next_handle;
        next_handle += 4;
        handles[h] = std::move(obj);
        handle_flags.erase(h);
        return h;
    }
    // Per-handle flags (SetHandleInformation): HANDLE_FLAG_INHERIT 0x1, HANDLE_FLAG_PROTECT_FROM_CLOSE 0x2. Per handle, not per
    // object: a duplicate starts with none (Windows does not copy PROTECT_FROM_CLOSE). Absent = 0.
    std::unordered_map<uint64_t, uint32_t> handle_flags;
    std::unordered_map<uint32_t, std::shared_ptr<std::atomic<bool>>> sync_io; // threads waiting in a pipe read; true: cancelled
    std::unordered_set<uint32_t> child_waits;                                 // threads waiting for a child process
    bool Protected(uint64_t h) const {
        auto it = handle_flags.find(h);
        return it != handle_flags.end() && (it->second & 0x2) != 0;
    }
    void DropHandle(std::unordered_map<uint64_t, std::shared_ptr<KObject>>::iterator it) {
        handle_flags.erase(it->first);
        handles.erase(it);
    }
    uint64_t next_handle = 0x100;
    std::unordered_map<uint32_t, X64DebugRegisters> debug_regs; // CONTEXT_DEBUG_REGISTERS a thread's SetThreadContext stored, by guest thread id
    std::mutex debug_regs_mu;
    std::unordered_map<uint32_t, uint32_t> thread_execution_state; // SetThreadExecutionState: per guest thread id; absent = ES_CONTINUOUS
    // The objects the pseudo handles (-1, -2) stand for, made on the first DuplicateHandle of one (the thread's
    // per guest thread id).
    std::shared_ptr<KObject> self_process;
    std::unordered_map<uint32_t, std::shared_ptr<KObject>> self_threads;
    // Every thread of the process besides the main one, in creation order.
    struct ThreadRecord {
        uint32_t id = 0;
        uint64_t start = 0;
    };
    std::vector<ThreadRecord> threads;

    // The one guest-name -> host translation (Win32 and NT file shims alike).
    GuestPathMap paths;
    // Windows prefixes where the file shims may mutate the host (config.writable_prefixes).
    std::vector<std::string> writable;
};

// A heap handle that points at a mapped, valid _HEAP header (slots of the dedicated region first, then guest heap).
uint64_t NewHeapHandle(State& st, X64HybridExecutor& e) {
    uint64_t va = 0;
    if (st.heaps_created + 1 < X64HybridExecutor::kHeapHeaderSlots) {
        va = X64HybridExecutor::kHeapHeaderVa + X64HybridExecutor::kHeapHeaderSlot * static_cast<uint64_t>(++st.heaps_created);
    } else {
        va = e.HeapAlloc(0x100, true);
    }
    if (va) e.WriteHeapHeader(va);
    return va;
}

// A thread the guest creates (CreateThread, _beginthreadex, NtCreateThreadEx): a guest thread of the executor (its
// own TEB, stack and host pthread; X64HybridExecutor::CreateGuestThread) behind a Thread object, which is signaled
// when it ends (the executor's thread exit hook). Returns the handle, 0 if the thread cannot be made.
uint64_t NewGuestThread(X64HybridExecutor& ex, State& st, X64CrtShimStats* stats, uint64_t start, uint64_t param, uint32_t* id_out,
                        const X64HybridExecutor::ThreadOptions& options = {}) {
    X64Thread* t = ex.CreateGuestThread(start, param, options);
    if (!t) return 0;
    auto o = std::make_shared<State::KObject>();
    o->kind = State::KObject::Thread;
    const uint64_t h = st.NewHandle(o);
    const uint32_t id = t->id;
    o->thread_id = id;
    if (id_out) *id_out = id;
    if (stats) stats->threads.push_back({start, param, h, id});
    st.threads.push_back({id, start});
    return h;
}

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

// strtok family core (UCRT __acrt_strtok_s_l / wcstok): `width` = 1 (char) or 2 (wchar_t). `str` (when non-zero)
// starts a new scan, else `save` continues the previous one. Returns the token (0 = none) and updates `save`.
uint64_t TokStep(X64HybridExecutor& e, unsigned width, uint64_t str, const std::u16string& delims, uint64_t& save) {
    uint64_t p = str ? str : save;
    if (!p) return 0;
    auto get = [&](uint64_t va, uint32_t& c) {
        c = 0;
        return e.ReadMem(va, &c, width); // little-endian: the low `width` bytes
    };
    auto is_delim = [&](uint32_t c) { return delims.find(static_cast<char16_t>(c)) != std::u16string::npos; };
    uint32_t c = 0;
    while (get(p, c) && c != 0 && is_delim(c)) p += width;
    if (c == 0) { save = p; return 0; }
    const uint64_t token = p;
    while (get(p, c) && c != 0 && !is_delim(c)) p += width;
    if (c == 0) { save = p; return token; }
    const uint32_t zero = 0;
    e.WriteMem(p, &zero, width);
    save = p + width;
    return token;
}

uint64_t AllocInt(X64HybridExecutor& ex, uint32_t v) {
    const uint64_t va = ex.HeapAlloc(4, true);
    if (va) ex.WriteU32(va, v);
    return va;
}

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(ex.Teb() + kTebLastError, code); }

// Host address of the words of a guest lock (x64_guest_locks.hpp); null when unmapped or not aligned as Windows requires.
uint8_t* LockWords(X64HybridExecutor& ex, uint64_t va, size_t size) {
    ex.NoteGuestWrite(va, size);
    uint8_t* p = ex.Memory().Translate(va, size);
    return GuestLockFits(p) ? p : nullptr;
}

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

// ---- direct NT system calls (X64HybridExecutor::RegisterSyscall) ----

constexpr uint32_t kStatusSuccess = 0x00000000;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008;
constexpr uint32_t kStatusHandleNotClosable = 0xC0000235;
constexpr uint32_t kStatusInvalidParameter = 0xC000000D;
constexpr uint32_t kStatusAccessDenied = 0xC0000022;
constexpr uint32_t kStatusNoMemory = 0xC0000017;
constexpr uint32_t kStatusConflictingAddresses = 0xC0000018;
constexpr uint32_t kStatusUnableToFreeVm = 0xC000001A;
constexpr uint32_t kStatusNotCommitted = 0xC000002D;
constexpr uint32_t kStatusAccessViolation = 0xC0000005;
constexpr uint32_t kStatusInfoLengthMismatch = 0xC0000004;
constexpr uint32_t kStatusUnsuccessful = 0xC0000001;
constexpr uint32_t kStatusPortAlreadySet = 0xC0000048;
constexpr uint32_t kStatusNoMoreEntries = 0x8000001A;
constexpr uint32_t kStatusInvalidInfoClass = 0xC0000003;
constexpr uint32_t kStatusPrivilegeNotHeld = 0xC0000061;
constexpr uint32_t kStatusMemoryNotAllocated = 0xC00000A0;

uint64_t PageDown(uint64_t v) { return v & ~(X64HybridExecutor::kPageSize - 1); }
uint64_t PageUp(uint64_t v) { return (v + X64HybridExecutor::kPageSize - 1) & ~(X64HybridExecutor::kPageSize - 1); }

std::string Hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

// SystemProcessInformation (class 5): SYSTEM_PROCESS_INFORMATION records (x64, 0x100 bytes) each
// followed by its SYSTEM_THREAD_INFORMATION array (0x50 per thread) and its UTF-16 image name;
// pointers are absolute for a buffer at `base`. The guest's view of the machine: the idle process
// (PID 0, no name) and System (PID 4), which head every Windows list, then this process with its
// main thread and every thread it created. No other process exists for the guest.
std::vector<uint8_t> SystemProcessInformation(const State& st, X64HybridExecutor& ex, uint64_t base) {
    struct Proc {
        uint64_t pid = 0;
        std::u16string name;
        std::vector<std::pair<uint32_t, uint64_t>> threads; // id, start address
    };
    const std::string& path = st.cfg.module_path;
    std::vector<Proc> procs(3);
    procs[0].threads.push_back({0, 0});
    procs[1].pid = 4;
    procs[1].name = u"System";
    procs[1].threads.push_back({8, 0});
    procs[2].pid = X64HybridExecutor::kGuestProcessId;
    procs[2].name = Widen(path.substr(path.find_last_of('\\') + 1));
    procs[2].threads.push_back({X64HybridExecutor::kGuestThreadId, ex.EntryPoint()});
    for (const State::ThreadRecord& t : st.threads) procs[2].threads.push_back({t.id, t.start});
    std::vector<uint8_t> out;
    auto put32 = [&](size_t o, uint32_t v) { std::memcpy(&out[o], &v, 4); };
    auto put64 = [&](size_t o, uint64_t v) { std::memcpy(&out[o], &v, 8); };
    for (size_t i = 0; i < procs.size(); ++i) {
        const Proc& p = procs[i];
        const size_t at = out.size();
        const size_t name_at = at + 0x100 + 0x50 * p.threads.size();
        size_t end = name_at + (p.name.empty() ? 0 : 2 * (p.name.size() + 1));
        end = (end + 7) & ~size_t{7};
        out.resize(end, 0);
        if (i + 1 < procs.size()) put32(at + 0x00, static_cast<uint32_t>(end - at)); // NextEntryOffset
        put32(at + 0x04, static_cast<uint32_t>(p.threads.size()));                 // NumberOfThreads
        if (!p.name.empty()) {
            const uint16_t bytes = static_cast<uint16_t>(2 * p.name.size());
            std::memcpy(&out[at + 0x38], &bytes, 2);                                  // ImageName.Length
            const uint16_t max = static_cast<uint16_t>(bytes + 2);
            std::memcpy(&out[at + 0x3A], &max, 2);                                    // .MaximumLength
            put64(at + 0x40, base + name_at);                                         // .Buffer
            std::memcpy(&out[name_at], p.name.data(), bytes);
        }
        put32(at + 0x48, p.pid == 0 ? 0 : 8); // BasePriority (NORMAL_PRIORITY_CLASS)
        put64(at + 0x50, p.pid);              // UniqueProcessId
        put64(at + 0x68, p.pid);              // UniqueProcessKey
        for (size_t k = 0; k < p.threads.size(); ++k) {
            const size_t t = at + 0x100 + 0x50 * k;
            put64(t + 0x20, p.threads[k].second);  // StartAddress
            put64(t + 0x28, p.pid);                // ClientId.UniqueProcess
            put64(t + 0x30, p.threads[k].first);   // ClientId.UniqueThread
            put32(t + 0x38, 8);                    // Priority
            put32(t + 0x3C, 8);                    // BasePriority
        }
    }
    return out;
}

// Services of NtSyscallNames() with Windows semantics over the executor's state. Only the current
// process is modelled: any other process handle is STATUS_INVALID_HANDLE, as for a closed handle.
void RegisterNtSyscalls(X64HybridExecutor& ex, const std::shared_ptr<State>& st) {
    using E = X64HybridExecutor;
    // The current process: its pseudo handle, or a Process object (NtOpenProcess / OpenProcess / DuplicateHandle).
    auto self = [st](uint64_t h) {
        if (h == kCurrentProcessPseudo) return true;
        auto it = st->handles.find(h);
        return it != st->handles.end() && it->second->kind == State::KObject::Process;
    };

    // NtAllocateVirtualMemory(Process, PVOID* BaseAddress, ZeroBits, PSIZE_T RegionSize, AllocationType, Protect)
    ex.RegisterSyscall("NtAllocateVirtualMemory", [self](E& e) -> uint32_t {
        const uint64_t base_p = e.SyscallArg(1), size_p = e.SyscallArg(3);
        const uint32_t type = static_cast<uint32_t>(e.SyscallArg(4)), protect = static_cast<uint32_t>(e.SyscallArg(5));
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        if (e.SyscallArg(2) != 0) { e.StopSyscall("ZeroBits " + Hex(e.SyscallArg(2)) + " not modelled"); return 0; }
        uint64_t base = 0, size = 0;
        if (!e.ReadU64(base_p, base) || !e.ReadU64(size_p, size)) return kStatusAccessViolation;
        if (size == 0 || !(type & (E::kMemCommit | E::kMemReserve | E::kMemReset))) return kStatusInvalidParameter;
        const uint64_t r = e.VirtualAlloc(base, size, type, protect);
        if (r == 0) return base ? kStatusConflictingAddresses : kStatusNoMemory;
        // The kernel writes back the rounded range it actually allocated.
        const uint64_t out_size = (type & E::kMemReset) ? PageUp(base + size) - PageDown(base)
                                  : PageUp((base ? base : r) + size) - r;
        e.WriteU64(base_p, (type & E::kMemReset) ? PageDown(base) : r);
        e.WriteU64(size_p, out_size);
        return kStatusSuccess;
    });
    // NtResetWriteWatch(Process, BaseAddress, RegionSize)
    ex.RegisterSyscall("NtResetWriteWatch", [self](E& e) -> uint32_t {
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        const uint64_t base = e.SyscallArg(1), size = e.SyscallArg(2);
        if (!e.IsWriteWatchRange(base, size)) return kStatusInvalidParameter;
        e.ResetWriteWatch(base, size);
        return kStatusSuccess;
    });
    // NtGetWriteWatch(Process, Flags, BaseAddress, RegionSize, PVOID* UserAddressArray, PULONG_PTR Entries, PULONG Granularity)
    ex.RegisterSyscall("NtGetWriteWatch", [self](E& e) -> uint32_t {
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        const uint32_t flags = static_cast<uint32_t>(e.SyscallArg(1));
        const uint64_t base = e.SyscallArg(2), size = e.SyscallArg(3);
        const uint64_t array = e.SyscallArg(4), entries_p = e.SyscallArg(5), gran_p = e.SyscallArg(6);
        if ((flags & ~1u) != 0 || !array || !entries_p || !gran_p || !e.IsWriteWatchRange(base, size)) return kStatusInvalidParameter;
        uint64_t cap = 0;
        if (!e.ReadU64(entries_p, cap)) return kStatusAccessViolation;
        const std::vector<uint64_t> pages = e.GetWriteWatch(base, size, static_cast<size_t>(std::min<uint64_t>(cap, 1u << 20)), (flags & 1u) != 0);
        for (size_t i = 0; i < pages.size(); ++i) {
            if (!e.WriteU64(array + i * 8, pages[i])) return kStatusAccessViolation;
        }
        if (!e.WriteU64(entries_p, pages.size()) || !e.WriteU32(gran_p, static_cast<uint32_t>(E::kPageSize))) return kStatusAccessViolation;
        return kStatusSuccess;
    });
    // NtFreeVirtualMemory(Process, PVOID* BaseAddress, PSIZE_T RegionSize, FreeType)
    ex.RegisterSyscall("NtFreeVirtualMemory", [self](E& e) -> uint32_t {
        const uint64_t base_p = e.SyscallArg(1), size_p = e.SyscallArg(2);
        const uint32_t type = static_cast<uint32_t>(e.SyscallArg(3));
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        uint64_t base = 0, size = 0;
        if (!e.ReadU64(base_p, base) || !e.ReadU64(size_p, size)) return kStatusAccessViolation;
        E::MemoryInfo mi;
        if (!e.VirtualQuery(base, mi) || mi.state == E::kMemFree || mi.type != E::kMemPrivate) return kStatusMemoryNotAllocated;
        if (type == E::kMemRelease) {
            // Size 0 releases the whole reservation; otherwise the range must be exactly it.
            uint64_t region = 0;
            for (uint64_t p = mi.allocation_base;;) {
                E::MemoryInfo part;
                if (!e.VirtualQuery(p, part) || part.allocation_base != mi.allocation_base || part.state == E::kMemFree) break;
                region += part.region_size;
                p += part.region_size;
            }
            if (base != mi.allocation_base || (size != 0 && PageUp(size) != region)) return kStatusUnableToFreeVm;
            if (!e.VirtualFree(base, 0, E::kMemRelease)) return kStatusUnableToFreeVm;
            e.WriteU64(base_p, mi.allocation_base);
            e.WriteU64(size_p, region);
            return kStatusSuccess;
        }
        if (type == E::kMemDecommit) {
            if (!e.VirtualFree(base, size, E::kMemDecommit)) return kStatusUnableToFreeVm;
            e.WriteU64(base_p, PageDown(base));
            if (size != 0) e.WriteU64(size_p, PageUp(base + size) - PageDown(base));
            return kStatusSuccess;
        }
        return kStatusInvalidParameter;
    });
    // NtProtectVirtualMemory(Process, PVOID* BaseAddress, PSIZE_T RegionSize, NewProtect, PULONG OldProtect)
    ex.RegisterSyscall("NtProtectVirtualMemory", [self](E& e) -> uint32_t {
        const uint64_t base_p = e.SyscallArg(1), size_p = e.SyscallArg(2), old_p = e.SyscallArg(4);
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        uint64_t base = 0, size = 0;
        if (!e.ReadU64(base_p, base) || !e.ReadU64(size_p, size)) return kStatusAccessViolation;
        uint32_t old = 0;
        if (!e.VirtualProtect(base, size, static_cast<uint32_t>(e.SyscallArg(3)), &old)) return kStatusNotCommitted;
        e.WriteU64(base_p, PageDown(base));
        e.WriteU64(size_p, PageUp(base + size) - PageDown(base));
        if (!e.WriteU32(old_p, old)) return kStatusAccessViolation;
        return kStatusSuccess;
    });
    // NtQueryVirtualMemory(Process, BaseAddress, MemoryInformationClass, Buffer, Length, PSIZE_T ReturnLength)
    ex.RegisterSyscall("NtQueryVirtualMemory", [self, st](E& e) -> uint32_t {
        const uint64_t addr = e.SyscallArg(1), cls = e.SyscallArg(2), out = e.SyscallArg(3), len = e.SyscallArg(4),
                       ret_p = e.SyscallArg(5);
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        if (cls == 2) { // MemoryMappedFilenameInformation: MEMORY_SECTION_NAME of an image
            E::MemoryInfo mi;
            if (!e.VirtualQuery(addr, mi) || mi.type != E::kMemImage) return 0xC0000141; // STATUS_INVALID_ADDRESS
            std::string dos = mi.allocation_base == e.ImageBase() ? st->cfg.module_path : "";
            if (dos.empty()) {
                const std::string dll = e.LoaderModuleName(mi.allocation_base);
                if (dll.empty()) return 0xC0000141;
                if (e.FindGuestDllBase(dll) == mi.allocation_base) {
                    const size_t slash = st->cfg.module_path.find_last_of('\\');
                    const std::string dir = slash == std::string::npos ? "C:\\" : st->cfg.module_path.substr(0, slash + 1);
                    dos = dir + dll;
                } else {
                    dos = "C:\\Windows\\System32\\" + dll;
                }
            }
            if (dos.size() < 3 || std::toupper(static_cast<unsigned char>(dos[0])) != 'C' || dos[1] != ':') {
                e.StopSyscall("NT device name for " + dos + " not modelled (only drive C:)");
                return 0;
            }
            const std::u16string nt = Widen(std::string(kNtDeviceForDriveC) + dos.substr(2));
            const uint64_t need = 16 + 2 * (nt.size() + 1);
            if (ret_p) e.WriteU64(ret_p, need);
            if (len < need) return 0x80000005; // STATUS_BUFFER_OVERFLOW
            const uint16_t bytes = static_cast<uint16_t>(2 * nt.size()), max = static_cast<uint16_t>(bytes + 2);
            std::u16string z = nt;
            z.push_back(0);
            if (!e.WriteMem(out, &bytes, 2) || !e.WriteMem(out + 2, &max, 2) || !e.WriteU32(out + 4, 0) ||
                !e.WriteU64(out + 8, out + 16) || !e.WriteMem(out + 16, z.data(), 2 * z.size()))
                return kStatusAccessViolation;
            return kStatusSuccess;
        }
        if (cls == 4) { // MemoryWorkingSetExInformation: MEMORY_WORKING_SET_EX_INFORMATION[len / 16]
            if (len < 16 || len % 16 != 0) return kStatusInfoLengthMismatch;
            if (len > (1u << 24)) return kStatusInvalidParameter;
            std::vector<uint64_t> blk(static_cast<size_t>(len / 8));
            if (!out || !e.ReadMem(out, blk.data(), blk.size() * 8)) return kStatusAccessViolation;
            for (size_t i = 0; i < blk.size(); i += 2) {
                // Only pages that are backed (committed, not PAGE_NOACCESS / PAGE_GUARD) are Valid.
                uint64_t attr = 0;
                E::MemoryInfo m;
                if (e.VirtualQuery(blk[i], m) && m.state == E::kMemCommit && m.protect != 0 && m.protect != 1 &&
                    (m.protect & E::kPageGuard) == 0) {
                    const bool image = m.type == E::kMemImage;
                    const uint64_t prot = m.protect & 0x7FF; // PAGE_* in the 11-bit Win32Protection field
                    attr = 1ull                       // Valid
                           | (1ull << 1)              // ShareCount = 1
                           | (prot << 4)              // Win32Protection
                           | (image ? 1ull << 15 : 0) // Shared: image pages are mapped from the file
                           | (image ? 1ull << 30 : 0);// SharedOriginal: not yet copied on write
                }
                blk[i + 1] = attr;
            }
            if (!e.WriteMem(out, blk.data(), blk.size() * 8)) return kStatusAccessViolation;
            if (ret_p && !e.WriteU64(ret_p, len)) return kStatusAccessViolation;
            return kStatusSuccess;
        }
        if (cls == 3) { // MemoryRegionInformation: the whole allocation the address belongs to
            if (len < 48) return kStatusInfoLengthMismatch;
            E::MemoryInfo mi;
            if (!e.VirtualQuery(addr, mi) || mi.state == E::kMemFree) return 0xC0000141; // STATUS_INVALID_ADDRESS
            uint64_t total = 0, commit = 0;
            for (uint64_t p = mi.allocation_base;;) {
                E::MemoryInfo part;
                if (!e.VirtualQuery(p, part) || part.allocation_base != mi.allocation_base || part.state == E::kMemFree ||
                    part.region_size == 0)
                    break;
                total += part.region_size;
                if (part.state == E::kMemCommit) commit += part.region_size;
                p += part.region_size;
            }
            // RegionType bits: 0 Private, 1 MappedDataFile, 2 MappedImage.
            const uint32_t type = mi.type == E::kMemImage ? 4u : 1u;
            uint8_t b[48]{};
            std::memcpy(b + 0, &mi.allocation_base, 8);
            std::memcpy(b + 8, &mi.allocation_protect, 4);
            std::memcpy(b + 12, &type, 4);
            std::memcpy(b + 16, &total, 8);
            std::memcpy(b + 24, &commit, 8);
            if (!e.WriteMem(out, b, sizeof(b))) return kStatusAccessViolation;
            if (ret_p && !e.WriteU64(ret_p, 48)) return kStatusAccessViolation;
            return kStatusSuccess;
        }
        if (cls == 6) { // MemoryImageInformation: MEMORY_IMAGE_INFORMATION {ImageBase, SizeOfImage, ImageFlags}
            if (len < 24) return kStatusInfoLengthMismatch;
            E::MemoryInfo mi;
            if (!e.VirtualQuery(addr, mi) || mi.type != E::kMemImage) return 0xC0000141; // STATUS_INVALID_ADDRESS
            uint64_t size = mi.allocation_base == e.ImageBase() ? e.ImageSize() : 0;
            if (size == 0) {
                for (uint64_t p = mi.allocation_base;;) {
                    E::MemoryInfo part;
                    if (!e.VirtualQuery(p, part) || part.allocation_base != mi.allocation_base ||
                        part.state == E::kMemFree || part.region_size == 0)
                        break;
                    size += part.region_size;
                    p += part.region_size;
                }
                if (size == 0) size = E::kModuleSlot;
            }
            uint8_t b[24]{};
            std::memcpy(b + 0, &mi.allocation_base, 8);
            std::memcpy(b + 8, &size, 8); // ImageFlags (offset 16) = 0: fully mapped, executable, not signed-checked
            if (!e.WriteMem(out, b, sizeof(b))) return kStatusAccessViolation;
            if (ret_p && !e.WriteU64(ret_p, 24)) return kStatusAccessViolation;
            return kStatusSuccess;
        }
        if (cls != 0) { e.StopSyscall("MemoryInformationClass " + std::to_string(cls) + " not modelled"); return 0; }
        if (len < 48) return kStatusInfoLengthMismatch;
        E::MemoryInfo mi;
        if (!e.VirtualQuery(addr, mi)) return kStatusInvalidParameter;
        uint8_t b[48]{};
        std::memcpy(b + 0, &mi.base, 8);
        std::memcpy(b + 8, &mi.allocation_base, 8);
        std::memcpy(b + 16, &mi.allocation_protect, 4);
        std::memcpy(b + 24, &mi.region_size, 8);
        std::memcpy(b + 32, &mi.state, 4);
        std::memcpy(b + 36, &mi.protect, 4);
        std::memcpy(b + 40, &mi.type, 4);
        if (!e.WriteMem(out, b, sizeof(b))) return kStatusAccessViolation;
        if (ret_p) e.WriteU64(ret_p, 48);
        return kStatusSuccess;
    });
    // NtFlushInstructionCache(Process, BaseAddress, Length): the interpreter decodes from guest
    // memory on every step; translated functions in the range (all of them for a NULL base) are checked
    // against their lifted bytes again on their next entry (X64HybridExecutor::InvalidateNativeCode).
    ex.RegisterSyscall("NtFlushInstructionCache", [self](E& e) -> uint32_t {
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        const uint64_t base = e.SyscallArg(1), len = e.SyscallArg(2);
        if (base == 0) e.InvalidateNativeCode(0, ~0ull);
        else e.InvalidateNativeCode(base, len ? base + len : base + 1);
        return kStatusSuccess;
    });
    // NtOpenProcess(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PCLIENT_ID). Only this process can be opened (a Process
    // object, the same as DuplicateHandle(GetCurrentProcess()) makes). System (PID 4, the only other process the guest
    // sees in SystemProcessInformation) is STATUS_ACCESS_DENIED, as for a non-elevated token; any other id (the idle
    // process included) is STATUS_INVALID_CID-like STATUS_INVALID_PARAMETER, as OpenProcess reports it.
    ex.RegisterSyscall("NtOpenProcess", [st](E& e) -> uint32_t {
        const uint64_t out = e.SyscallArg(0), cid = e.SyscallArg(3);
        if (!out) return kStatusAccessViolation;
        if (!cid) return kStatusInvalidParameter;
        uint64_t pid = 0;
        if (!e.ReadU64(cid, pid)) return kStatusAccessViolation;
        uint64_t h = 0;
        if (pid == X64HybridExecutor::kGuestProcessId) {
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Process;
            h = st->NewHandle(o);
        } else if (pid == 4) {
            return kStatusAccessDenied;
        } else {
            return kStatusInvalidParameter;
        }
        if (!e.WriteU64(out, h)) { st->handles.erase(h); return kStatusAccessViolation; }
        return kStatusSuccess;
    });
    // NtOpenThread(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PCLIENT_ID): a Thread object for a live guest thread.
    ex.RegisterSyscall("NtOpenThread", [st](E& e) -> uint32_t {
        const uint64_t out = e.SyscallArg(0), cid = e.SyscallArg(3);
        if (!out) return kStatusAccessViolation;
        if (!cid) return kStatusInvalidParameter;
        uint64_t tid = 0;
        if (!e.ReadU64(cid + 8, tid)) return kStatusAccessViolation;
        bool found = false;
        for (X64Thread* t : e.Threads()) found = found || t->id == tid;
        if (!found) return kStatusInvalidParameter;
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Thread;
        o->thread_id = static_cast<uint32_t>(tid);
        const uint64_t h = st->NewHandle(o);
        if (!e.WriteU64(out, h)) { st->handles.erase(h); return kStatusAccessViolation; }
        return kStatusSuccess;
    });
    // NtClose(Handle)
    ex.RegisterSyscall("NtClose", [st](E& e) -> uint32_t {
        auto it = st->handles.find(e.SyscallArg(0));
        if (it == st->handles.end()) // not a kernel object: maybe a registry key (handles 2 mod 4)
            return X64CloseRegistryKeyHandle(e.SyscallArg(0)) ? kStatusSuccess : kStatusInvalidHandle;
        if (st->Protected(it->first)) return kStatusHandleNotClosable;
        --it->second->refs;
        st->DropHandle(it);
        return kStatusSuccess;
    });
    // NtCreateSection(PHANDLE, DesiredAccess, ObjectAttributes, PLARGE_INTEGER MaximumSize,
    //                 SectionPageProtection, AllocationAttributes, FileHandle)
    // Unnamed SEC_COMMIT sections only: backed by the paging file (FileHandle NULL, the kind
    // CreateToolhelp32Snapshot creates for its snapshot) or by a data file opened with NtCreateFile
    // (its contents at creation time; the file object is read-only, so a writable mapping of it is
    // STATUS_ACCESS_DENIED and nothing is ever written back to the host).
    ex.RegisterSyscall("NtCreateSection", [st](E& e) -> uint32_t {
        const uint64_t handle_p = e.SyscallArg(0), attrs = e.SyscallArg(2), size_p = e.SyscallArg(3), file = e.SyscallArg(6);
        const uint32_t protect = static_cast<uint32_t>(e.SyscallArg(4)), alloc = static_cast<uint32_t>(e.SyscallArg(5));
        if (attrs != 0 || alloc != 0x8000000) { // SEC_COMMIT
            e.StopSyscall("only unnamed SEC_COMMIT sections are modelled (FileHandle " + Hex(file) +
                          ", ObjectAttributes " + Hex(attrs) + ", AllocationAttributes " + Hex(alloc) + ")");
            return 0;
        }
        uint64_t size = 0;
        if (size_p != 0 && !e.ReadU64(size_p, size)) return kStatusAccessViolation;
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Section;
        o->section_protect = protect;
        if (file == 0) {
            if (size_p == 0) return kStatusInvalidParameter; // a pagefile section needs a size
            if (size == 0 || size > (1ull << 32)) return kStatusInvalidParameter;
            o->section_bytes.assign(static_cast<size_t>(size), 0);
        } else {
            auto it = st->handles.find(file);
            if (it == st->handles.end()) return kStatusInvalidHandle;
            const auto& f = it->second;
            if (f->kind != State::KObject::File) return 0xC0000024; // STATUS_OBJECT_TYPE_MISMATCH
            // The file access each page protection needs: FILE_READ_DATA, FILE_EXECUTE for the
            // executable ones, FILE_WRITE_DATA for shared writable views (never granted here).
            uint32_t need = 0;
            switch (protect & 0xFF) {
                case 0x02: case 0x08: need = 0x1; break;          // PAGE_READONLY / PAGE_WRITECOPY
                case 0x20: case 0x80: need = 0x1 | 0x20; break;   // PAGE_EXECUTE_READ / _WRITECOPY
                case 0x04: case 0x40: need = 0x1 | 0x2; break;    // PAGE_READWRITE / PAGE_EXECUTE_READWRITE
                default: return 0xC0000045;                       // STATUS_INVALID_PAGE_PROTECTION
            }
            if ((f->file_access & need) != need) return 0xC0000022; // STATUS_ACCESS_DENIED
            if (f->file_info.IsDirectory()) return 0xC0000010;    // STATUS_INVALID_DEVICE_REQUEST
            struct stat sb {};
            if (::fstat(f->file->fd, &sb) != 0) return 0xC0000022;
            const uint64_t file_size = static_cast<uint64_t>(sb.st_size);
            if (size == 0) size = file_size;
            if (size == 0) return 0xC000011E;                     // STATUS_MAPPED_FILE_SIZE_ZERO
            if (size > file_size) return 0xC0000040;              // STATUS_SECTION_TOO_BIG (read-only file)
            if (size > (1ull << 32)) { e.StopSyscall("file sections over 4 GiB not modelled"); return 0; }
            o->section_bytes.resize(static_cast<size_t>(size));
            size_t done = 0;
            while (done < o->section_bytes.size()) {
                const ssize_t n = ::pread(f->file->fd, o->section_bytes.data() + done, o->section_bytes.size() - done,
                                          static_cast<off_t>(done));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                done += static_cast<size_t>(n);
            }
            if (done != o->section_bytes.size()) return 0xC0000185; // STATUS_IO_DEVICE_ERROR
        }
        const uint64_t h = st->NewHandle(o);
        if (!e.WriteU64(handle_p, h)) { st->handles.erase(h); return kStatusAccessViolation; }
        return kStatusSuccess;
    });
    // NtMapViewOfSection(Section, Process, PVOID* BaseAddress, ZeroBits, CommitSize,
    //                    PLARGE_INTEGER SectionOffset, PSIZE_T ViewSize, InheritDisposition, AllocationType, Win32Protect)
    // A view is a private region filled from the section and written back on unmap: exact while one
    // view is mapped at a time, so a second simultaneous view stops the run.
    ex.RegisterSyscall("NtMapViewOfSection", [st, self](E& e) -> uint32_t {
        auto it = st->handles.find(e.SyscallArg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::Section) return kStatusInvalidHandle;
        if (!self(e.SyscallArg(1))) return kStatusInvalidHandle;
        auto sec = it->second;
        const uint64_t base_p = e.SyscallArg(2), offset_p = e.SyscallArg(5), view_p = e.SyscallArg(6);
        uint64_t want = 0, offset = 0, view = 0;
        if (!e.ReadU64(base_p, want) || !e.ReadU64(view_p, view) || (offset_p && !e.ReadU64(offset_p, offset)))
            return kStatusAccessViolation;
        if (want != 0 || e.SyscallArg(3) != 0 || offset != 0) {
            e.StopSyscall("views at a fixed address, with ZeroBits or at an offset are not modelled");
            return 0;
        }
        if (sec->section_file) { e.StopSyscall("a view of a CreateFileMapping file section is not modelled here"); return 0; }
        if (sec->section_view != 0) { e.StopSyscall("a second simultaneous view of one section is not modelled"); return 0; }
        const uint64_t total = sec->section_bytes.size();
        if (view == 0) view = total;
        if (view > total) return kStatusInvalidParameter;
        const uint64_t base = e.VirtualAlloc(0, view, E::kMemCommit | E::kMemReserve, static_cast<uint32_t>(e.SyscallArg(9)));
        if (base == 0) return kStatusNoMemory;
        e.WriteMem(base, sec->section_bytes.data(), static_cast<size_t>(view));
        sec->section_view = base;
        sec->section_view_size = view;
        st->section_views[base] = sec;
        e.WriteU64(base_p, base);
        e.WriteU64(view_p, PageUp(view));
        return kStatusSuccess;
    });
    // NtUnmapViewOfSection(Process, BaseAddress)
    ex.RegisterSyscall("NtUnmapViewOfSection", [st, self](E& e) -> uint32_t {
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        E::MemoryInfo mi;
        if (!e.VirtualQuery(e.SyscallArg(1), mi)) return kStatusInvalidParameter;
        auto it = st->section_views.find(mi.allocation_base);
        if (it == st->section_views.end()) return 0xC0000019; // STATUS_NOT_MAPPED_VIEW
        auto sec = it->second;
        e.ReadMem(it->first, sec->section_bytes.data(), static_cast<size_t>(sec->section_view_size));
        e.VirtualFree(it->first, 0, E::kMemRelease);
        sec->section_view = 0;
        sec->section_view_size = 0;
        st->section_views.erase(it);
        return kStatusSuccess;
    });
    // NtReadVirtualMemory(Process, BaseAddress, Buffer, NumberOfBytesToRead, PSIZE_T NumberOfBytesRead)
    ex.RegisterSyscall("NtReadVirtualMemory", [self](E& e) -> uint32_t {
        const uint64_t src = e.SyscallArg(1), dst = e.SyscallArg(2), size = e.SyscallArg(3), done_p = e.SyscallArg(4);
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        if (size > (1ull << 31)) return kStatusInvalidParameter;
        std::vector<uint8_t> buf(static_cast<size_t>(size));
        uint64_t copied = 0;
        if (size != 0 && e.ReadMem(src, buf.data(), buf.size())) {
            copied = size;
        } else {
            // Copy up to the first unreadable byte, as the kernel's probe does page by page.
            while (copied < size && e.ReadMem(src + copied, &buf[static_cast<size_t>(copied)], 1)) ++copied;
        }
        if (copied != 0 && !e.WriteMem(dst, buf.data(), static_cast<size_t>(copied))) return kStatusAccessViolation;
        if (done_p) e.WriteU64(done_p, copied);
        return copied == size ? kStatusSuccess : 0x8000000D; // STATUS_PARTIAL_COPY
    });
    // NtQueryInformationProcess(Process, ProcessInformationClass, Buffer, Length, PULONG ReturnLength)
    // The classes below describe this process as it is under the executor: running, no debugger
    // attached (there is none), no parent process in the guest's process list.
    ex.RegisterSyscall("NtQueryInformationProcess", [self, st](E& e) -> uint32_t {
        const auto& ps = st->proc;
        const uint64_t cls = e.SyscallArg(1) & 0xFFFFFFFFull, out = e.SyscallArg(2), ret_p = e.SyscallArg(4);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3));
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        // ProcessWorkingSetWatch (15, PROCESS_WS_WATCH_INFORMATION entries of 16 bytes) and ...Ex (42, entries of 32
        // bytes): a result buffer, not a fixed-size value. Tracking is off until NtSetInformationProcess(15) and,
        // once on, no page fault is ever recorded here (the host pages the guest), so the queue is always empty.
        if (cls == 15 || cls == 42) {
            if (len < (cls == 15 ? 16u : 32u)) return kStatusInfoLengthMismatch;
            return ps.working_set_watch_enabled ? kStatusNoMoreEntries : kStatusUnsuccessful;
        }
        std::vector<uint8_t> data;
        uint32_t status = kStatusSuccess;
        auto put64 = [&](size_t o, uint64_t v) { std::memcpy(&data[o], &v, 8); };
        switch (cls) {
            case 0: { // ProcessBasicInformation (PROCESS_BASIC_INFORMATION, 0x30 bytes)
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                n = std::max(1L, std::min(64L, n));
                data.assign(0x30, 0);
                put64(0x00, 0x103);                                  // ExitStatus = STATUS_PENDING (running)
                put64(0x08, X64HybridExecutor::kPebVa);              // PebBaseAddress
                put64(0x10, n == 64 ? ~0ull : ((1ull << n) - 1));    // AffinityMask (as GetSystemInfo)
                put64(0x18, 8);                                      // BasePriority (NORMAL_PRIORITY_CLASS)
                put64(0x20, X64HybridExecutor::kGuestProcessId);     // UniqueProcessId
                put64(0x28, 0);                                      // InheritedFromUniqueProcessId
                break;
            }
            case 7: // ProcessDebugPort: 0 = no debugger
                data.assign(8, 0);
                break;
            case 0x1E: // ProcessDebugObjectHandle: no debug object
                data.assign(8, 0);
                status = 0xC0000353; // STATUS_PORT_NOT_SET
                break;
            case 0x1F: // ProcessDebugFlags: NoDebugInherit = TRUE (not being debugged)
                data.assign(4, 0);
                data[0] = 1;
                break;
            // Classes NtSetInformationProcess stores: read back as set (one block with the setter below).
            case 0x28: { // ProcessInstrumentationCallback: PROCESS_INSTRUMENTATION_CALLBACK_INFORMATION {Version, Reserved, Callback}
                data.assign(16, 0);
                std::memcpy(&data[0], &ps.instrumentation_version, 4);
                put64(8, ps.instrumentation_callback);
                break;
            }
            case 0x0C: data.resize(4); std::memcpy(data.data(), &ps.default_hard_error_mode, 4); break;
            case 0x11: data.assign(1, ps.alignment_fault_fixup); break;
            case 0x12: data = {ps.priority_foreground, ps.priority_class}; break; // PROCESS_PRIORITY_CLASS
            case 0x15: { // ProcessAffinityMask
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                n = std::max(1L, std::min(64L, n));
                data.assign(8, 0);
                put64(0, ps.affinity_mask ? ps.affinity_mask : (n == 64 ? ~0ull : ((1ull << n) - 1)));
                break;
            }
            case 0x16: data.resize(4); std::memcpy(data.data(), &ps.priority_boost_disabled, 4); break;
            case 0x1D: data.resize(4); std::memcpy(data.data(), &ps.break_on_termination, 4); break;
            case 0x22: data.resize(4); std::memcpy(data.data(), &ps.execute_flags, 4); break;
            case 0x4D: { // ProcessPowerThrottlingState: POWER_THROTTLING_PROCESS_STATE {Version=1, ControlMask, StateMask}
                data.assign(12, 0);
                const uint32_t ver = 1;
                std::memcpy(&data[0], &ver, 4);
                std::memcpy(&data[4], &ps.power_control_mask, 4);
                std::memcpy(&data[8], &ps.power_state_mask, 4);
                break;
            }
            default:
                e.StopSyscall("ProcessInformationClass " + std::to_string(cls) + " not modelled");
                return 0;
        }
        if (len != data.size()) return kStatusInfoLengthMismatch;
        if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
        if (ret_p) e.WriteU32(ret_p, static_cast<uint32_t>(data.size()));
        return status;
    });
    // NtSetInformationProcess(Process, ProcessInformationClass, Buffer, Length). Order of checks as in the kernel:
    // class and Length first (STATUS_INFO_LENGTH_MISMATCH), then the probe of Buffer (STATUS_ACCESS_VIOLATION),
    // then the handle (STATUS_INVALID_HANDLE), then the value (STATUS_INVALID_PARAMETER and friends). The state is
    // kept in State::proc and NtQueryInformationProcess returns it. Not modelled by design: a
    // ProcessInstrumentationCallback is recorded but never invoked on syscall return, and the priority / affinity /
    // power-throttling values do not change how the host schedules the guest.
    ex.RegisterSyscall("NtSetInformationProcess", [self, st](E& e) -> uint32_t {
        const uint64_t cls = e.SyscallArg(1) & 0xFFFFFFFFull, buf = e.SyscallArg(2);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3));
        auto& ps = st->proc;
        if (cls == 15) { // ProcessWorkingSetWatch: InitializeProcessForWsWatch sends no buffer (NULL, 0); any buffer is ignored
            if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
            if (ps.working_set_watch_enabled) return kStatusPortAlreadySet;
            ps.working_set_watch_enabled = true;
            return kStatusSuccess;
        }
        uint32_t want = 0;           // exact Length (0 = special)
        switch (cls) {
            case 0x0C: case 0x16: case 0x1D: case 0x22: want = 4; break;
            case 0x11: want = 1; break;
            case 0x12: want = 2; break;
            case 0x15: want = 8; break;
            case 0x28: want = 0; break;                      // 8 (callback only) or 16 (struct)
            case 0x34: want = 8; break;                      // PROCESS_MITIGATION_POLICY_INFORMATION {Policy, Flags}
            case 0x4D: want = 12; break;
            case 0: case 7: case 0x1E: case 0x1F:           // query-only classes
                return kStatusInvalidInfoClass;
            default:
                if (cls > 0x6D) return kStatusInvalidInfoClass;
                e.StopSyscall("NtSetInformationProcess class " + std::to_string(cls) + " not modelled");
                return 0;
        }
        if (cls == 0x28) { if (len != 8 && len != 16) return kStatusInfoLengthMismatch; }
        else if (len != want) return kStatusInfoLengthMismatch;
        uint8_t in[16] = {};
        if (buf == 0 || !e.ReadMem(buf, in, len)) return kStatusAccessViolation;
        if (!self(e.SyscallArg(0))) return kStatusInvalidHandle;
        auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, in + o, 4); return v; };
        auto u64 = [&](size_t o) { uint64_t v; std::memcpy(&v, in + o, 8); return v; };
        switch (cls) {
            case 0x28: { // Length 8: the callback pointer itself; 16: {Version, Reserved, Callback}
                uint32_t version = 0;
                uint64_t cb;
                if (len == 16) { version = u32(0); cb = u64(8); } else { cb = u64(0); }
                if (version != 0) return kStatusInvalidParameter; // 1 is the WoW64 flavour; no such process here
                // The callback runs in user mode on every syscall return: a kernel-range address is refused.
                if (cb >= 0x0000800000000000ull) return kStatusInvalidParameter;
                ps.instrumentation_version = version;
                ps.instrumentation_callback = cb;
                return kStatusSuccess;
            }
            case 0x0C: ps.default_hard_error_mode = u32(0); return kStatusSuccess;
            case 0x11: ps.alignment_fault_fixup = in[0] ? 1 : 0; return kStatusSuccess;
            case 0x12: { // PROCESS_PRIORITY_CLASS {BOOLEAN Foreground, UCHAR PriorityClass}
                const uint8_t pc = in[1]; // 1 idle, 2 normal, 3 high, 4 realtime, 5 below normal, 6 above normal
                if (pc == 0 || pc > 6) return kStatusInvalidParameter;
                if (pc == 4) return kStatusPrivilegeNotHeld; // needs SeIncreaseBasePriorityPrivilege
                ps.priority_foreground = in[0] ? 1 : 0;
                ps.priority_class = pc;
                return kStatusSuccess;
            }
            case 0x15: { // KAFFINITY: a non-empty subset of the processors the process may use
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                n = std::max(1L, std::min(64L, n));
                const uint64_t sys = n == 64 ? ~0ull : ((1ull << n) - 1);
                const uint64_t m = u64(0);
                if (m == 0 || (m & ~sys) != 0) return kStatusInvalidParameter;
                ps.affinity_mask = m;
                return kStatusSuccess;
            }
            case 0x16: ps.priority_boost_disabled = u32(0) ? 1 : 0; return kStatusSuccess;
            case 0x1D: {
                const uint32_t v = u32(0) ? 1 : 0;
                if (v && !ps.break_on_termination) return kStatusPrivilegeNotHeld; // SeDebugPrivilege: not in this token
                ps.break_on_termination = v;
                return kStatusSuccess;
            }
            case 0x22: { // MEM_EXECUTE_OPTION_*
                const uint32_t f = u32(0);
                if ((f & ~0x7Fu) != 0) return kStatusInvalidParameter;
                if ((f & 0x3) == 0x3) return kStatusInvalidParameter; // DISABLE and ENABLE together
                if (ps.execute_flags & 0x8) return kStatusAccessDenied; // PERMANENT: no further change
                ps.execute_flags = f;
                return kStatusSuccess;
            }
            case 0x34: { // PROCESS_MITIGATION_POLICY_INFORMATION
                const uint32_t policy = u32(0), flags = u32(4);
                if (policy >= 15) return kStatusInvalidParameter; // MaxProcessMitigationPolicy
                if (policy == 0) return kStatusInvalidParameter;  // DEP goes through ProcessExecuteFlags
                if ((ps.mitigation[policy] & 1) && !(flags & 1)) return kStatusAccessDenied; // enabled policies are sticky
                ps.mitigation[policy] = flags;
                return kStatusSuccess;
            }
            case 0x4D: { // POWER_THROTTLING_PROCESS_STATE {Version, ControlMask, StateMask}
                const uint32_t ver = u32(0), ctl = u32(4), state = u32(8);
                if (ver != 1) return kStatusInvalidParameter;
                if ((ctl & ~0x7u) != 0 || (state & ~ctl) != 0) return kStatusInvalidParameter;
                ps.power_control_mask |= ctl;
                ps.power_state_mask = (ps.power_state_mask & ~ctl) | state;
                return kStatusSuccess;
            }
        }
        return kStatusInvalidInfoClass;
    });
    // Thread handle -> thread id (the current thread's pseudo handle, or a handle CreateThread returned).
    X64HybridExecutor* e_cur = &ex;
    auto thread_id = [st, e_cur](uint64_t h) -> uint32_t {
        if (h == kCurrentThreadPseudo) return e_cur->CurrentThreadId();
        auto it = st->handles.find(h);
        return it != st->handles.end() && it->second->kind == State::KObject::Thread ? it->second->thread_id : 0;
    };
    // Settings NtSetInformationThread keeps per thread id (read back by the query).
    struct ThreadSettings { uint64_t win32_start = 0; bool has_win32_start = false; uint32_t ideal = 0; };
    auto tset = std::make_shared<std::unordered_map<uint32_t, ThreadSettings>>();
    // NtSetInformationThread(Thread, ThreadInformationClass, Buffer, Length). ThreadHideFromDebugger (0x11, the
    // anti-debug call AoMRT_s.exe makes from its exception hook's code, wrapper 0x1438c63c2): no buffer, Length 0,
    // STATUS_SUCCESS (there is no debugger to hide from; the state is kept for the query); a Length other than 0 is
    // STATUS_INFO_LENGTH_MISMATCH, as on Windows. Also ThreadQuerySetWin32StartAddress (9, 8 bytes) and
    // ThreadIdealProcessorEx (33, 4 bytes), stored for the query.
    ex.RegisterSyscall("NtSetInformationThread", [st, thread_id, tset](E& e) -> uint32_t {
        const uint64_t cls = e.SyscallArg(1) & 0xFFFFFFFFull, buf = e.SyscallArg(2);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3));
        const uint32_t tid = thread_id(e.SyscallArg(0));
        if (tid == 0) return kStatusInvalidHandle;
        if (cls == 9) {
            if (len != 8) return kStatusInfoLengthMismatch;
            uint64_t v = 0;
            if (!e.ReadU64(buf, v)) return kStatusAccessViolation;
            (*tset)[tid].win32_start = v;
            (*tset)[tid].has_win32_start = true;
            return kStatusSuccess;
        }
        if (cls == 33) {
            if (len != 4) return kStatusInfoLengthMismatch;
            uint32_t v = 0;
            if (!e.ReadU32(buf, v)) return kStatusAccessViolation;
            (*tset)[tid].ideal = v;
            return kStatusSuccess;
        }
        if (cls != 0x11) { e.StopSyscall("ThreadInformationClass " + std::to_string(cls) + " not modelled"); return 0; }
        if (len != 0) return kStatusInfoLengthMismatch;
        if (std::find(st->hidden_threads.begin(), st->hidden_threads.end(), tid) == st->hidden_threads.end()) st->hidden_threads.push_back(tid);
        return kStatusSuccess;
    });
    // NtQueryInformationThread(Thread, ThreadInformationClass, Buffer, Length, PULONG ReturnLength). Length must be the
    // class's exact size (else STATUS_INFO_LENGTH_MISMATCH with the size in *ReturnLength). Classes: 0 ThreadBasicInformation
    // (48 bytes), 1 ThreadTimes (32), 9 ThreadQuerySetWin32StartAddress (8), 16 ThreadIsIoPending (4), 17
    // ThreadHideFromDebugger (1), 18 ThreadBreakOnTermination (4), 33 ThreadIdealProcessorEx (4).
    const uint64_t process_start_ft = (static_cast<uint64_t>(std::time(nullptr)) + 11644473600ull) * 10000000ull;
    ex.RegisterSyscall("NtQueryInformationThread", [st, tset, process_start_ft](E& e) -> uint32_t {
        const uint64_t h = e.SyscallArg(0), cls = e.SyscallArg(1) & 0xFFFFFFFFull, out = e.SyscallArg(2), ret_p = e.SyscallArg(4);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3));
        X64Thread* t = nullptr;
        if (h == kCurrentThreadPseudo) {
            t = &e.CurrentThread();
        } else {
            auto it = st->handles.find(h);
            if (it == st->handles.end() || it->second->kind != State::KObject::Thread) return kStatusInvalidHandle;
            t = e.FindThread(it->second->thread_id);
            if (!t) return kStatusInvalidHandle;
        }
        uint32_t need = 0;
        switch (cls) {
            case 0: need = 48; break;
            case 1: need = 32; break;
            case 9: need = 8; break;
            case 16: case 18: case 33: need = 4; break;
            case 17: need = 1; break;
            default: e.StopSyscall("ThreadInformationClass " + std::to_string(cls) + " not modelled"); return 0;
        }
        if (len != need) {
            if (ret_p) e.WriteU32(ret_p, need);
            return kStatusInfoLengthMismatch;
        }
        std::vector<uint8_t> data(need, 0);
        auto put64 = [&](size_t o, uint64_t v) { std::memcpy(&data[o], &v, 8); };
        auto put32 = [&](size_t o, uint32_t v) { std::memcpy(&data[o], &v, 4); };
        const bool alive = t->state != X64Thread::State::Finished;
        switch (cls) {
            case 0: { // THREAD_BASIC_INFORMATION
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                n = std::max(1L, std::min(64L, n));
                put32(0x00, alive ? 0x103u : t->exit_code);                                    // ExitStatus
                put64(0x08, t->teb);                                                          // TebBaseAddress
                put64(0x10, X64HybridExecutor::kGuestProcessId);                              // ClientId.UniqueProcess
                put64(0x18, t->id);                                                           // ClientId.UniqueThread
                put64(0x20, st->proc.affinity_mask ? st->proc.affinity_mask : (n == 64 ? ~0ull : ((1ull << n) - 1)));
                put32(0x28, 8);                                                               // Priority
                put32(0x2C, 8);                                                               // BasePriority
                break;
            }
            case 1: { // KERNEL_USER_TIMES: virtual clock (100 steps = 1 us = 10 FILETIME ticks)
                const uint64_t user = t->steps / 100 * 10;
                put64(0x00, process_start_ft);
                put64(0x08, alive ? 0 : process_start_ft + user);
                put64(0x10, 0);
                put64(0x18, user);
                break;
            }
            case 9: {
                auto it = tset->find(t->id);
                put64(0, it != tset->end() && it->second.has_win32_start ? it->second.win32_start : t->start);
                break;
            }
            case 17: data[0] = std::find(st->hidden_threads.begin(), st->hidden_threads.end(), t->id) != st->hidden_threads.end() ? 1 : 0; break;
            case 33: {
                auto it = tset->find(t->id);
                put32(0, it != tset->end() ? it->second.ideal : 0); // {Group:16, Number:8, Reserved:8}
                break;
            }
            default: break; // 16, 18: ULONG 0
        }
        if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
        if (ret_p && !e.WriteU32(ret_p, need)) return kStatusAccessViolation;
        return kStatusSuccess;
    });
    // NtQuerySystemInformation(SystemInformationClass, Buffer, Length, PULONG ReturnLength)
    ex.RegisterSyscall("NtQuerySystemInformation", [st](E& e) -> uint32_t {
        const uint64_t cls = e.SyscallArg(0) & 0xFFFFFFFFull, out = e.SyscallArg(1), ret_p = e.SyscallArg(3);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(2));
        std::vector<uint8_t> data;
        switch (cls) {
            case 5: data = SystemProcessInformation(*st, e, out); break; // SystemProcessInformation
            case 35: // SystemKernelDebuggerInformation: { DebuggerEnabled=0, DebuggerNotPresent=1 }
                data = {0, 1};
                break;
            case 11: { // SystemModuleInformation: RTL_PROCESS_MODULES, 296-byte RTL_PROCESS_MODULE_INFORMATION entries
                struct Mod { uint64_t base; uint32_t size; uint32_t flags; const char* path; };
                static const Mod mods[] = {
                    {0xFFFFF80000000000ull + 0x3C00000, 0xAF2000, 0x08004000, "\\SystemRoot\\system32\\ntoskrnl.exe"},
                    {0xFFFFF80000000000ull + 0x4000000, 0x41000, 0x08004000, "\\SystemRoot\\system32\\hal.dll"},
                    {0xFFFFF80000000000ull + 0x4400000, 0xA000, 0x08004000, "\\SystemRoot\\system32\\kd.dll"},
                    {0xFFFFF80000000000ull + 0x4800000, 0x7000, 0x08004000, "\\SystemRoot\\system32\\mcupdate_GenuineIntel.dll"},
                    {0xFFFFF80000000000ull + 0x4C00000, 0x56000, 0x08004000, "\\SystemRoot\\system32\\drivers\\CLFS.SYS"},
                    {0xFFFFF80000000000ull + 0x5000000, 0x1D000, 0x08004000, "\\SystemRoot\\System32\\drivers\\tm.sys"},
                    {0xFFFFF80000000000ull + 0x5400000, 0x16000, 0x08004000, "\\SystemRoot\\system32\\PSHED.dll"},
                    {0xFFFFF80000000000ull + 0x5800000, 0x9000, 0x08004000, "\\SystemRoot\\system32\\BOOTVID.dll"},
                    {0xFFFFF80000000000ull + 0x5C00000, 0x6E000, 0x08004000, "\\SystemRoot\\system32\\drivers\\FLTMGR.SYS"},
                    {0xFFFFF80000000000ull + 0x6000000, 0x4A000, 0x08004000, "\\SystemRoot\\System32\\drivers\\msrpc.sys"},
                    {0xFFFFF80000000000ull + 0x6400000, 0x2B000, 0x08004000, "\\SystemRoot\\System32\\drivers\\ksecdd.sys"},
                    {0xFFFFF80000000000ull + 0x6800000, 0x120000, 0x08004000, "\\SystemRoot\\system32\\CI.dll"},
                    {0xFFFFF80000000000ull + 0x6C00000, 0xB0000, 0x08004000, "\\SystemRoot\\System32\\drivers\\Wdf01000.sys"},
                    {0xFFFFF80000000000ull + 0x7000000, 0xB7000, 0x08004000, "\\SystemRoot\\System32\\drivers\\acpi.sys"},
                    {0xFFFFF80000000000ull + 0x7400000, 0x9D000, 0x08004000, "\\SystemRoot\\System32\\drivers\\pci.sys"},
                    {0xFFFFF80000000000ull + 0x7800000, 0x18000, 0x08004000, "\\SystemRoot\\System32\\drivers\\volmgr.sys"},
                    {0xFFFFF80000000000ull + 0x7C00000, 0x2A0000, 0x08004000, "\\SystemRoot\\System32\\drivers\\ntfs.sys"},
                    {0xFFFFF80000000000ull + 0x8000000, 0x3A0000, 0x08004000, "\\SystemRoot\\System32\\drivers\\tcpip.sys"},
                    {0xFFFFF80000000000ull + 0x8400000, 0x130000, 0x08004000, "\\SystemRoot\\System32\\drivers\\ndis.sys"},
                    {0xFFFFF80000000000ull + 0x8800000, 0x70000, 0x08004000, "\\SystemRoot\\System32\\drivers\\storport.sys"},
                    {0xFFFFF80000000000ull + 0x8C00000, 0x1E000, 0x08004000, "\\SystemRoot\\System32\\drivers\\disk.sys"},
                    {0xFFFFF80000000000ull + 0x9000000, 0x2D0000, 0x08004000, "\\SystemRoot\\System32\\drivers\\dxgkrnl.sys"},
                    {0xFFFFF80000000000ull + 0x9400000, 0x40000, 0x08004000, "\\SystemRoot\\system32\\win32k.sys"},
                    {0xFFFFF80000000000ull + 0x9800000, 0x1A0000, 0x08004000, "\\SystemRoot\\system32\\win32kbase.sys"},
                    {0xFFFFF80000000000ull + 0x9C00000, 0x3C0000, 0x08004000, "\\SystemRoot\\system32\\win32kfull.sys"},
                };
                constexpr size_t kEntry = 296, kCount = sizeof(mods) / sizeof(mods[0]);
                data.assign(8 + kCount * kEntry, 0);
                const uint32_t n = static_cast<uint32_t>(kCount);
                std::memcpy(&data[0], &n, 4);
                for (size_t i = 0; i < kCount; ++i) {
                    uint8_t* m = &data[8 + i * kEntry];
                    const uint64_t base = mods[i].base;
                    std::memcpy(m + 0x10, &base, 8);
                    std::memcpy(m + 0x18, &mods[i].size, 4);
                    std::memcpy(m + 0x1C, &mods[i].flags, 4);
                    const uint16_t order = static_cast<uint16_t>(i), one = 1;
                    const std::string path = mods[i].path;
                    const uint16_t off = static_cast<uint16_t>(path.rfind('\\') + 1);
                    std::memcpy(m + 0x20, &order, 2);
                    std::memcpy(m + 0x22, &order, 2);
                    std::memcpy(m + 0x24, &one, 2);
                    std::memcpy(m + 0x26, &off, 2);
                    std::memcpy(m + 0x28, path.c_str(), path.size());
                }
                if (len < data.size()) { // Windows still fills NumberOfModules when 4 bytes fit
                    if (ret_p) e.WriteU32(ret_p, static_cast<uint32_t>(data.size()));
                    if (out && len >= 4 && !e.WriteMem(out, &n, 4)) return kStatusAccessViolation;
                    return kStatusInfoLengthMismatch;
                }
                break;
            }
            case 149: // SystemKernelDebuggerInformationEx: { DebuggerAllowed, DebuggerEnabled, DebuggerPresent } = 0
                data = {0, 0, 0};
                break;
            case 90: { // SystemBootEnvironmentInformation (32 bytes)
                data.assign(32, 0);
                struct statfs sfs {};
                if (::statfs("/", &sfs) != 0) { sfs.f_fsid.val[0] = 0x1a2b3c4d; sfs.f_fsid.val[1] = 0x5e6f7081; }
                const uint32_t a = static_cast<uint32_t>(sfs.f_fsid.val[0]);
                const uint32_t b = static_cast<uint32_t>(sfs.f_fsid.val[1]);
                std::memcpy(&data[0], &a, 4);
                std::memcpy(&data[4], &b, 4);
                std::memcpy(&data[8], &a, 4);
                std::memcpy(&data[12], &b, 4);
                const uint32_t fw_uefi = 2; // FirmwareTypeUefi
                std::memcpy(&data[16], &fw_uefi, 4);
                break;
            }
            case 103: { // SystemCodeIntegrityInformation (8 bytes)
                data.assign(8, 0);
                const uint32_t sz = 8, opts = 1; // CODEINTEGRITY_OPTION_ENABLED
                std::memcpy(&data[0], &sz, 4);
                std::memcpy(&data[4], &opts, 4);
                break;
            }
            case 16:   // SystemHandleInformation: { ULONG n; pad; 24-byte entries }
            case 64: { // SystemExtendedHandleInformation: { ULONG_PTR n; reserved; 40-byte entries }
                struct Row { uint64_t handle; uint64_t object; uint32_t access; uint32_t attrs; uint16_t type; };
                std::vector<Row> rows;
                auto type_of = [](State::KObject::Kind k) -> uint16_t { // NT object type indexes (Windows 10 x64)
                    switch (k) {
                        case State::KObject::Directory: return 3;
                        case State::KObject::Token: return 5;
                        case State::KObject::Process: case State::KObject::ChildProcess: return 7;
                        case State::KObject::Thread: return 8;
                        case State::KObject::Event: return 16;
                        case State::KObject::Mutex: return 17;
                        case State::KObject::Semaphore: return 19;
                        case State::KObject::PowerRequest: return 35;
                        case State::KObject::Section: return 42;
                        default: return 37; // File, Volume, FileFind: a File object
                    }
                };
                auto access_of = [](const State::KObject& o) -> uint32_t {
                    switch (o.kind) {
                        case State::KObject::Event: case State::KObject::Semaphore: return 0x1F0003;
                        case State::KObject::Mutex: return 0x1F0001;
                        case State::KObject::Thread: case State::KObject::Process: return 0x1FFFFF;
                        case State::KObject::Section: return 0x000F001F;
                        case State::KObject::Token: return 0x000F01FF;
                        case State::KObject::Directory: return 0x000F000F;
                        case State::KObject::PowerRequest: return 0x1F0003;
                        default: return o.file_access ? o.file_access : 0x0012019F;
                    }
                };
                // Object address: one per kernel object (the lowest handle that reaches it), deterministic.
                std::unordered_map<const State::KObject*, uint64_t> first;
                for (const auto& [h, o] : st->handles) {
                    auto it = first.find(o.get());
                    if (it == first.end() || h < it->second) first[o.get()] = h;
                }
                for (const auto& [h, o] : st->handles) {
                    if (o->kind == State::KObject::VolumeFind) continue; // user-mode find context, no kernel handle
                    auto fl = st->handle_flags.find(h);
                    const uint32_t f = fl == st->handle_flags.end() ? 0 : fl->second;
                    rows.push_back({h, 0xFFFFFA8000000000ull + (first[o.get()] >> 2) * 0x100, access_of(*o),
                                    ((f & 1) ? 2u : 0u) | ((f & 2) ? 1u : 0u), type_of(o->kind)});
                }
                for (uint64_t h : RegListOpenKeyHandles())
                    rows.push_back({h, 0xFFFFFA8000000000ull + (h >> 2) * 0x100, 0x20019, 0, 44});
                std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.handle < b.handle; });
                const bool ext = cls == 64;
                const size_t hdr = ext ? 16 : 8, entry = ext ? 40 : 24;
                data.assign(hdr + rows.size() * entry, 0);
                const uint64_t n = rows.size();
                std::memcpy(&data[0], &n, ext ? 8 : 4);
                const uint64_t pid = X64HybridExecutor::kGuestProcessId;
                for (size_t i = 0; i < rows.size(); ++i) {
                    uint8_t* m = &data[hdr + i * entry];
                    const Row& r = rows[i];
                    if (ext) {
                        std::memcpy(m + 0x00, &r.object, 8);
                        std::memcpy(m + 0x08, &pid, 8);
                        std::memcpy(m + 0x10, &r.handle, 8);
                        std::memcpy(m + 0x18, &r.access, 4);
                        std::memcpy(m + 0x1E, &r.type, 2);
                        std::memcpy(m + 0x20, &r.attrs, 4);
                    } else {
                        const uint16_t p16 = static_cast<uint16_t>(pid), h16 = static_cast<uint16_t>(r.handle);
                        std::memcpy(m + 0x00, &p16, 2);
                        m[4] = static_cast<uint8_t>(r.type);
                        m[5] = static_cast<uint8_t>(r.attrs);
                        std::memcpy(m + 0x06, &h16, 2);
                        std::memcpy(m + 0x08, &r.object, 8);
                        std::memcpy(m + 0x10, &r.access, 4);
                    }
                }
                if (len < data.size() || out == 0) { // Windows still fills NumberOfHandles when it fits
                    if (ret_p) e.WriteU32(ret_p, static_cast<uint32_t>(data.size()));
                    if (out && len >= (ext ? 8u : 4u) && !e.WriteMem(out, data.data(), ext ? 8 : 4)) return kStatusAccessViolation;
                    return kStatusInfoLengthMismatch;
                }
                break;
            }
            default:
                e.StopSyscall("SystemInformationClass " + std::to_string(cls) + " not modelled");
                return 0;
        }
        if (ret_p) e.WriteU32(ret_p, static_cast<uint32_t>(data.size()));
        if (len < data.size()) return kStatusInfoLengthMismatch;
        return e.WriteMem(out, data.data(), data.size()) ? kStatusSuccess : kStatusAccessViolation;
    });
}


// ---- NT file I/O (ntdll Rtl path helpers + file syscalls) ----
// Files are host files reached through State::paths (the same translation the Win32 file shims
// use), opened read-only: an access that would write, or a disposition that would create or
// overwrite, never reaches the host. File handles live in State::handles with every other kernel
// object, so NtClose and CloseHandle both close them.

constexpr uint32_t kStatusInvalidDeviceRequest = 0xC0000010;
constexpr uint32_t kStatusEndOfFile = 0xC0000011;
constexpr uint32_t kStatusObjectTypeMismatch = 0xC0000024;
constexpr uint32_t kStatusObjectNameInvalid = 0xC0000033;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034;
constexpr uint32_t kStatusObjectNameCollision = 0xC0000035;
constexpr uint32_t kStatusObjectPathNotFound = 0xC000003A;
constexpr uint32_t kStatusObjectPathSyntaxBad = 0xC000003B;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BA;
constexpr uint32_t kStatusNotADirectory = 0xC0000103;
constexpr uint32_t kStatusNameTooLong = 0xC0000106;

// ACCESS_MASK bits (winnt.h) and the file object's generic mapping.
constexpr uint32_t kFileReadData = 0x0001;
constexpr uint32_t kSynchronize = 0x00100000;
constexpr uint32_t kMaximumAllowed = 0x02000000;
constexpr uint32_t kAccessSystemSecurity = 0x01000000;
constexpr uint32_t kFileGenericRead = 0x120089, kFileGenericWrite = 0x120116, kFileGenericExecute = 0x1200A0,
                   kFileAllAccess = 0x1F01FF;
// FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_DELETE_CHILD | FILE_WRITE_ATTRIBUTES |
// DELETE | WRITE_DAC | WRITE_OWNER
constexpr uint32_t kFileWriteRights = 0x2 | 0x4 | 0x10 | 0x40 | 0x100 | 0x10000 | 0x40000 | 0x80000;

uint32_t MapFileAccess(uint32_t access) {
    uint32_t m = access & 0x00FFFFFFu;
    if (access & 0x80000000u) m |= kFileGenericRead;
    if (access & 0x40000000u) m |= kFileGenericWrite;
    if (access & 0x20000000u) m |= kFileGenericExecute;
    if (access & 0x10000000u) m |= kFileAllAccess;
    // MAXIMUM_ALLOWED on a file the caller may only read (the guest's view of every host file).
    if (access & kMaximumAllowed) m = (m & ~kMaximumAllowed) | kFileGenericRead | kFileGenericExecute;
    return m;
}

uint32_t LookupStatus(const GuestFileLookup& f) {
    switch (f.status) {
        case GuestFileLookup::Found:
        case GuestFileLookup::VolumeDevice: return kStatusSuccess;
        case GuestFileLookup::NameNotFound: return kStatusObjectNameNotFound;
        case GuestFileLookup::PathNotFound: return kStatusObjectPathNotFound;
        case GuestFileLookup::NameInvalid: return kStatusObjectNameInvalid;
        case GuestFileLookup::PathSyntaxBad: return kStatusObjectPathSyntaxBad;
        case GuestFileLookup::NotModelled: break;
    }
    return 0;
}

std::u16string ReadWN(const X64HybridExecutor& ex, uint64_t va, size_t chars) {
    std::u16string s(chars, u'\0');
    if (chars != 0 && !ex.ReadMem(va, &s[0], 2 * chars)) return std::u16string();
    return s;
}

bool WriteIoStatus(X64HybridExecutor& ex, uint64_t iosb, uint32_t status, uint64_t information) {
    return ex.WriteU32(iosb, status) && ex.WriteU64(iosb + 8, information);
}

void RegisterNtFileIo(X64HybridExecutor& ex, const std::shared_ptr<State>& st) {
    using E = X64HybridExecutor;
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) {
        ex.AddLoaderExport("ntdll.dll", name); // found by code that walks ntdll's export directory
        ex.RegisterImport(name, std::move(h));
    };

    // RtlDosPathNameToNtPathName_U(PCWSTR DosFileName, PUNICODE_STRING NtFileName, PWSTR* FilePart,
    //                              PRTL_RELATIVE_NAME_U RelativeName)
    // NtFileName->Buffer comes from the process heap (RtlFreeUnicodeString / RtlFreeHeap release it).
    // RelativeName is returned empty (no ContainingDirectory): the full NT name is always usable.
    auto dos_to_nt = [st](E& e) -> uint32_t {
        const uint64_t dos_p = e.Arg(0), out = e.Arg(1), part_p = e.Arg(2), rel_p = e.Arg(3);
        if (dos_p == 0 || out == 0) return kStatusObjectNameInvalid;
        const std::u16string dos = ReadW(e, dos_p, 0x8000);
        std::string nt;
        size_t part = std::string::npos;
        if (!DosPathToNtPath(st->current_dir, Utf16ToUtf8(dos), nt, &part)) return kStatusObjectNameInvalid;
        const std::u16string w = Utf8ToUtf16(nt);
        if (2 * w.size() + 2 > 0xFFFE) return kStatusNameTooLong;
        const uint64_t buf = AllocWString(e, w);
        if (buf == 0) return kStatusNoMemory;
        const uint16_t len = static_cast<uint16_t>(2 * w.size()), max = static_cast<uint16_t>(len + 2);
        if (!e.WriteMem(out, &len, 2) || !e.WriteMem(out + 2, &max, 2) || !e.WriteU32(out + 4, 0) || !e.WriteU64(out + 8, buf))
            return kStatusAccessViolation;
        if (part_p) e.WriteU64(part_p, part == std::string::npos ? 0 : buf + 2 * part);
        if (rel_p) GuestFill(e, rel_p, 0, 32); // RTL_RELATIVE_NAME_U: RelativeName, ContainingDirectory, CurDirRef
        return kStatusSuccess;
    };
    reg("RtlDosPathNameToNtPathName_U", [dos_to_nt](X64CpuState& cpu, E& e) {
        Ret(cpu, dos_to_nt(e) == kStatusSuccess ? 1 : 0); // BOOLEAN
        return true;
    });
    reg("RtlDosPathNameToNtPathName_U_WithStatus", [dos_to_nt](X64CpuState& cpu, E& e) {
        Ret(cpu, dos_to_nt(e));
        return true;
    });
    // RtlInitUnicodeString(PUNICODE_STRING Destination, PCWSTR Source): no copy, Length capped at
    // 0xFFFC bytes.
    reg("RtlInitUnicodeString", [](X64CpuState&, E& e) {
        const uint64_t dst = e.Arg(0), src = e.Arg(1);
        uint16_t len = 0, max = 0;
        if (src) {
            const size_t n = ReadW(e, src, 0x7FFF).size();
            len = static_cast<uint16_t>(std::min<size_t>(2 * n, 0xFFFC));
            max = static_cast<uint16_t>(len + 2);
        }
        return e.WriteMem(dst, &len, 2) && e.WriteMem(dst + 2, &max, 2) && e.WriteU64(dst + 8, src);
    });
    // RtlFreeUnicodeString(PUNICODE_STRING): frees Buffer on the process heap and zeroes the string.
    reg("RtlFreeUnicodeString", [](X64CpuState&, E& e) {
        const uint64_t us = e.Arg(0);
        uint64_t buf = 0;
        if (!e.ReadU64(us + 8, buf)) return false;
        if (buf != 0) {
            e.HeapFree(buf);
            GuestFill(e, us, 0, 16);
        }
        return true;
    });

    // Shared by NtCreateFile and NtOpenFile.
    auto open_file = [st](E& e, uint64_t handle_p, uint32_t access, uint64_t oa, uint64_t iosb, uint32_t share,
                          uint32_t disposition, uint32_t options) -> uint32_t {
        (void)share; // one process: no other opener can conflict
        uint32_t oa_len = 0;
        uint64_t root = 0, name_p = 0;
        if (oa == 0 || !e.ReadU32(oa, oa_len) || !e.ReadU64(oa + 8, root) || !e.ReadU64(oa + 0x10, name_p))
            return kStatusAccessViolation;
        if (oa_len != 0x30) return kStatusInvalidParameter;
        if (root != 0) { e.StopSyscall("opens relative to a RootDirectory handle are not modelled"); return 0; }
        if (name_p == 0) { e.StopSyscall("OBJECT_ATTRIBUTES without an ObjectName not modelled"); return 0; }
        uint16_t name_len = 0;
        uint64_t name_buf = 0;
        if (!e.ReadMem(name_p, &name_len, 2) || !e.ReadU64(name_p + 8, name_buf)) return kStatusAccessViolation;
        if (name_len & 1) return kStatusObjectNameInvalid;
        const std::string nt = Utf16ToUtf8(ReadWN(e, name_buf, name_len / 2));
        if ((options & 0x1) && (options & 0x40)) return kStatusInvalidParameter; // DIRECTORY_FILE + NON_DIRECTORY_FILE
        if (options & (0x1000 | 0x2000)) { // FILE_DELETE_ON_CLOSE / FILE_OPEN_BY_FILE_ID
            e.StopSyscall("CreateOptions " + Hex(options) + " not modelled");
            return 0;
        }
        const bool synchronous = (options & 0x30) != 0; // FILE_SYNCHRONOUS_IO_ALERT / _NONALERT
        if (synchronous && !(access & kSynchronize) && !(access & 0x10000000u)) return kStatusInvalidParameter;
        if (access & kAccessSystemSecurity) { e.StopSyscall("ACCESS_SYSTEM_SECURITY not modelled"); return 0; }
        if (disposition > 5) return kStatusInvalidParameter;
        const GuestFileLookup f = st->paths.FromNt(nt);
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] NtCreateFile \"%s\" -> \"%s\" status %d (access %#x, disposition %u, options %#x)\n", nt.c_str(),
                         f.host.c_str(), static_cast<int>(f.status), access, disposition, options);
        if (f.status == GuestFileLookup::NotModelled) { e.StopSyscall(f.why + " not modelled (" + nt + ")"); return 0; }
        if (f.status == GuestFileLookup::VolumeDevice) {
            if (disposition == 2) return kStatusObjectNameCollision;
            const uint32_t granted = MapFileAccess(access);
            if ((granted & kFileWriteRights) || disposition == 0 || disposition == 4 || disposition == 5) return kStatusAccessDenied;
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Volume;
            o->file_info = f;
            o->file_access = granted;
            o->file_synchronous = synchronous;
            const uint64_t h = st->NewHandle(o);
            if (!e.WriteU64(handle_p, h)) { st->handles.erase(h); return kStatusAccessViolation; }
            if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, 1); // FILE_OPENED
            return kStatusSuccess;
        }
        if (f.status != GuestFileLookup::Found) {
            if (f.status == GuestFileLookup::NameNotFound && !f.absent_device && disposition != 1 && disposition != 4) {
                // Named NTFS alternate data streams (e.g. AoMRT_s.exe:4) cannot be created on the read-only host view;
                // Windows denies creation under Program Files for standard users (STATUS_ACCESS_DENIED).
                if (f.ads) {
                    static const bool at_trace = std::getenv("MACKY_AT_TRACE") != nullptr;
                    if (at_trace) {
                        std::fprintf(stderr, "[at_trace] tid=0x%x NtCreateFile ADS path=%s disp=%u access=0x%x -> STATUS_ACCESS_DENIED\n",
                                     e.CurrentThreadId(), nt.c_str(), disposition, access);
                        std::fflush(stderr);
                    }
                    return kStatusAccessDenied;
                }
                // FILE_SUPERSEDE / FILE_CREATE / FILE_OPEN_IF / FILE_OVERWRITE_IF would create it.
                e.StopSyscall("creating " + nt + " not modelled (the host view is read-only; disposition " +
                              std::to_string(disposition) + ", access " + Hex(access) + ", options " + Hex(options) + ")");
                return 0;
            }
            return LookupStatus(f);
        }
        const bool dir = f.IsDirectory();
        if (f.trailing_separator && !dir) return kStatusObjectNameInvalid;
        if (disposition == 2) return kStatusObjectNameCollision; // FILE_CREATE on an existing name
        const uint32_t granted = MapFileAccess(access);
        // Writing, or replacing the contents (SUPERSEDE / OVERWRITE / OVERWRITE_IF), is denied.
        if ((granted & kFileWriteRights) || disposition == 0 || disposition == 4 || disposition == 5) return kStatusAccessDenied;
        if ((options & 0x1) && !dir) return kStatusNotADirectory;
        if ((options & 0x40) && dir) return kStatusFileIsADirectory;
        auto hf = std::make_shared<State::HostFile>();
        hf->fd = ::open(f.host.c_str(), O_RDONLY);
        if (hf->fd < 0) return errno == EACCES ? kStatusAccessDenied : kStatusObjectNameNotFound;
        Win32Vfs::NoteFileOpened();
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::File;
        o->file = hf;
        o->file_info = f;
        o->file_access = granted;
        o->file_synchronous = synchronous;
        const uint64_t h = st->NewHandle(o);
        if (!e.WriteU64(handle_p, h)) { st->handles.erase(h); return kStatusAccessViolation; }
        if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, 1); // FILE_OPENED
        return kStatusSuccess;
    };
    // NtCreateFile(PHANDLE, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize,
    //              FileAttributes, ShareAccess, CreateDisposition, CreateOptions, EaBuffer, EaLength)
    ex.RegisterSyscall("NtCreateFile", [open_file](E& e) -> uint32_t {
        if (e.SyscallArg(9) != 0 && e.SyscallArg(10) != 0) { e.StopSyscall("extended attributes (EaBuffer) not modelled"); return 0; }
        return open_file(e, e.SyscallArg(0), static_cast<uint32_t>(e.SyscallArg(1)), e.SyscallArg(2), e.SyscallArg(3),
                         static_cast<uint32_t>(e.SyscallArg(6)), static_cast<uint32_t>(e.SyscallArg(7)),
                         static_cast<uint32_t>(e.SyscallArg(8)));
    });
    // NtOpenFile(PHANDLE, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions)
    ex.RegisterSyscall("NtOpenFile", [open_file](E& e) -> uint32_t {
        return open_file(e, e.SyscallArg(0), static_cast<uint32_t>(e.SyscallArg(1)), e.SyscallArg(2), e.SyscallArg(3),
                         static_cast<uint32_t>(e.SyscallArg(4)), 1 /* FILE_OPEN */, static_cast<uint32_t>(e.SyscallArg(5)));
    });

    // The file object behind a handle: STATUS_INVALID_HANDLE when there is none, and
    // STATUS_OBJECT_TYPE_MISMATCH for another kind of object.
    auto get_file = [st](uint64_t h, uint32_t& status) -> std::shared_ptr<State::KObject> {
        auto it = st->handles.find(h);
        if (it == st->handles.end()) { status = kStatusInvalidHandle; return nullptr; }
        if (it->second->kind != State::KObject::File) { status = kStatusObjectTypeMismatch; return nullptr; }
        status = kStatusSuccess;
        return it->second;
    };

    // NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length,
    //            PLARGE_INTEGER ByteOffset, PULONG Key)
    // Completes synchronously. On a synchronous handle a missing ByteOffset, or
    // FILE_USE_FILE_POINTER_POSITION, reads at the current position, which then advances.
    ex.RegisterSyscall("NtReadFile", [get_file](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get_file(e.SyscallArg(0), status);
        if (!o) return status;
        if (e.SyscallArg(1) != 0 || e.SyscallArg(2) != 0) {
            e.StopSyscall("NtReadFile with an Event or an APC routine not modelled");
            return 0;
        }
        const uint64_t iosb = e.SyscallArg(4), buf = e.SyscallArg(5), off_p = e.SyscallArg(7);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(6));
        if (!(o->file_access & kFileReadData)) return kStatusAccessDenied;
        if (o->file_info.IsDirectory()) return kStatusInvalidDeviceRequest;
        uint64_t offset = o->file_position;
        bool use_position = o->file_synchronous;
        if (off_p != 0) {
            uint64_t v = 0;
            if (!e.ReadU64(off_p, v)) return kStatusAccessViolation;
            if (v == 0xFFFFFFFFFFFFFFFEull) { // FILE_USE_FILE_POINTER_POSITION
                if (!o->file_synchronous) return kStatusInvalidParameter;
            } else {
                if (static_cast<int64_t>(v) < 0) return kStatusInvalidParameter;
                offset = v;
                use_position = o->file_synchronous;
            }
        } else if (!o->file_synchronous) {
            return kStatusInvalidParameter; // an asynchronous handle has no position
        }
        if (len != 0 && !e.Memory().IsMapped(buf, 1)) return kStatusAccessViolation;
        std::vector<uint8_t> data(len);
        uint64_t done = 0;
        while (done < len) {
            const ssize_t n = ::pread(o->file->fd, data.data() + done, len - done, static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            done += static_cast<uint64_t>(n);
        }
        if (len != 0 && done == 0) {
            if (iosb) WriteIoStatus(e, iosb, kStatusEndOfFile, 0);
            return kStatusEndOfFile;
        }
        if (done != 0 && !e.WriteMem(buf, data.data(), static_cast<size_t>(done))) return kStatusAccessViolation;
        if (use_position) o->file_position = offset + done;
        if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, done);
        return kStatusSuccess;
    });

    // NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass)
    ex.RegisterSyscall("NtQueryInformationFile", [get_file](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get_file(e.SyscallArg(0), status);
        if (!o) return status;
        const uint64_t iosb = e.SyscallArg(1), out = e.SyscallArg(2);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3)), cls = static_cast<uint32_t>(e.SyscallArg(4));
        struct stat sb {};
        if (::fstat(o->file->fd, &sb) != 0) sb = o->file_info.st;
        GuestFileLookup now = o->file_info;
        now.st = sb;
        const bool dir = S_ISDIR(sb.st_mode);
        std::vector<uint8_t> data;
        auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
        auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&data[at], &v, 8); };
        switch (cls) {
            case 4: { // FileBasicInformation: 4 FILETIMEs + FileAttributes
                data.assign(40, 0);
                uint64_t t[4];
                now.FileTimes(t);
                for (int k = 0; k < 4; ++k) put64(8 * k, t[k]);
                put32(32, now.Attributes());
                break;
            }
            case 5: { // FileStandardInformation
                data.assign(24, 0);
                const uint64_t size = dir ? 0 : static_cast<uint64_t>(sb.st_size);
                put64(0, (size + 4095) & ~4095ull); // AllocationSize: whole 4 KiB NTFS clusters
                put64(8, size);                     // EndOfFile
                put32(16, 1);                       // NumberOfLinks
                data[20] = 0;                       // DeletePending
                data[21] = dir ? 1 : 0;             // Directory
                break;
            }
            case 14: // FilePositionInformation
                data.assign(8, 0);
                put64(0, o->file_position);
                break;
            default:
                e.StopSyscall("FileInformationClass " + std::to_string(cls) + " not modelled");
                return 0;
        }
        if (len < data.size()) return kStatusInfoLengthMismatch;
        if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
        if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, data.size());
        return kStatusSuccess;
    });

    // Helper: real root volume stats from macOS statfs("/") for volume queries and FSCTLs.
    auto host_volume_stats = []() {
        struct statfs sfs {};
        if (::statfs("/", &sfs) != 0) {
            sfs.f_bsize = 4096;
            sfs.f_blocks = 128ull * 1024 * 1024;
            sfs.f_bfree = 64ull * 1024 * 1024;
            sfs.f_bavail = sfs.f_bfree;
        }
        return sfs;
    };

    // NtQueryVolumeInformationFile(FileHandle, IoStatusBlock, FsInformation, Length, FsInformationClass)
    ex.RegisterSyscall("NtQueryVolumeInformationFile", [st, host_volume_stats](E& e) -> uint32_t {
        const auto it = st->handles.find(e.SyscallArg(0));
        if (it == st->handles.end() ||
            (it->second->kind != State::KObject::File && it->second->kind != State::KObject::Volume))
            return kStatusInvalidHandle;
        const uint64_t iosb = e.SyscallArg(1), out = e.SyscallArg(2);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3)), cls = static_cast<uint32_t>(e.SyscallArg(4));
        const struct statfs sfs = host_volume_stats();
        const uint32_t bsize = sfs.f_bsize ? static_cast<uint32_t>(sfs.f_bsize) : 4096u;
        const uint32_t serial32 = static_cast<uint32_t>(sfs.f_fsid.val[0]) ^ static_cast<uint32_t>(sfs.f_fsid.val[1]);
        std::vector<uint8_t> data;
        auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
        auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&data[at], &v, 8); };
        switch (cls) {
            case 1: { // FileFsVolumeInformation
                const std::u16string label = u"Local Disk";
                data.assign(18 + label.size() * 2, 0);
                put64(0, 132223968000000000ull); // VolumeCreationTime (2020-01-01)
                put32(8, serial32);
                put32(12, static_cast<uint32_t>(label.size() * 2));
                data[16] = 0; // SupportsObjects
                std::memcpy(&data[18], label.data(), label.size() * 2);
                break;
            }
            case 3: { // FileFsSizeInformation
                data.assign(24, 0);
                put64(0, sfs.f_blocks);
                put64(8, sfs.f_bavail);
                put32(16, bsize / 512u ? bsize / 512u : 8u); // SectorsPerAllocationUnit
                put32(20, 512u);                             // BytesPerSector
                break;
            }
            case 4: { // FileFsDeviceInformation
                data.assign(8, 0);
                put32(0, 7u); // FILE_DEVICE_DISK
                put32(4, 0u); // Characteristics
                break;
            }
            case 5: { // FileFsAttributeInformation
                const std::u16string fs = u"NTFS";
                data.assign(12 + fs.size() * 2, 0);
                put32(0, 0x0000001Fu); // case-preserved, unicode, persistent ACLs
                put32(4, 255u);        // MaximumComponentNameLength
                put32(8, static_cast<uint32_t>(fs.size() * 2));
                std::memcpy(&data[12], fs.data(), fs.size() * 2);
                break;
            }
            case 7: { // FileFsFullSizeInformation
                data.assign(32, 0);
                put64(0, sfs.f_blocks);
                put64(8, sfs.f_bavail);
                put64(16, sfs.f_bfree);
                put32(24, bsize / 512u ? bsize / 512u : 8u);
                put32(28, 512u);
                break;
            }
            default:
                e.StopSyscall("FsInformationClass " + std::to_string(cls) + " not modelled");
                return 0;
        }
        if (len < data.size()) return kStatusInfoLengthMismatch;
        if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
        if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, data.size());
        return kStatusSuccess;
    });

    // NtFsControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
    //                 FsControlCode, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength)
    ex.RegisterSyscall("NtFsControlFile", [st, host_volume_stats](E& e) -> uint32_t {
        const auto it = st->handles.find(e.SyscallArg(0));
        if (it == st->handles.end() ||
            (it->second->kind != State::KObject::File && it->second->kind != State::KObject::Volume))
            return kStatusInvalidHandle;
        const uint64_t iosb = e.SyscallArg(4);
        const uint32_t code = static_cast<uint32_t>(e.SyscallArg(5));
        const uint32_t in_len = static_cast<uint32_t>(e.SyscallArg(7));
        const uint64_t out = e.SyscallArg(8);
        const uint32_t out_len = static_cast<uint32_t>(e.SyscallArg(9));
        if (code == 0x00090064u) { // FSCTL_GET_NTFS_VOLUME_DATA
            constexpr size_t kNtfsVolumeDataSize = 96;
            if (out_len < kNtfsVolumeDataSize) return 0xC0000023u; // STATUS_BUFFER_TOO_SMALL
            const struct statfs sfs = host_volume_stats();
            const uint32_t bsize = sfs.f_bsize ? static_cast<uint32_t>(sfs.f_bsize) : 4096u;
            const uint64_t serial64 =
                (static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[1])) << 32) |
                static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[0]));
            std::vector<uint8_t> data(kNtfsVolumeDataSize, 0);
            auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
            auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&data[at], &v, 8); };
            put64(0, serial64 ? serial64 : 0x1A2B3C4D5E6F7081ull); // VolumeSerialNumber
            put64(8, static_cast<uint64_t>(sfs.f_blocks) * (bsize / 512u ? bsize / 512u : 8u)); // NumberSectors
            put64(16, sfs.f_blocks);                               // TotalClusters
            put64(24, sfs.f_bfree);                                // FreeClusters
            put64(32, 0);                                          // TotalReserved
            put32(40, 512u);                                       // BytesPerSector
            put32(44, bsize);                                      // BytesPerCluster
            put32(48, 1024u);                                      // BytesPerFileRecordSegment
            put32(52, 0u);                                         // ClustersPerFileRecordSegment
            put64(56, 16ull * 1024 * 1024);                        // MftValidDataLength
            put64(64, 0xC0000ull);                                 // MftStartLcn
            put64(72, 2ull);                                       // Mft2StartLcn
            put64(80, 0xC0000ull);                                 // MftZoneStart
            put64(88, 0xCC800ull);                                 // MftZoneEnd
            if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
            if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, data.size());
            return kStatusSuccess;
        }
        if (code == 0x000900F4u) { // FSCTL_QUERY_USN_JOURNAL (USN_JOURNAL_DATA_V0 = 56, V1 = 64, V2 = 80)
            if (out_len < 56) return 0xC0000023u; // STATUS_BUFFER_TOO_SMALL
            const size_t n = out_len >= 80 ? 80 : (out_len >= 64 ? 64 : 56);
            const struct statfs sfs = host_volume_stats();
            const uint64_t fsid =
                (static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[1])) << 32) |
                static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[0]));
            // Stable 64-bit UsnJournalID derived from the host volume's f_fsid.
            const uint64_t journal_id = (fsid ^ 0x01D6000000000000ull) ? (fsid ^ 0x01D6000000000000ull)
                                                                       : 0x01D6A1B2C3D4E5F6ull;
            std::vector<uint8_t> data(n, 0);
            auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&data[at], &v, 2); };
            auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&data[at], &v, 8); };
            put64(0, journal_id);               // UsnJournalID
            put64(8, 0);                        // FirstUsn
            put64(16, 0x100000ull);             // NextUsn
            put64(24, 0);                       // LowestValidUsn
            put64(32, 0x7FFFFFFFFFFFFFFFull);   // MaxUsn
            put64(40, 0x2000000ull);            // MaximumSize (32 MiB)
            put64(48, 0x400000ull);             // AllocationDelta (4 MiB)
            if (n >= 64) {
                put16(56, 2);                   // MinSupportedMajorVersion
                put16(58, 3);                   // MaxSupportedMajorVersion
            }
            if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
            if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, data.size());
            return kStatusSuccess;
        }
        e.StopSyscall("NtFsControlFile FsControlCode " + Hex(code) + " (in=" + std::to_string(in_len) +
                      ", out=" + std::to_string(out_len) + ") not modelled");
        return 0;
    });

    // NtDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
    //                       IoControlCode, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength)
    ex.RegisterSyscall("NtDeviceIoControlFile", [st, host_volume_stats](E& e) -> uint32_t {
        const auto it = st->handles.find(e.SyscallArg(0));
        if (it == st->handles.end() ||
            (it->second->kind != State::KObject::File && it->second->kind != State::KObject::Volume))
            return kStatusInvalidHandle;
        const uint64_t iosb = e.SyscallArg(4);
        const uint32_t code = static_cast<uint32_t>(e.SyscallArg(5));
        const uint64_t in = e.SyscallArg(6);
        const uint32_t in_len = static_cast<uint32_t>(e.SyscallArg(7));
        const uint64_t out = e.SyscallArg(8);
        const uint32_t out_len = static_cast<uint32_t>(e.SyscallArg(9));

        if (code == 0x002D1400u) { // IOCTL_STORAGE_QUERY_PROPERTY
            if (in_len < 8 || !in) return kStatusInvalidParameter;
            uint32_t prop_id = 0, query_type = 0;
            if (!e.ReadU32(in, prop_id) || !e.ReadU32(in + 4, query_type)) return kStatusAccessViolation;
            if (query_type == 1) { // PropertyExistsQuery
                if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, 0);
                return kStatusSuccess;
            }
            if (prop_id == 0) { // StorageDeviceProperty -> STORAGE_DEVICE_DESCRIPTOR
                if (out_len < 8 || !out) return 0xC0000023u; // STATUS_BUFFER_TOO_SMALL
                const struct statfs sfs = host_volume_stats();
                const uint64_t fsid =
                    (static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[1])) << 32) |
                    static_cast<uint64_t>(static_cast<uint32_t>(sfs.f_fsid.val[0]));
                char serial_buf[32];
                std::snprintf(serial_buf, sizeof(serial_buf), "APPL%016llX", static_cast<unsigned long long>(fsid));
                const std::string vendor = "Apple";
                const std::string product = "APPLE SSD";
                const std::string rev = "1.0";
                const std::string serial = serial_buf;
                constexpr uint32_t kHdr = 40;
                const uint32_t off_v = kHdr;
                const uint32_t off_p = off_v + static_cast<uint32_t>(vendor.size()) + 1;
                const uint32_t off_r = off_p + static_cast<uint32_t>(product.size()) + 1;
                const uint32_t off_s = off_r + static_cast<uint32_t>(rev.size()) + 1;
                const uint32_t total = off_s + static_cast<uint32_t>(serial.size()) + 1;
                std::vector<uint8_t> data(total, 0);
                auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
                put32(0, kHdr);   // Version
                put32(4, total);  // Size (full size needed, per Windows STORAGE_DESCRIPTOR_HEADER)
                data[8] = 0;      // DeviceType (Direct Access Device)
                data[9] = 0;      // DeviceTypeModifier
                data[10] = 0;     // RemovableMedia
                data[11] = 1;     // CommandQueueing
                put32(12, off_v); // VendorIdOffset
                put32(16, off_p); // ProductIdOffset
                put32(20, off_r); // ProductRevisionOffset
                put32(24, off_s); // SerialNumberOffset
                put32(28, 17u);   // BusTypeNvme
                put32(32, 0u);    // RawPropertiesLength
                std::memcpy(&data[off_v], vendor.c_str(), vendor.size() + 1);
                std::memcpy(&data[off_p], product.c_str(), product.size() + 1);
                std::memcpy(&data[off_r], rev.c_str(), rev.size() + 1);
                std::memcpy(&data[off_s], serial.c_str(), serial.size() + 1);
                const size_t copy_n = std::min<size_t>(out_len, data.size());
                if (!e.WriteMem(out, data.data(), copy_n)) return kStatusAccessViolation;
                if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, copy_n);
                return kStatusSuccess;
            }
            if (prop_id == 1) { // StorageAdapterProperty -> STORAGE_ADAPTER_DESCRIPTOR (32 bytes)
                if (out_len < 8 || !out) return 0xC0000023u;
                std::vector<uint8_t> data(32, 0);
                auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
                put32(0, 32u);
                put32(4, 32u);
                put32(8, 1024u * 1024u); // MaximumTransferLength
                put32(12, 256u);         // MaximumPhysicalPages
                put32(16, 0u);           // AlignmentMask
                data[20] = 0;            // AdapterUsesPio
                data[21] = 0;            // AdapterScansDown
                data[22] = 1;            // CommandQueueing
                data[23] = 1;            // AcceleratedTransfer
                data[24] = 17;           // BusTypeNvme
                const size_t copy_n = std::min<size_t>(out_len, data.size());
                if (!e.WriteMem(out, data.data(), copy_n)) return kStatusAccessViolation;
                if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, copy_n);
                return kStatusSuccess;
            }
        }
        if (code == 0x002D1080u) { // IOCTL_STORAGE_GET_DEVICE_NUMBER (12 bytes)
            if (out_len < 12 || !out) return 0xC0000023u;
            uint32_t d[3] = {7u /* FILE_DEVICE_DISK */, 0u /* Disk 0 */, 3u /* Partition 3 */};
            if (!e.WriteMem(out, d, sizeof(d))) return kStatusAccessViolation;
            if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, sizeof(d));
            return kStatusSuccess;
        }
        if (code == 0x00560000u) { // IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS (32 bytes)
            if (out_len < 32 || !out) return 0xC0000023u;
            const struct statfs sfs = host_volume_stats();
            const uint64_t bsize = sfs.f_bsize ? static_cast<uint64_t>(sfs.f_bsize) : 4096ull;
            std::vector<uint8_t> data(32, 0);
            auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&data[at], &v, 4); };
            auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&data[at], &v, 8); };
            put32(0, 1u);                        // NumberOfDiskExtents
            put32(8, 0u);                        // Extents[0].DiskNumber
            put64(16, 1024ull * 1024ull);        // Extents[0].StartingOffset
            put64(24, sfs.f_blocks * bsize);     // Extents[0].ExtentLength
            if (!e.WriteMem(out, data.data(), data.size())) return kStatusAccessViolation;
            if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, data.size());
            return kStatusSuccess;
        }
        e.StopSyscall("NtDeviceIoControlFile IoControlCode " + Hex(code) + " (in=" + std::to_string(in_len) +
                      ", out=" + std::to_string(out_len) + ") not modelled");
        return 0;
    });

    // NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass)
    ex.RegisterSyscall("NtSetInformationFile", [get_file](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get_file(e.SyscallArg(0), status);
        if (!o) return status;
        const uint64_t iosb = e.SyscallArg(1), in = e.SyscallArg(2);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3)), cls = static_cast<uint32_t>(e.SyscallArg(4));
        if (cls != 14) { e.StopSyscall("FileInformationClass " + std::to_string(cls) + " not modelled"); return 0; }
        if (len < 8) return kStatusInfoLengthMismatch;
        uint64_t pos = 0;
        if (!e.ReadU64(in, pos)) return kStatusAccessViolation;
        if (static_cast<int64_t>(pos) < 0) return kStatusInvalidParameter;
        o->file_position = pos;
        if (iosb) WriteIoStatus(e, iosb, kStatusSuccess, 0);
        return kStatusSuccess;
    });
}


// ---- NT synchronization objects (events, semaphores, mutants) and waits ----
// The objects live in State::handles beside the Win32 shims' (CreateEventW & co.): one table, one
// KObject per object, so an event made with NtCreateEvent is waited on with WaitForSingleObject,
// duplicated with DuplicateHandle and closed with CloseHandle, and the other way round.
//
// Thread model: every guest thread is real, one at a time holds the execution token (MACKY_THREADS=serial). A
// wait that cannot be satisfied now blocks the caller (WaitObjects -> X64HybridExecutor::BlockCurrentThread) until
// another thread signals the object or the timeout passes on the virtual clock. A mutant whose owner thread ends
// is abandoned. No APC is ever queued yet (an alertable wait never returns STATUS_USER_APC: step 4). A wait no
// thread can ever satisfy (every thread blocked, no timeout) stops the run naming the handles.

constexpr uint32_t kStatusTimeout = 0x00000102;
constexpr uint32_t kStatusObjectNameExists = 0x40000000;
constexpr uint32_t kStatusNoYieldPerformed = 0x40000024;
constexpr uint32_t kStatusInvalidParameterMix = 0xC0000030;
constexpr uint32_t kStatusMutantNotOwned = 0xC0000046;
constexpr uint32_t kStatusSemaphoreLimitExceeded = 0xC0000047;
constexpr uint32_t kStatusInvalidParameter1 = 0xC00000EF;
constexpr uint32_t kStatusInvalidParameter3 = 0xC00000F1;

// Returned by a helper after StopSyscall: the caller passes it up and does nothing else (the run
// stops, the value never reaches the guest).
constexpr uint32_t kSyscallStopped = 0xFFFFFFFF;

// OBJECT_ATTRIBUTES.Attributes
constexpr uint32_t kObjCaseInsensitive = 0x40;
constexpr uint32_t kObjOpenIf = 0x80;

// Kernel32 places named objects of an interactive process in its session's directory; "Global\"
// names in \BaseNamedObjects. Every name is kept in that NT form (KObject::name), so Win32 and NT
// callers find each other's objects. The guest runs in session 1.
const char kSessionObjects[] = "\\Sessions\\1\\BaseNamedObjects\\";
const char kGlobalObjects[] = "\\BaseNamedObjects\\";

std::string Win32ObjectName(const std::string& n) {
    if (n.empty()) return n;
    if (n.rfind("Global\\", 0) == 0) return kGlobalObjects + n.substr(7);
    if (n.rfind("Local\\", 0) == 0) return kSessionObjects + n.substr(6);
    return kSessionObjects + n;
}

// The canonical form of an absolute NT object name, or "" when it is outside the two object
// directories modelled (\BaseNamedObjects and \Sessions\<n>\BaseNamedObjects, with their Global /
// Local / Session links).
std::string CanonicalNtObjectName(const std::string& nt) {
    auto strip = [&](const std::string& dir, std::string& rest) {
        if (nt.size() <= dir.size() || nt.compare(0, dir.size(), dir) != 0) return false;
        rest = nt.substr(dir.size());
        return true;
    };
    std::string rest;
    bool session = false;
    if (strip(kGlobalObjects, rest)) {
    } else if (strip(kSessionObjects, rest)) {
        session = true;
    } else {
        return "";
    }
    if (rest.rfind("Global\\", 0) == 0) { rest = rest.substr(7); session = false; }
    else if (rest.rfind("Local\\", 0) == 0) { rest = rest.substr(6); }
    if (rest.empty() || rest.find('\\') != std::string::npos) return "";
    return (session ? kSessionObjects : kGlobalObjects) + rest;
}

bool SameObjectName(const std::string& a, const std::string& b, bool case_insensitive) {
    return case_insensitive ? Lower(a) == Lower(b) : a == b;
}

// The object of any kind that holds `name` (it lives while a handle to it is open).
std::shared_ptr<State::KObject> FindNamedObject(State& st, const std::string& name, bool case_insensitive) {
    if (name.empty()) return nullptr;
    for (auto& [h, o] : st.handles) {
        if (!o->name.empty() && SameObjectName(o->name, name, case_insensitive)) return o;
    }
    return nullptr;
}

// Dispatcher state as thread `tid` sees it. A thread is signaled once it ended; the process never is
// (it runs while anything waits).
bool IsSignaledFor(const State::KObject& o, uint32_t tid) {
    switch (o.kind) {
        case State::KObject::Event: return o.signaled;
        case State::KObject::Semaphore: return o.count > 0;
        case State::KObject::Mutex: return o.owner == 0 || o.owner == tid;
        case State::KObject::Thread: return o.signaled;
        case State::KObject::ChildProcess: return o.child->Finished();
        default: return false;
    }
}

// The side effect of a satisfied wait (auto-reset events reset, semaphores count down, mutants
// are acquired or their recursion grows). True when it took a mutex its last owner abandoned.
bool SatisfyWait(State::KObject& o, uint32_t tid) {
    switch (o.kind) {
        case State::KObject::Event:
            if (!o.manual_reset) o.signaled = false;
            break;
        case State::KObject::Semaphore: --o.count; break;
        case State::KObject::Mutex: {
            o.owner = tid;
            ++o.recursion;
            o.signaled = false;
            const bool abandoned = o.abandoned;
            o.abandoned = false;
            return abandoned;
        }
        default: break;
    }
    return false;
}

// The wait of NtWaitForSingleObject / NtWaitForMultipleObjects and of kernel32's WaitFor*: `objs[i]` null stands for
// a pseudo handle (the current process or thread, never signaled while it waits). WaitAny takes the first signaled
// object (lowest index); WaitAll takes them all at once or none. The calling guest thread really blocks
// (X64HybridExecutor::BlockCurrentThread: the token goes to another thread, and the condition is checked again, in
// creation order, whenever the scheduler considers this thread). `status` gets STATUS_WAIT_0 + i,
// STATUS_ABANDONED_WAIT_0 (0x80) + i or STATUS_TIMEOUT (0x102), which match WAIT_OBJECT_0 / WAIT_ABANDONED / WAIT_TIMEOUT.
// Per-executor hooks for other shim modules (X64AddWaitPoller / X64SetEventHandleState).
struct WaitHooks {
    std::weak_ptr<State> state;
    std::vector<std::function<void(X64HybridExecutor&)>> pollers;
};
std::mutex g_wait_hooks_mu;
std::unordered_map<const X64HybridExecutor*, std::shared_ptr<WaitHooks>> g_wait_hooks;
std::shared_ptr<WaitHooks> WaitHooksOf(const X64HybridExecutor& e) {
    std::lock_guard<std::mutex> lk(g_wait_hooks_mu);
    auto it = g_wait_hooks.find(&e);
    return it == g_wait_hooks.end() ? nullptr : it->second;
}

X64HybridExecutor::WaitResult WaitObjects(X64HybridExecutor& e, const std::vector<std::shared_ptr<State::KObject>>& objs,
                                          bool wait_all, bool infinite, uint64_t micros, const std::string& what,
                                          uint32_t& status) {
    const uint32_t tid = e.CurrentThreadId(); // captured: the scheduler may evaluate `ready` from another host thread
    status = 0x102;
    const auto hooks = WaitHooksOf(e);
    auto ready = [&objs, wait_all, tid, &status, &hooks, &e]() -> bool {
        if (hooks)
            for (auto& poll : hooks->pollers) poll(e);
        if (wait_all) {
            for (const auto& o : objs)
                if (!o || !IsSignaledFor(*o, tid)) return false;
            uint32_t s = 0;
            for (size_t i = 0; i < objs.size(); ++i)
                if (SatisfyWait(*objs[i], tid) && s == 0) s = 0x80 + static_cast<uint32_t>(i);
            status = s;
            return true;
        }
        for (size_t i = 0; i < objs.size(); ++i) {
            if (objs[i] && IsSignaledFor(*objs[i], tid)) {
                status = (SatisfyWait(*objs[i], tid) ? 0x80 : 0) + static_cast<uint32_t>(i);
                return true;
            }
        }
        return false;
    };
    // A child process ends on the host, whatever the guest does meanwhile.
    std::shared_ptr<State> child_state;
    for (const auto& o : objs)
        if (o && o->kind == State::KObject::ChildProcess && hooks) child_state = hooks->state.lock();
    struct Wake {
        State* st;
        uint32_t tid;
        Wake(State* s, uint32_t t) : st(s), tid(t) { if (st) st->child_waits.insert(tid); }
        ~Wake() { if (st) st->child_waits.erase(tid); }
    } wake(child_state.get(), tid);
    const auto r = e.BlockCurrentThread(ready, infinite, micros, what);
    if (r != X64HybridExecutor::WaitResult::Ready) status = 0x102;
    return r;
}

// Sleep on condition variable `cv`: `release` drops the caller's lock, the thread blocks until a wake takes its
// ticket (or the timeout), then `relock` (a predicate, true once the lock is the caller's again) blocks until it
// can take the lock back. Ready = woken, Timeout = timed out (lock taken back in both cases).
X64HybridExecutor::WaitResult CondSleep(State& st, X64HybridExecutor& e, uint64_t cv, bool infinite, uint64_t micros,
                                        const std::function<void()>& release, const std::function<bool()>& relock,
                                        const std::string& what, uint64_t lock) {
    State::CondVar& c = st.condvars[cv];
    const uint64_t ticket = c.next_ticket++;
    c.waiting.push_back(ticket);
    release();
    State* sp = &st;
    auto woken = [sp, cv, ticket] {
        auto it = sp->condvars.find(cv);
        return it != sp->condvars.end() && it->second.woken.erase(ticket) > 0;
    };
    auto r = e.BlockCurrentThread(woken, infinite, micros, what);
    if (r == X64HybridExecutor::WaitResult::Deadlock) return r;
    if (r == X64HybridExecutor::WaitResult::Timeout) {
        auto it = st.condvars.find(cv);
        if (it != st.condvars.end()) {
            auto& q = it->second.waiting;
            q.erase(std::remove(q.begin(), q.end(), ticket), q.end());
            if (it->second.woken.erase(ticket) > 0) r = X64HybridExecutor::WaitResult::Ready; // woken at the deadline
        }
    }
    if (!relock()) {
        const auto rr = e.BlockCurrentThread(relock, true, 0, what + " (taking the lock back)", lock);
        if (rr != X64HybridExecutor::WaitResult::Ready) return rr;
    }
    return r;
}

void CondWake(State& st, uint64_t cv, bool all) {
    auto it = st.condvars.find(cv);
    if (it == st.condvars.end()) return;
    auto& c = it->second;
    while (!c.waiting.empty()) {
        c.woken.insert(c.waiting.front());
        c.waiting.pop_front();
        if (!all) break;
    }
    if (c.waiting.empty() && c.woken.empty()) st.condvars.erase(it);
}

const char* KindName(State::KObject::Kind k) {
    switch (k) {
        case State::KObject::Event: return "event";
        case State::KObject::Mutex: return "mutant";
        case State::KObject::Semaphore: return "semaphore";
        case State::KObject::Thread: return "thread";
        case State::KObject::Section: return "section";
        case State::KObject::File: return "file";
        case State::KObject::Volume: return "volume";
        case State::KObject::VolumeFind: return "volume-find";
        case State::KObject::Process: return "process";
        case State::KObject::ChildProcess: return "child process";
        case State::KObject::Token: return "token";
        case State::KObject::Directory: return "directory";
        case State::KObject::PowerRequest: return "power-request";
        case State::KObject::FileFind: return "file-find";
    }
    return "object";
}

void RegisterNtSync(X64HybridExecutor& ex, const std::shared_ptr<State>& st, X64CrtShimStats* stats) {
    using E = X64HybridExecutor;
    using K = State::KObject;

    // OBJECT_ATTRIBUTES (x64: Length, RootDirectory +8, ObjectName +0x10, Attributes +0x18). `name`
    // is the canonical object name, "" for an unnamed object. Returns an NTSTATUS; a case that is not
    // modelled (a RootDirectory, a directory other than BaseNamedObjects) stops the run (kSyscallStopped).
    struct ObjName {
        std::string name;
        bool case_insensitive = false;
        bool open_if = false;
    };
    auto read_attributes = [st](E& e, uint64_t oa, ObjName& out) -> uint32_t {
        out = ObjName{};
        if (oa == 0) return kStatusSuccess;
        uint32_t len = 0, attrs = 0;
        uint64_t root = 0, name_p = 0;
        if (!e.ReadU32(oa, len) || !e.ReadU64(oa + 8, root) || !e.ReadU64(oa + 0x10, name_p) || !e.ReadU32(oa + 0x18, attrs))
            return kStatusAccessViolation;
        if (len != 0x30) return kStatusInvalidParameter;
        out.case_insensitive = (attrs & kObjCaseInsensitive) != 0;
        out.open_if = (attrs & kObjOpenIf) != 0;
        uint16_t name_len = 0;
        uint64_t name_buf = 0;
        if (name_p != 0 && (!e.ReadMem(name_p, &name_len, 2) || !e.ReadU64(name_p + 8, name_buf))) return kStatusAccessViolation;
        std::string dir_path; // the RootDirectory's object directory, "" for an absolute name
        if (root != 0) {
            auto rit = st->handles.find(root);
            if (rit == st->handles.end()) return kStatusInvalidHandle;
            if (rit->second->kind != State::KObject::Directory) return kStatusObjectTypeMismatch;
            dir_path = rit->second->dir_path;
            if (name_p == 0 || name_len == 0) return kStatusObjectNameInvalid; // the directory itself is not an event / mutant
        }
        if (name_p == 0 || name_len == 0) return kStatusSuccess; // unnamed
        if (name_len & 1) return kStatusObjectNameInvalid;
        std::string nt = Utf16ToUtf8(ReadWN(e, name_buf, name_len / 2));
        if (!dir_path.empty()) { // relative to the directory: a leading '\\' is a syntax error
            if (nt.empty() || nt[0] == '\\') return kStatusObjectPathSyntaxBad;
            nt = dir_path + "\\" + nt;
        }
        if (nt.empty() || nt[0] != '\\') return kStatusObjectPathSyntaxBad;
        out.name = CanonicalNtObjectName(nt);
        if (out.name.empty()) {
            e.StopSyscall("object name " + nt + " outside \\BaseNamedObjects not modelled");
            return kSyscallStopped;
        }
        return kStatusSuccess;
    };

    // NtCreateEvent / NtCreateSemaphore / NtCreateMutant: a new object, or, for a name that exists,
    // STATUS_OBJECT_NAME_COLLISION (OBJ_OPENIF: a handle to it and STATUS_OBJECT_NAME_EXISTS;
    // another type: STATUS_OBJECT_TYPE_MISMATCH).
    auto create = [st, read_attributes](E& e, uint64_t handle_p, uint64_t oa, std::shared_ptr<K> fresh) -> uint32_t {
        ObjName n;
        uint32_t status = read_attributes(e, oa, n);
        if (status != kStatusSuccess) return status;
        std::shared_ptr<K> obj = fresh;
        if (auto existing = FindNamedObject(*st, n.name, n.case_insensitive)) {
            if (!n.open_if) return kStatusObjectNameCollision;
            if (existing->kind != fresh->kind) return kStatusObjectTypeMismatch;
            obj = existing;
            ++obj->refs;
            status = kStatusObjectNameExists;
        } else {
            obj->name = n.name;
        }
        const uint64_t h = st->NewHandle(obj);
        if (!e.WriteU64(handle_p, h)) {
            --obj->refs;
            st->handles.erase(h);
            return kStatusAccessViolation;
        }
        return status;
    };
    // NtOpenEvent / NtOpenSemaphore / NtOpenMutant(PHANDLE, DesiredAccess, ObjectAttributes)
    auto open = [st, read_attributes](E& e, K::Kind kind) -> uint32_t {
        const uint64_t handle_p = e.SyscallArg(0), oa = e.SyscallArg(2);
        if (oa == 0) return kStatusInvalidParameter;
        ObjName n;
        const uint32_t status = read_attributes(e, oa, n);
        if (status != kStatusSuccess) return status;
        if (n.name.empty()) return kStatusObjectPathSyntaxBad; // no name to look up
        auto o = FindNamedObject(*st, n.name, n.case_insensitive);
        if (!o) return kStatusObjectNameNotFound;
        if (o->kind != kind) return kStatusObjectTypeMismatch;
        ++o->refs;
        const uint64_t h = st->NewHandle(o);
        if (!e.WriteU64(handle_p, h)) {
            --o->refs;
            st->handles.erase(h);
            return kStatusAccessViolation;
        }
        return kStatusSuccess;
    };
    // The object of a given kind behind a handle.
    auto get = [st](uint64_t h, K::Kind kind, uint32_t& status) -> std::shared_ptr<K> {
        auto it = st->handles.find(h);
        if (it == st->handles.end()) { status = kStatusInvalidHandle; return nullptr; }
        if (it->second->kind != kind) { status = kStatusObjectTypeMismatch; return nullptr; }
        status = kStatusSuccess;
        return it->second;
    };
    // Optional LONG out-parameter (PreviousState / PreviousCount).
    auto put_long = [](E& e, uint64_t p, int64_t v) { return p == 0 || e.WriteU32(p, static_cast<uint32_t>(static_cast<int32_t>(v))); };
    // Fixed-size query buffers (EVENT/SEMAPHORE/MUTANT_BASIC_INFORMATION, 8 bytes each).
    auto query = [](E& e, uint64_t cls, const uint8_t (&data)[8]) -> uint32_t {
        const uint64_t out = e.SyscallArg(2), ret_p = e.SyscallArg(4);
        const uint32_t len = static_cast<uint32_t>(e.SyscallArg(3));
        if (cls != 0) return kStatusInvalidInfoClass; // only *BasicInformation exists
        if (len != sizeof(data)) return kStatusInfoLengthMismatch;
        if (!e.WriteMem(out, data, sizeof(data))) return kStatusAccessViolation;
        if (ret_p) e.WriteU32(ret_p, sizeof(data));
        return kStatusSuccess;
    };

    // ---- events ----
    // NtCreateEvent(PHANDLE, DesiredAccess, ObjectAttributes, EVENT_TYPE, BOOLEAN InitialState):
    // NotificationEvent (0) is manual-reset, SynchronizationEvent (1) auto-reset.
    ex.RegisterSyscall("NtCreateEvent", [create](E& e) -> uint32_t {
        const uint32_t type = static_cast<uint32_t>(e.SyscallArg(3));
        if (type > 1) return kStatusInvalidParameter;
        auto o = std::make_shared<K>();
        o->kind = K::Event;
        o->manual_reset = type == 0;
        o->signaled = (e.SyscallArg(4) & 0xFF) != 0;
        return create(e, e.SyscallArg(0), e.SyscallArg(2), o);
    });
    ex.RegisterSyscall("NtOpenEvent", [open](E& e) -> uint32_t { return open(e, K::Event); });
    // NtSetEvent / NtResetEvent / NtPulseEvent(Handle, PLONG PreviousState), NtClearEvent(Handle).
    // A pulse releases the threads already waiting (none can be) and leaves the event reset.
    auto event_op = [get, put_long](E& e, bool end_signaled, bool has_previous) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Event, status);
        if (!o) return status;
        const bool before = o->signaled;
        o->signaled = end_signaled;
        if (has_previous && !put_long(e, e.SyscallArg(1), before ? 1 : 0)) return kStatusAccessViolation;
        return kStatusSuccess;
    };
    ex.RegisterSyscall("NtSetEvent", [event_op](E& e) -> uint32_t { return event_op(e, true, true); });
    ex.RegisterSyscall("NtResetEvent", [event_op](E& e) -> uint32_t { return event_op(e, false, true); });
    ex.RegisterSyscall("NtClearEvent", [event_op](E& e) -> uint32_t { return event_op(e, false, false); });
    ex.RegisterSyscall("NtPulseEvent", [event_op](E& e) -> uint32_t { return event_op(e, false, true); });
    // NtQueryEvent(Handle, EventBasicInformation (0), Buffer, Length, PULONG ReturnLength):
    // EVENT_BASIC_INFORMATION { EVENT_TYPE EventType; LONG EventState; }.
    ex.RegisterSyscall("NtQueryEvent", [get, query](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Event, status);
        if (!o) return status;
        uint8_t d[8] = {};
        d[0] = o->manual_reset ? 0 : 1;
        d[4] = o->signaled ? 1 : 0;
        return query(e, e.SyscallArg(1) & 0xFFFFFFFFull, d);
    });

    // ---- semaphores ----
    // NtCreateSemaphore(PHANDLE, DesiredAccess, ObjectAttributes, LONG InitialCount, LONG MaximumCount)
    ex.RegisterSyscall("NtCreateSemaphore", [create](E& e) -> uint32_t {
        const int64_t initial = static_cast<int32_t>(e.SyscallArg(3)), max = static_cast<int32_t>(e.SyscallArg(4));
        if (max <= 0 || initial < 0 || initial > max) return kStatusInvalidParameter;
        auto o = std::make_shared<K>();
        o->kind = K::Semaphore;
        o->count = initial;
        o->max_count = max;
        return create(e, e.SyscallArg(0), e.SyscallArg(2), o);
    });
    ex.RegisterSyscall("NtOpenSemaphore", [open](E& e) -> uint32_t { return open(e, K::Semaphore); });
    // NtReleaseSemaphore(Handle, LONG ReleaseCount, PLONG PreviousCount)
    ex.RegisterSyscall("NtReleaseSemaphore", [get, put_long](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Semaphore, status);
        if (!o) return status;
        const int64_t n = static_cast<int32_t>(e.SyscallArg(1));
        if (n <= 0) return kStatusInvalidParameter;
        if (o->count + n > o->max_count) return kStatusSemaphoreLimitExceeded;
        if (!put_long(e, e.SyscallArg(2), o->count)) return kStatusAccessViolation;
        o->count += n;
        return kStatusSuccess;
    });
    // NtQuerySemaphore: SEMAPHORE_BASIC_INFORMATION { LONG CurrentCount; LONG MaximumCount; }.
    ex.RegisterSyscall("NtQuerySemaphore", [get, query](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Semaphore, status);
        if (!o) return status;
        uint8_t d[8] = {};
        const int32_t c = static_cast<int32_t>(o->count), m = static_cast<int32_t>(o->max_count);
        std::memcpy(d, &c, 4);
        std::memcpy(d + 4, &m, 4);
        return query(e, e.SyscallArg(1) & 0xFFFFFFFFull, d);
    });

    // ---- mutants (kernel32's mutexes) ----
    // NtCreateMutant(PHANDLE, DesiredAccess, ObjectAttributes, BOOLEAN InitialOwner)
    ex.RegisterSyscall("NtCreateMutant", [create](E& e) -> uint32_t {
        auto o = std::make_shared<K>();
        o->kind = K::Mutex;
        const bool owned = (e.SyscallArg(3) & 0xFF) != 0;
        o->signaled = !owned;
        if (owned) { o->owner = e.CurrentThreadId(); o->recursion = 1; }
        return create(e, e.SyscallArg(0), e.SyscallArg(2), o);
    });
    ex.RegisterSyscall("NtOpenMutant", [open](E& e) -> uint32_t { return open(e, K::Mutex); });

    // NtReleaseMutant(Handle, PLONG PreviousCount): the count is 1 when free, 1 - recursion when owned.
    ex.RegisterSyscall("NtReleaseMutant", [get, put_long](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Mutex, status);
        if (!o) return status;
        if (o->owner != e.CurrentThreadId()) return kStatusMutantNotOwned;
        if (!put_long(e, e.SyscallArg(1), 1 - static_cast<int64_t>(o->recursion))) return kStatusAccessViolation;
        if (--o->recursion == 0) { o->owner = 0; o->signaled = true; }
        return kStatusSuccess;
    });
    // NtQueryMutant: MUTANT_BASIC_INFORMATION { LONG CurrentCount; BOOLEAN OwnedByCaller; BOOLEAN AbandonedState; }.
    ex.RegisterSyscall("NtQueryMutant", [get, query](E& e) -> uint32_t {
        uint32_t status = 0;
        auto o = get(e.SyscallArg(0), K::Mutex, status);
        if (!o) return status;
        uint8_t d[8] = {};
        const int32_t c = o->owner == 0 ? 1 : 1 - static_cast<int32_t>(o->recursion);
        std::memcpy(d, &c, 4);
        d[4] = o->owner == e.CurrentThreadId() ? 1 : 0;
        d[5] = o->abandoned ? 1 : 0;
        return query(e, e.SyscallArg(1) & 0xFFFFFFFFull, d);
    });

    // ---- waits ----
    // PLARGE_INTEGER Timeout: NULL = infinite; negative = relative, in 100 ns; positive = absolute
    // system time (FILETIME); 0 = poll. Gives the microseconds to wait (rounded up).
    auto read_timeout = [](E& e, uint64_t p, bool& infinite, uint64_t& micros) -> bool {
        infinite = p == 0;
        micros = 0;
        if (infinite) return true;
        uint64_t raw = 0;
        if (!e.ReadU64(p, raw)) return false;
        const int64_t v = static_cast<int64_t>(raw);
        if (raw == (1ull << 63)) { // the most negative interval: kernel32's Sleep(INFINITE)
            infinite = true;
        } else if (v < 0) {
            const uint64_t ticks = static_cast<uint64_t>(-v);
            micros = ticks / 10 + (ticks % 10 ? 1 : 0);
        } else if (v > 0) {
            const uint64_t now = e.SystemFileTime();
            if (static_cast<uint64_t>(v) > now) micros = (static_cast<uint64_t>(v) - now + 9) / 10;
        }
        return true;
    };
    // A waitable object behind a handle. The pseudo handles stand for the running process and
    // thread, which are never signaled while the wait runs.
    struct Waitable {
        std::shared_ptr<K> obj; // null: a pseudo handle (never signaled)
        uint64_t handle = 0;
    };
    auto resolve = [st](E& e, uint64_t h, Waitable& w) -> uint32_t {
        w.handle = h;
        w.obj = nullptr;
        if (h == kCurrentProcessPseudo || h == kCurrentThreadPseudo) return kStatusSuccess;
        auto it = st->handles.find(h);
        if (it == st->handles.end()) return kStatusInvalidHandle;
        switch (it->second->kind) {
            case K::Section: return kStatusObjectTypeMismatch; // not a dispatcher object
            case K::File:
                e.StopSyscall("waiting on a file object (" + Hex(h) + ") not modelled");
                return kSyscallStopped;
            default: break;
        }
        w.obj = it->second;
        return kStatusSuccess;
    };
    auto describe = [](const std::vector<Waitable>& ws) {
        std::string s;
        for (const Waitable& w : ws) {
            if (!s.empty()) s += ", ";
            s += Hex(w.handle) + " (";
            if (!w.obj) {
                s += w.handle == kCurrentProcessPseudo ? "current process" : "current thread";
            } else {
                s += KindName(w.obj->kind);
                if (!w.obj->name.empty()) s += " " + w.obj->name;
            }
            s += ")";
        }
        return s;
    };
    // The common path once every handle resolved: wait_all needs every object at once, otherwise
    // the first signaled one (lowest index) satisfies the wait and gives STATUS_WAIT_0 + index.
    auto wait = [describe](E& e, const char* service, std::vector<Waitable>& ws, bool wait_all, uint64_t timeout_p,
                           const auto& read_timeout_fn) -> uint32_t {
        bool infinite = false;
        uint64_t micros = 0;
        if (!read_timeout_fn(e, timeout_p, infinite, micros)) return kStatusAccessViolation;
        std::vector<std::shared_ptr<K>> objs;
        for (const Waitable& w : ws) objs.push_back(w.obj);
        uint32_t status = 0;
        const auto r = WaitObjects(e, objs, wait_all, infinite, micros, std::string(service) + " on " + describe(ws), status);
        if (r == E::WaitResult::Deadlock) {
            e.StopSyscall(std::string(service) + " with no timeout on " + describe(ws) +
                          ": not signaled, and no other guest thread can signal it (it would block forever)");
            return 0;
        }
        return status;
    };
    // NtWaitForSingleObject(Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
    ex.RegisterSyscall("NtWaitForSingleObject", [resolve, wait, read_timeout](E& e) -> uint32_t {
        std::vector<Waitable> ws(1);
        const uint32_t status = resolve(e, e.SyscallArg(0), ws[0]);
        if (status != kStatusSuccess) return status;
        return wait(e, "NtWaitForSingleObject", ws, false, e.SyscallArg(2), read_timeout);
    });
    // NtWaitForMultipleObjects(Count, PHANDLE Handles, WAIT_TYPE (WaitAll 0, WaitAny 1), BOOLEAN Alertable,
    //                          PLARGE_INTEGER Timeout). At most MAXIMUM_WAIT_OBJECTS (64) handles; WaitAll on
    // one object twice is STATUS_INVALID_PARAMETER_MIX.
    ex.RegisterSyscall("NtWaitForMultipleObjects", [resolve, wait, read_timeout](E& e) -> uint32_t {
        const uint32_t count = static_cast<uint32_t>(e.SyscallArg(0));
        const uint64_t handles = e.SyscallArg(1);
        const uint32_t type = static_cast<uint32_t>(e.SyscallArg(2));
        if (count == 0 || count > 64) return kStatusInvalidParameter1;
        if (type > 1) return kStatusInvalidParameter3;
        std::vector<Waitable> ws(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t h = 0;
            if (!e.ReadU64(handles + 8ull * i, h)) return kStatusAccessViolation;
            const uint32_t status = resolve(e, h, ws[i]);
            if (status != kStatusSuccess) return status;
        }
        const bool wait_all = type == 0;
        if (wait_all) {
            for (uint32_t i = 0; i < count; ++i)
                for (uint32_t j = i + 1; j < count; ++j)
                    if ((ws[i].obj && ws[i].obj == ws[j].obj) || (!ws[i].obj && ws[i].handle == ws[j].handle))
                        return kStatusInvalidParameterMix;
        }
        return wait(e, "NtWaitForMultipleObjects", ws, wait_all, e.SyscallArg(4), read_timeout);
    });
    // NtDelayExecution(BOOLEAN Alertable, PLARGE_INTEGER DelayInterval): only this thread sleeps; in serial mode its
    // virtual deadline is the interval (relative or absolute, as a wait's timeout) from now, and the clock jumps to it
    // when every thread sleeps. A zero interval yields, as Sleep(0) does.
    ex.RegisterSyscall("NtDelayExecution", [read_timeout](E& e) -> uint32_t {
        bool infinite = false;
        uint64_t micros = 0;
        if (e.SyscallArg(1) == 0) return kStatusAccessViolation; // DelayInterval is required
        if (!read_timeout(e, e.SyscallArg(1), infinite, micros)) return kStatusAccessViolation;
        if (!infinite && micros == 0) {
            e.YieldCurrentThread();
            return kStatusSuccess;
        }
        const auto r = e.BlockCurrentThread([] { return false; }, infinite, micros, infinite ? "NtDelayExecution forever" : "NtDelayExecution");
        if (r == E::WaitResult::Deadlock) {
            e.StopSyscall("NtDelayExecution forever: no other guest thread can run, the process would hang");
            return 0;
        }
        return kStatusSuccess;
    });
    // NtYieldExecution(): the token goes to the next ready thread; STATUS_NO_YIELD_PERFORMED when there is none.
    ex.RegisterSyscall("NtYieldExecution", [](E& e) -> uint32_t { return e.YieldCurrentThread() ? kStatusSuccess : kStatusNoYieldPerformed; });

    // ---- threads (guest threads of the executor: NewGuestThread) ----
    // NtCreateThreadEx(PHANDLE, DesiredAccess, ObjectAttributes, ProcessHandle, StartRoutine, Argument,
    //                  CreateFlags, ZeroBits, StackSize, MaximumStackSize, PPS_ATTRIBUTE_LIST)
    // The same thread as CreateThread. CreateFlags: CREATE_SUSPENDED (1) waits for NtResumeThread,
    // SKIP_THREAD_ATTACH (2) runs no DLL_THREAD_ATTACH / DETACH, HIDE_FROM_DEBUGGER (4) is ThreadHideFromDebugger from
    // the start; the others (BYPASS_PROCESS_FREEZE 0x40, loader worker...) change nothing here. MaximumStackSize (or
    // StackSize) sizes the stack. Attribute list: the CLIENT_ID out-attribute (PsAttributeClientId).
    ex.RegisterSyscall("NtCreateThreadEx", [st, stats](E& e) -> uint32_t {
        const uint64_t handle_p = e.SyscallArg(0), oa = e.SyscallArg(2), process = e.SyscallArg(3), start = e.SyscallArg(4),
                       param = e.SyscallArg(5), list = e.SyscallArg(10);
        const uint32_t flags = static_cast<uint32_t>(e.SyscallArg(6));
        if (process != kCurrentProcessPseudo) {
            auto it = st->handles.find(process);
            if (it == st->handles.end()) return kStatusInvalidHandle;
            if (it->second->kind != K::Process) return kStatusObjectTypeMismatch;
        }
        if (start == 0) return kStatusInvalidParameter;
        if (oa != 0) {
            uint64_t name_p = 0;
            if (!e.ReadU64(oa + 0x10, name_p)) return kStatusAccessViolation;
            if (name_p != 0) return kStatusObjectNameInvalid; // threads have no name
        }
        // Validate the attribute list before creating anything.
        uint64_t client_id_p = 0;
        if (list != 0) {
            uint64_t total = 0;
            if (!e.ReadU64(list, total)) return kStatusAccessViolation;
            if (total < 8 || (total - 8) % 0x20 != 0) return kStatusInvalidParameter;
            for (uint64_t a = list + 8; a < list + total; a += 0x20) {
                uint64_t attr = 0, size = 0, value = 0;
                if (!e.ReadU64(a, attr) || !e.ReadU64(a + 8, size) || !e.ReadU64(a + 0x10, value)) return kStatusAccessViolation;
                if ((attr & 0xFFFF) == 3 && size >= 16) { // PsAttributeClientId (0x10003, output)
                    client_id_p = value;
                    continue;
                }
                e.StopSyscall("PS_ATTRIBUTE " + Hex(attr) + " (size " + Hex(size) + ") not modelled");
                return 0;
            }
        }
        uint32_t id = 0;
        E::ThreadOptions opt;
        opt.suspended = (flags & 1) != 0;
        opt.skip_attach = (flags & 2) != 0;
        opt.stack_size = e.SyscallArg(9) ? e.SyscallArg(9) : e.SyscallArg(8);
        const uint64_t h = NewGuestThread(e, *st, stats, start, param, &id, opt);
        if (h == 0) return 0xC0000017; // STATUS_NO_MEMORY
        if ((flags & 4) && std::find(st->hidden_threads.begin(), st->hidden_threads.end(), id) == st->hidden_threads.end())
            st->hidden_threads.push_back(id);
        if (!e.WriteU64(handle_p, h)) return kStatusAccessViolation; // the thread exists, as on Windows
        if (client_id_p) {
            e.WriteU64(client_id_p, E::kGuestProcessId);
            e.WriteU64(client_id_p + 8, id);
        }
        static const bool at_trace = std::getenv("MACKY_AT_TRACE") != nullptr;
        if (at_trace) {
            std::fprintf(stderr, "[at_trace] tid=0x%x t=%llums NtCreateThreadEx -> tid=0x%x h=0x%llx start=0x%llx param=0x%llx flags=0x%x\n",
                         e.CurrentThreadId(), (unsigned long long)(e.VirtualNow() / 1000), id,
                         (unsigned long long)h, (unsigned long long)start, (unsigned long long)param, flags);
            std::fflush(stderr);
        }
        return kStatusSuccess;
    });
    // NtSuspendThread / NtResumeThread(Handle, PULONG PreviousSuspendCount). A recorded thread only
    // keeps its count; suspending the running thread would never return.
    auto thread_of = [st](uint64_t h, uint32_t& status) -> std::shared_ptr<K> {
        auto it = st->handles.find(h);
        if (it == st->handles.end()) { status = kStatusInvalidHandle; return nullptr; }
        if (it->second->kind != K::Thread) { status = kStatusObjectTypeMismatch; return nullptr; }
        status = kStatusSuccess;
        return it->second;
    };
    // The guest thread behind a thread handle (the pseudo handle -2 is the caller).
    auto guest_thread = [thread_of](E& e, uint64_t h, uint32_t& status) -> X64Thread* {
        status = kStatusSuccess;
        if (h == kCurrentThreadPseudo) return &e.CurrentThread();
        auto o = thread_of(h, status);
        if (!o) return nullptr;
        X64Thread* t = e.FindThread(o->thread_id);
        if (!t) status = kStatusInvalidHandle;
        return t;
    };
    // Suspending the calling thread parks it until another thread resumes it (or stops the run when none can).
    ex.RegisterSyscall("NtSuspendThread", [guest_thread](E& e) -> uint32_t {
        uint32_t status = 0;
        X64Thread* t = guest_thread(e, e.SyscallArg(0), status);
        if (!t) return status;
        if (t->state == X64Thread::State::Finished) return 0xC000004B; // STATUS_THREAD_IS_TERMINATING
        if (t->suspend_count >= 127) return 0xC000004A;               // STATUS_SUSPEND_COUNT_EXCEEDED
        if (e.SyscallArg(1) && !e.WriteU32(e.SyscallArg(1), t->suspend_count)) return kStatusAccessViolation;
        if (t == &e.CurrentThread() && e.Threads().size() == 1) {
            e.StopSyscall("NtSuspendThread on the running thread: no other guest thread runs to resume it");
            return 0;
        }
        e.SuspendGuestThread(*t);
        return kStatusSuccess;
    });
    ex.RegisterSyscall("NtResumeThread", [guest_thread](E& e) -> uint32_t {
        uint32_t status = 0;
        X64Thread* t = guest_thread(e, e.SyscallArg(0), status);
        if (!t) return status;
        if (e.SyscallArg(1) && !e.WriteU32(e.SyscallArg(1), t->suspend_count)) return kStatusAccessViolation;
        e.ResumeGuestThread(*t);
        return kStatusSuccess;
    });
    // NtGetContextThread / NtSetContextThread(Handle, PCONTEXT): the CONTEXT sections ContextFlags asks for, over the
    // thread's saved CPU (the caller's own for -2). Debug registers are only what a Set stored (never armed).
    ex.RegisterSyscall("NtGetContextThread", [guest_thread, st](E& e) -> uint32_t {
        uint32_t status = 0;
        X64Thread* t = guest_thread(e, e.SyscallArg(0), status);
        if (!t) return status;
        if (!e.SyscallArg(1)) return kStatusAccessViolation;
        std::lock_guard<std::mutex> lock(st->debug_regs_mu);
        return X64GetThreadContext(e, *t, e.SyscallArg(1), st->debug_regs[t->id]);
    });
    ex.RegisterSyscall("NtSetContextThread", [guest_thread, st](E& e) -> uint32_t {
        uint32_t status = 0;
        X64Thread* t = guest_thread(e, e.SyscallArg(0), status);
        if (!t) return status;
        if (!e.SyscallArg(1)) return kStatusAccessViolation;
        std::lock_guard<std::mutex> lock(st->debug_regs_mu);
        return X64SetThreadContext(e, *t, e.SyscallArg(1), st->debug_regs[t->id], 0);
    });
    // NtTerminateThread(Handle, ExitStatus): on the caller (NULL, -2 or its own handle) the thread ends here with that
    // code (DLL_THREAD_DETACH, its object signaled); the main thread ends the process. Another thread: step 4 of
    // docs/hilos-invitados-estudio.md (a safe-point request), not modelled yet.
    ex.RegisterSyscall("NtTerminateThread", [guest_thread](E& e) -> uint32_t {
        const uint64_t h = e.SyscallArg(0);
        uint32_t status = 0;
        X64Thread* t = h == 0 ? &e.CurrentThread() : guest_thread(e, h, status);
        if (!t) return status;
        if (t != &e.CurrentThread()) {
            if (t->state == X64Thread::State::Finished) return kStatusSuccess;
            e.StopSyscall("NtTerminateThread on another thread (" + Hex(t->id) + ") not modelled yet");
            return 0;
        }
        e.ExitCurrentThread(static_cast<uint32_t>(e.SyscallArg(1)));
        return kStatusSuccess;
    });
}

} // namespace

// Pollers must not own the state they poll (capture it weakly): the registry entry outlives the executor.
bool X64AddWaitPoller(X64HybridExecutor& ex, std::function<void(X64HybridExecutor&)> poll) {
    auto hooks = WaitHooksOf(ex);
    if (hooks) hooks->pollers.push_back(std::move(poll)); // registration time, or the lock held: no wait is being looked at
    return hooks != nullptr;
}

bool X64SetEventHandleState(X64HybridExecutor& ex, uint64_t handle, bool signaled) {
    const auto hooks = WaitHooksOf(ex);
    const auto st = hooks ? hooks->state.lock() : nullptr;
    if (!st) return false;
    auto it = st->handles.find(handle);
    if (it == st->handles.end() || it->second->kind != State::KObject::Event) return false;
    it->second->signaled = signaled;
    return true;
}

void RegisterX64InlineImports(X64HybridExecutor& ex); // x64_shims_inline.cpp

void RegisterX64CrtAndKernelBaseShims(X64HybridExecutor& ex, const X64CrtShimConfig& config) {
    auto st = std::make_shared<State>();
    {
        auto hooks = std::make_shared<WaitHooks>();
        hooks->state = st;
        std::lock_guard<std::mutex> lk(g_wait_hooks_mu);
        g_wait_hooks[&ex] = hooks;
    }
    st->cfg = config;
    st->paths.prefixes = config.path_map;
    st->writable = config.writable_prefixes;
    ex.SetMainModulePath(config.module_path);
    st->command_line = config.command_line.empty() ? "\"" + config.module_path + "\"" : config.command_line;
    // Steam starts the game with the working directory set to the install folder.
    st->current_dir = config.current_directory;
    if (st->current_dir.empty()) {
        const size_t slash = config.module_path.find_last_of('\\');
        st->current_dir = slash == std::string::npos ? "C:\\" : config.module_path.substr(0, slash);
        if (st->current_dir.size() == 2) st->current_dir += '\\';
    }
    ex.SetProcessParameters(Widen(config.module_path), Widen(st->command_line), Widen(st->current_dir));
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

    // UCRT stdio formatting family (__stdio_common_v[s|sn|f][w]printf[_s|_p]); see x64_printf.cpp.
    RegisterX64PrintfShims(ex, [errno_va](X64HybridExecutor& e, uint32_t v) { e.WriteU32(errno_va(e), v); });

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
            uint64_t n = 0;
            for (uint64_t p = first; p < last; p += 8) {
                uint64_t fn = 0;
                if (e.ReadU64(p, fn) && fn) ++n;
            }
            stats->initterm_total += n; // at once: a reader never sees a total that is still being counted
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
    // void (*signal(int, void (*)(int)))(int): the table is kept so raise() / abort() can run an installed handler.
    // SIGINT 2, SIGILL 4, SIGABRT_COMPAT 6, SIGFPE 8, SIGSEGV 11, SIGTERM 15, SIGBREAK 21, SIGABRT 22. SIG_ERR = -1 + EINVAL.
    auto valid_signal = [](int sig) { return sig == 2 || sig == 4 || sig == 6 || sig == 8 || sig == 11 || sig == 15 || sig == 21 || sig == 22; };
    reg("signal", [st, errno_va, valid_signal](X64CpuState& cpu, X64HybridExecutor& e) {
        const int sig = static_cast<int>(e.Arg(0));
        const uint64_t handler = e.Arg(1);
        if (!valid_signal(sig) || handler == ~0ull) {
            e.WriteU32(errno_va(e), 22);
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
            Ret(cpu, ~0ull);
            return true;
        }
        Ret(cpu, st->signal_handlers[sig]);
        st->signal_handlers[sig] = handler;
        return true;
    });
    // int raise(int): SIG_IGN -> 0; an installed handler runs (reset to SIG_DFL first for SIGSEGV / SIGILL / SIGFPE);
    // SIG_DFL ends the process with exit code 3, like abort().
    reg("raise", [st, errno_va, valid_signal](X64CpuState& cpu, X64HybridExecutor& e) {
        const int sig = static_cast<int>(e.Arg(0));
        if (!valid_signal(sig)) {
            e.WriteU32(errno_va(e), 22);
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
            Ret(cpu, ~0ull);
            return true;
        }
        const uint64_t h = st->signal_handlers[sig];
        if (h == 1) { Ret(cpu, 0); return true; }
        if (h == 0) { Ret(cpu, 0); e.RequestExit(3); return true; }
        if (sig == 4 || sig == 8 || sig == 11) st->signal_handlers[sig] = 0;
        e.CallGuest(h, {static_cast<uint64_t>(sig)});
        if (e.GuestCallFailed()) return false;
        Ret(cpu, 0);
        return true;
    });
    // _invalid_parameter_noinfo / _noreturn / _invoke_watson: run the handler installed with _set_invalid_parameter_handler;
    // with none (the default handler) the process dies with STATUS_STACK_BUFFER_OVERRUN (0xC0000409), as a fail-fast does.
    // noinfo returns when a handler returned; the other two never do.
    auto invalid_noinfo = [st](X64HybridExecutor& e, bool returns) {
        if (st->invalid_parameter_handler) {
            e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
            if (e.GuestCallFailed()) return false;
            if (returns) return true;
        }
        e.RequestExit(0xC0000409ull);
        return true;
    };
    reg("_invalid_parameter_noinfo", [invalid_noinfo](X64CpuState&, X64HybridExecutor& e) { return invalid_noinfo(e, true); });
    reg("_invalid_parameter_noinfo_noreturn", [invalid_noinfo](X64CpuState&, X64HybridExecutor& e) { return invalid_noinfo(e, false); });
    reg("_invoke_watson", [invalid_noinfo](X64CpuState&, X64HybridExecutor& e) { return invalid_noinfo(e, false); });
    // _wassert(msg, file, line): the CRT assertion; no UI here, the process ends with exit code 3 (abort).
    reg("_wassert", [st](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t h = st->signal_handlers[22];
        if (h > 1) { e.CallGuest(h, {22}); if (e.GuestCallFailed()) return false; }
        e.RequestExit(3);
        return true;
    });
    // int system(const char*): there is no command interpreter in the guest. NULL asks "is there one?" -> 0; a command fails
    // with ENOENT and -1 (cmd.exe missing). Nothing is ever spawned on the host.
    for (const char* fn : {"system", "_wsystem"}) {
        reg(fn, [errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
            if (!e.Arg(0)) { Ret(cpu, 0); return true; }
            e.WriteU32(errno_va(e), 2);
            Ret(cpu, ~0ull);
            return true;
        });
    }
    // int _seh_filter_exe(unsigned long ExceptionNum, PEXCEPTION_POINTERS) / _seh_filter_dll(same): the UCRT's last-level SEH
    // filters (mainCRTStartup's __scrt_common_main_seh / the DLL entry's). They map the exception to a C signal (access
    // violation -> SIGSEGV, ...) and run the handler installed with signal(); with none installed (SIG_DFL), which is always
    // the case here since signal() keeps no table, they return EXCEPTION_CONTINUE_SEARCH (0) and the exception goes on to the
    // unhandled-exception filter.
    for (const char* fn : {"_seh_filter_exe", "_seh_filter_dll"}) {
        reg(fn, [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    }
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
    reg("abort", [st](X64CpuState&, X64HybridExecutor& e) { // raise(SIGABRT) first, then exit code 3 whatever the handler did
        const uint64_t h = st->signal_handlers[22];
        if (h > 1) { e.CallGuest(h, {22}); if (e.GuestCallFailed()) return false; }
        e.RequestExit(3);
        return true;
    });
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
    auto narrow_case = [](X64CpuState& cpu, X64HybridExecutor& e, auto fn) {
        const uint64_t p = e.Arg(0);
        if (!p) { Ret(cpu, 0); return true; }
        std::string v = e.ReadCString(p, 1 << 20);
        for (char& c : v) c = static_cast<char>(fn(static_cast<unsigned char>(c)));
        e.WriteMem(p, v.data(), v.size());
        Ret(cpu, p);
        return true;
    };
    auto narrow_case_s = [](X64CpuState& cpu, X64HybridExecutor& e, auto fn) {
        const uint64_t p = e.Arg(0), n = e.Arg(1);
        if (!p || n == 0) { Ret(cpu, 22); return true; } // EINVAL
        const std::string v = e.ReadCString(p, n);
        uint8_t term = 1;
        if (v.size() >= n || !e.ReadMem(p + v.size(), &term, 1) || term != 0) {
            const uint8_t z = 0;
            e.WriteMem(p, &z, 1);
            Ret(cpu, 22); // EINVAL: not NUL-terminated within numberOfElements
            return true;
        }
        std::string out = v;
        for (char& c : out) c = static_cast<char>(fn(static_cast<unsigned char>(c)));
        e.WriteMem(p, out.data(), out.size());
        Ret(cpu, 0);
        return true;
    };
    reg("_strlwr", [lower_c, narrow_case](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case(cpu, e, lower_c); });
    reg("_strlwr_l", [lower_c, narrow_case](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case(cpu, e, lower_c); });
    reg("_strupr", [upper_c, narrow_case](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case(cpu, e, upper_c); });
    reg("_strupr_l", [upper_c, narrow_case](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case(cpu, e, upper_c); });
    reg("_strlwr_s", [lower_c, narrow_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case_s(cpu, e, lower_c); });
    reg("_strlwr_s_l", [lower_c, narrow_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case_s(cpu, e, lower_c); });
    reg("_strupr_s", [upper_c, narrow_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case_s(cpu, e, upper_c); });
    reg("_strupr_s_l", [upper_c, narrow_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return narrow_case_s(cpu, e, upper_c); });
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
    reg("strcoll", [cmp_result](X64CpuState& cpu, X64HybridExecutor& e) { // "C" locale: byte-wise strcmp
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), b = e.ReadCString(e.Arg(1), 1 << 20);
        cmp_result(cpu, std::strcmp(a.c_str(), b.c_str()));
        return true;
    });
    reg("strtok", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string delims = Widen(e.ReadCString(e.Arg(1), 4096));
        std::lock_guard<std::mutex> lock(st->tok_mu);
        uint64_t& save = st->tok_a[e.CurrentThreadId()];
        Ret(cpu, TokStep(e, 1, e.Arg(0), delims, save));
        return true;
    });
    reg("strtok_s", [errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t str = e.Arg(0), dp = e.Arg(1), ctx = e.Arg(2);
        uint64_t save = 0;
        if (!dp || !ctx || !e.ReadU64(ctx, save) || (!str && !save)) { // invalid parameter: EINVAL, no handler call
            e.WriteU32(errno_va(e), 22);
            Ret(cpu, 0);
            return true;
        }
        const uint64_t tok = TokStep(e, 1, str, Widen(e.ReadCString(dp, 4096)), save);
        e.WriteU64(ctx, save);
        Ret(cpu, tok);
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
    auto wupper = [](char16_t c) { return (c >= u'a' && c <= u'z') ? static_cast<char16_t>(c - 32) : c; };
    auto wide_case = [](X64CpuState& cpu, X64HybridExecutor& e, auto fn) {
        const uint64_t p = e.Arg(0);
        if (!p) { Ret(cpu, 0); return true; }
        std::u16string w = ReadW(e, p, 1 << 20);
        for (char16_t& c : w) c = fn(c);
        if (!w.empty()) e.WriteMem(p, w.data(), w.size() * 2);
        Ret(cpu, p);
        return true;
    };
    auto wide_case_s = [](X64CpuState& cpu, X64HybridExecutor& e, auto fn) {
        const uint64_t p = e.Arg(0), n = e.Arg(1);
        if (!p || n == 0) { Ret(cpu, 22); return true; } // EINVAL
        std::u16string w = ReadW(e, p, n);
        uint16_t term = 1;
        if (w.size() >= n || !e.ReadMem(p + w.size() * 2, &term, 2) || term != 0) {
            const uint16_t z = 0;
            e.WriteMem(p, &z, 2);
            Ret(cpu, 22); // EINVAL: not NUL-terminated within numberOfElements
            return true;
        }
        for (char16_t& c : w) c = fn(c);
        if (!w.empty()) e.WriteMem(p, w.data(), w.size() * 2);
        Ret(cpu, 0);
        return true;
    };
    reg("_wcslwr", [wlower, wide_case](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case(cpu, e, wlower); });
    reg("_wcslwr_l", [wlower, wide_case](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case(cpu, e, wlower); });
    reg("_wcsupr", [wupper, wide_case](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case(cpu, e, wupper); });
    reg("_wcsupr_l", [wupper, wide_case](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case(cpu, e, wupper); });
    reg("_wcslwr_s", [wlower, wide_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case_s(cpu, e, wlower); });
    reg("_wcslwr_s_l", [wlower, wide_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case_s(cpu, e, wlower); });
    reg("_wcsupr_s", [wupper, wide_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case_s(cpu, e, wupper); });
    reg("_wcsupr_s_l", [wupper, wide_case_s](X64CpuState& cpu, X64HybridExecutor& e) { return wide_case_s(cpu, e, wupper); });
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
    reg("wcsspn", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string a = ReadW(e, e.Arg(0), 1 << 20), set = ReadW(e, e.Arg(1), 4096);
        const size_t at = a.find_first_not_of(set);
        Ret(cpu, at == std::u16string::npos ? a.size() : at);
        return true;
    });
    reg("wcspbrk", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string a = ReadW(e, e.Arg(0), 1 << 20), set = ReadW(e, e.Arg(1), 4096);
        const size_t at = a.find_first_of(set);
        Ret(cpu, at == std::u16string::npos ? 0 : e.Arg(0) + 2 * at);
        return true;
    });
    reg("wcscoll", [wcmp, cmp_result](X64CpuState& cpu, X64HybridExecutor& e) { // "C" locale: code-unit wcscmp
        const std::u16string a = ReadW(e, e.Arg(0), 1 << 20), b = ReadW(e, e.Arg(1), 1 << 20);
        cmp_result(cpu, wcmp(a, b, std::max(a.size(), b.size()) + 1, false));
        return true;
    });
    // wcstok: the exported UCRT symbol is the two-argument form with the per-thread continuation (the three-argument
    // C11 form is an inline wrapper over wcstok_s in the headers); a third register is therefore never read.
    auto wcstok_legacy = [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string delims = ReadW(e, e.Arg(1), 4096);
        std::lock_guard<std::mutex> lock(st->tok_mu);
        uint64_t& save = st->tok_w[e.CurrentThreadId()];
        Ret(cpu, TokStep(e, 2, e.Arg(0), delims, save));
        return true;
    };
    reg("wcstok", wcstok_legacy);
    reg("_wcstok", wcstok_legacy);
    reg("wcstok_s", [errno_va](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t str = e.Arg(0), dp = e.Arg(1), ctx = e.Arg(2);
        uint64_t save = 0;
        if (!dp || !ctx || !e.ReadU64(ctx, save) || (!str && !save)) {
            e.WriteU32(errno_va(e), 22);
            Ret(cpu, 0);
            return true;
        }
        const uint64_t tok = TokStep(e, 2, str, ReadW(e, dp, 4096), save);
        e.WriteU64(ctx, save);
        Ret(cpu, tok);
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

    // ---- numeric conversions ----
    // strtol/strtoul/strtoll/..., wcs*, atoi family and _itoa family live in x64_shims_crt_convert.cpp (LLP64 aware).
    // strtod / atof here are the C-locale fallback; x64_shims_locale.cpp overrides them with the locale decimal point.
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
    reg("_Query_perf_counter", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.ClockTicks());
        return true;
    });
    reg("_Thrd_id", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.CurrentThreadId());
        return true;
    });
    // std::mutex / std::condition_variable (<xthreads.h>). _Mtx_t points at _Mtx_internal_imp_t (x64, 0x50 bytes):
    // int type (+0, _Mtx_recursive = 0x100), critical-section storage (+8, 64 bytes, unused here), long thread_id
    // (+0x48, -1 when free), int count (+0x4C). The lock state lives in thread_id/count, as in msvcp140, so a
    // constexpr-constructed mutex (count 0) needs no init call. _Thrd_result: 0 success, 2 timed out, 3 busy.
    constexpr uint64_t kMtxOwner = 0x48, kMtxCount = 0x4C;
    auto mtx_try = [](X64HybridExecutor& e, uint64_t m, uint32_t tid, bool lock_call) {
        uint8_t* p = LockWords(e, m, kMtxBytes);
        return p && GuestMtxTry(p, tid, lock_call);
    };
    // Microseconds from now until the absolute UTC time in a _timespec64 / xtime {int64 sec; long nsec}.
    auto until = [](X64HybridExecutor& e, uint64_t ts) -> uint64_t {
        uint64_t sec = 0;
        uint32_t nsec = 0;
        e.ReadU64(ts, sec);
        e.ReadU32(ts + 8, nsec);
        const int64_t target = static_cast<int64_t>(sec) * 1000000 + nsec / 1000;
        const int64_t now = static_cast<int64_t>((e.SystemFileTime() - 116444736000000000ull) / 10);
        return target > now ? static_cast<uint64_t>(target - now) : 0;
    };
    reg("_Mtx_init_in_situ", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t m = e.Arg(0);
        GuestFill(e, m, 0, 0x50);
        e.WriteU32(m, static_cast<uint32_t>(e.Arg(1)));
        e.WriteU32(m + kMtxOwner, 0xFFFFFFFFu);
        return true;
    });
    reg("_Mtx_destroy_in_situ", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("_Mtx_lock", [mtx_try](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t m = e.Arg(0);
        const uint32_t tid = e.CurrentThreadId();
        Ret(cpu, 0);
        if (mtx_try(e, m, tid, true)) return true;
        return e.BlockCurrentThread([&e, m, tid, mtx_try] { return mtx_try(e, m, tid, true); }, true, 0,
                                    "_Mtx_lock " + Hex(m), m) == X64HybridExecutor::WaitResult::Ready;
    });
    reg("_Mtx_trylock", [mtx_try](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, mtx_try(e, e.Arg(0), e.CurrentThreadId(), false) ? 0 : 3);
        return true;
    });
    reg("_Mtx_timedlock", [mtx_try, until](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t m = e.Arg(0);
        const uint32_t tid = e.CurrentThreadId();
        const auto r = e.BlockCurrentThread([&e, m, tid, mtx_try] { return mtx_try(e, m, tid, true); }, false,
                                            until(e, e.Arg(1)), "_Mtx_timedlock " + Hex(m), m);
        Ret(cpu, r == X64HybridExecutor::WaitResult::Ready ? 0 : 2);
        return true;
    });
    reg("_Mtx_unlock", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t m = e.Arg(0);
        if (uint8_t* p = LockWords(e, m, kMtxBytes); p && GuestMtxUnlock(p)) e.WakeKey(m);
        Ret(cpu, 0);
        return true;
    });
    reg("_Mtx_current_owns", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint32_t owner = 0, count = 0;
        e.ReadU32(e.Arg(0) + kMtxOwner, owner);
        e.ReadU32(e.Arg(0) + kMtxCount, count);
        Ret(cpu, count != 0 && owner == e.CurrentThreadId() ? 1 : 0);
        return true;
    });
    reg("_Mtx_getconcrtcs", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.Arg(0) + 8);
        return true;
    });
    reg("_Mtx_clear_owner", [](X64CpuState&, X64HybridExecutor& e) {
        uint8_t* p = LockWords(e, e.Arg(0), kMtxBytes);
        if (!p) return false;
        const uint32_t count = GuestMtxCount(p);
        __atomic_store_n(guest_lock::W64(p, kMtxOwner), uint64_t{count ? count - 1 : 0} << 32 | 0xFFFFFFFFu, __ATOMIC_SEQ_CST);
        e.WakeKey(e.Arg(0));
        return true;
    });
    reg("_Mtx_reset_owner", [](X64CpuState&, X64HybridExecutor& e) {
        uint8_t* p = LockWords(e, e.Arg(0), kMtxBytes);
        if (!p) return false;
        __atomic_store_n(guest_lock::W64(p, kMtxOwner), uint64_t{GuestMtxCount(p) + 1} << 32 | e.CurrentThreadId(), __ATOMIC_SEQ_CST);
        return true;
    });
    // _Cnd_t: 0x48 bytes of storage the shims do not use (the state lives in State::condvars).
    reg("_Cnd_init_in_situ", [st](X64CpuState&, X64HybridExecutor& e) {
        st->condvars.erase(e.Arg(0));
        return GuestFill(e, e.Arg(0), 0, 0x48);
    });
    reg("_Cnd_destroy_in_situ", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("_Cnd_signal", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        CondWake(*st, e.Arg(0), false);
        Ret(cpu, 0);
        return true;
    });
    reg("_Cnd_broadcast", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        CondWake(*st, e.Arg(0), true);
        Ret(cpu, 0);
        return true;
    });
    // The mutex is left entirely while waiting and taken back with the same count (msvcp140 does the same through
    // _Mtx_clear_owner / _Mtx_reset_owner around SleepConditionVariableSRW).
    auto cnd_wait = [st](X64CpuState& cpu, X64HybridExecutor& e, bool infinite, uint64_t micros, const char* what) {
        const uint64_t cv = e.Arg(0), m = e.Arg(1);
        const uint32_t tid = e.CurrentThreadId();
        uint8_t* p = LockWords(e, m, kMtxBytes);
        if (!p) return false;
        const uint32_t count = GuestMtxCount(p);
        auto release = [&e, m, p, count] { if (GuestMtxUnlock(p, count)) e.WakeKey(m); };
        auto relock = [&e, m, tid, count] {
            uint8_t* q = LockWords(e, m, kMtxBytes);
            return q && GuestMtxCount(q) == 0 && GuestMtxTry(q, tid, true, count ? count : 1);
        };
        const auto r = CondSleep(*st, e, cv, infinite, micros, release, relock, std::string(what) + " " + Hex(cv), m);
        if (r == X64HybridExecutor::WaitResult::Deadlock) return false;
        Ret(cpu, r == X64HybridExecutor::WaitResult::Ready ? 0 : 2);
        return true;
    };
    reg("_Cnd_wait", [cnd_wait](X64CpuState& cpu, X64HybridExecutor& e) { return cnd_wait(cpu, e, true, 0, "_Cnd_wait"); });
    reg("_Cnd_timedwait", [cnd_wait, until](X64CpuState& cpu, X64HybridExecutor& e) {
        return cnd_wait(cpu, e, false, until(e, e.Arg(2)), "_Cnd_timedwait");
    });
    reg("_Cnd_timedwait_for", [cnd_wait](X64CpuState& cpu, X64HybridExecutor& e) {
        return cnd_wait(cpu, e, false, (e.Arg(2) & 0xFFFFFFFFull) * 1000, "_Cnd_timedwait_for");
    });
    reg("_Thrd_yield", [](X64CpuState&, X64HybridExecutor& e) {
        e.YieldCurrentThread();
        return true;
    });
    reg("_Thrd_sleep_for", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t ms = e.Arg(0) & 0xFFFFFFFFull;
        if (ms == 0) { e.YieldCurrentThread(); return true; }
        return e.BlockCurrentThread([] { return false; }, false, ms * 1000, "_Thrd_sleep_for") !=
               X64HybridExecutor::WaitResult::Deadlock;
    });
    reg("_Thrd_sleep", [until](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t us = until(e, e.Arg(0));
        if (us == 0) { e.YieldCurrentThread(); return true; }
        return e.BlockCurrentThread([] { return false; }, false, us, "_Thrd_sleep") != X64HybridExecutor::WaitResult::Deadlock;
    });
    reg("_Thrd_hardware_concurrency", [](X64CpuState& cpu, X64HybridExecutor&) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        Ret(cpu, static_cast<uint64_t>(std::max(1L, std::min(64L, n))));
        return true;
    });

    // =========================================================================================
    // kernel32 / api-ms-win-core: errors, process, startup

    reg("GetLastError", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, ReadU32(e, e.Teb() + kTebLastError));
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
    // TEB.ClientId.UniqueThread (gs:[0x48]) of the calling guest thread.
    reg("GetCurrentThreadId", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.CurrentThreadId());
        return true;
    });
    // STARTUPINFOW (x64: 104 bytes): cb only, as for a process started without STARTF_* flags.
    reg("GetStartupInfoW", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        return GuestFill(e, p, 0, 104) && e.WriteU32(p, 104);
    });
    // STARTUPINFOA has the same x64 layout and size (104 bytes) as STARTUPINFOW.
    reg("GetStartupInfoA", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        return GuestFill(e, p, 0, 104) && e.WriteU32(p, 104);
    });
    // UINT SetHandleCount(UINT): a no-op since Win32; it returns its argument.
    reg("SetHandleCount", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.Arg(0) & 0xFFFFFFFFull);
        return true;
    });
    // PVOID EncodePointer / DecodePointer (and the Rtl forms): ntdll's scheme, ror64(p ^ cookie, cookie & 63) and its
    // inverse, with one random cookie per process (ProcessCookie). Only the round trip is observable by the guest.
    auto cookie = std::make_shared<uint64_t>(0);
    auto get_cookie = [cookie]() {
        if (*cookie == 0) {
            while (*cookie == 0) *cookie = (static_cast<uint64_t>(arc4random()) << 32) | arc4random();
        }
        return *cookie;
    };
    auto encode = [get_cookie](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t c = get_cookie(), v = e.Arg(0) ^ c;
        const unsigned r = c & 63;
        Ret(cpu, r ? (v >> r) | (v << (64 - r)) : v);
        return true;
    };
    auto decode = [get_cookie](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t c = get_cookie(), v = e.Arg(0);
        const unsigned r = c & 63;
        Ret(cpu, (r ? (v << r) | (v >> (64 - r)) : v) ^ c);
        return true;
    };
    reg("EncodePointer", encode);
    reg("RtlEncodePointer", encode);
    reg("DecodePointer", decode);
    reg("RtlDecodePointer", decode);
    // BOOL HeapSetInformation(HANDLE, HEAP_INFORMATION_CLASS, PVOID, SIZE_T). HeapCompatibilityInformation (0) accepts only
    // HEAP_LFH (2, ULONG); HeapEnableTerminationOnCorruption (1) and HeapOptimizeResources (3, 8-byte struct, Version 1)
    // succeed. The host allocator backs every heap, so nothing changes. Other classes: ERROR_INVALID_PARAMETER.
    reg("HeapSetInformation", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t cls = static_cast<uint32_t>(e.Arg(1));
        const uint64_t info = e.Arg(2), len = e.Arg(3);
        bool ok = false;
        if (cls == 0) {
            uint32_t v = 0;
            ok = info && len >= 4 && e.ReadU32(info, v) && v == 2;
        } else if (cls == 1) {
            ok = true;
        } else if (cls == 3) {
            uint32_t ver = 0;
            ok = info && len >= 8 && e.ReadU32(info, ver) && ver == 1;
        }
        if (!ok) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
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
    reg("TerminateProcess", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (auto it = st->handles.find(e.Arg(0)); it != st->handles.end() && it->second->kind == State::KObject::ChildProcess) {
            const bool ok = it->second->child->Terminate(static_cast<uint32_t>(e.Arg(1)));
            if (!ok) SetLastError(e, kErrorAccessDenied); // it had ended
            Ret(cpu, ok);
            return true;
        }
        if (e.Arg(0) != kCurrentProcessPseudo) { Ret(cpu, 0); SetLastError(e, kErrorInvalidHandle); return true; }
        e.RequestExit(e.Arg(1) & 0xFFFFFFFFull);
        return true;
    });
    reg("OutputDebugStringA", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("OutputDebugStringW", [](X64CpuState&, X64HybridExecutor&) { return true; });

    // ---- time ----
    // GetSystemTimeAsFileTime / GetSystemTime* / time zones: x64_time.cpp (one shared clock).
    RegisterX64TimeShims(ex);
    // RtlGenRandom / BCryptGenRandom / CryptGenRandom / ProcessPrng / rand_s: x64_random.cpp.
    st->random_fill = RegisterX64RandomShims(ex, config.random_seed, [errno_va](X64HybridExecutor& e, uint32_t v) { e.WriteU32(errno_va(e), v); });
    // msvcp140 std::locale family (_Locimp, facets, _Lockit, locale::id): x64_shims_msvcp140_locale.cpp.
    RegisterX64Msvcp140LocaleShims(ex);
    // msvcp140 iostream family (ios_base, basic_ios, basic_streambuf, istream/ostream/iostream, cout/cerr/clog/cin): x64_shims_msvcp140_iostream.cpp.
    RegisterX64Msvcp140IostreamShims(ex);
    // msvcp140 PPL tasks / std::async (task_continuation_context, _ContextCallback, _Schedule_chore...): x64_shims_msvcp140_ppl.cpp.
    RegisterX64Msvcp140PplShims(ex);
    // vcruntime140 RTTI / type_info / std::exception support (__RTDynamicCast, __RTtypeid, __std_*, _purecall): x64_shims_vcruntime_rtti.cpp.
    RegisterX64VcruntimeRttiShims(ex, {[st]() { return st->purecall_handler; }, [st]() { return st->terminate_handler; }});
    // Windows thread pool (CreateThreadpool*, SubmitThreadpoolWork, SetThreadpoolTimer / Wait, TrySubmitThreadpoolCallback,
    // QueueUserWorkItem, RegisterWaitForSingleObject): x64_shims_threadpool.cpp. Callbacks run on guest threads through CallGuest.
    RegisterX64FibersShims(ex);            // fibers (ConvertThreadToFiber, CreateFiber, SwitchToFiber...) and Fls*
    RegisterX64ThreadpoolShims(ex, {[st](uint64_t h, uint32_t tid) -> int32_t {
                                        auto it = st->handles.find(h);
                                        if (it == st->handles.end()) return -1;
                                        if (!IsSignaledFor(*it->second, tid)) return -2;
                                        return SatisfyWait(*it->second, tid) ? 0x80 : 0;
                                    },
                                    [st](uint64_t h) {
                                        auto it = st->handles.find(h);
                                        if (it != st->handles.end() && it->second->kind == State::KObject::Event) it->second->signaled = true;
                                    }});
    // Guest exceptions (KiUserExceptionDispatcher, VEH/SEH, NtContinue, SetUnhandledExceptionFilter...): x64_exceptions.cpp.
    RegisterX64ExceptionShims(ex);
    reg("QueryPerformanceCounter", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 1);
        return e.WriteU64(e.Arg(0), e.ClockTicks()); // 10 MHz
    });
    reg("QueryPerformanceFrequency", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 1);
        return e.WriteU64(e.Arg(0), 10000000ull);
    });
    // NtQueryPerformanceCounter(PLARGE_INTEGER Counter, PLARGE_INTEGER Frequency OPTIONAL), syscall 0x18: the same
    // 10 MHz counter on the virtual clock as QueryPerformanceCounter / _Query_perf_counter (AoMRT's anti-tamper
    // thread 0x1437afe08 calls it directly, from its syscall gadget, in its 60 s check).
    ex.RegisterSyscall("NtQueryPerformanceCounter", [](X64HybridExecutor& e) -> uint32_t {
        const uint64_t counter = e.SyscallArg(0), frequency = e.SyscallArg(1);
        if (!e.WriteU64(counter, e.ClockTicks())) return kStatusAccessViolation;
        if (frequency && !e.WriteU64(frequency, 10000000ull)) return kStatusAccessViolation;
        return kStatusSuccess;
    });
    reg("GetTickCount", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, (VirtualMicros(*st, e) / 1000) & 0xFFFFFFFFull);
        return true;
    });
    reg("GetTickCount64", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, VirtualMicros(*st, e) / 1000);
        return true;
    });
    // BOOL QueryUnbiasedInterruptTime(PULONGLONG): 100 ns units, the same clock (the guest never sleeps).
    reg("QueryUnbiasedInterruptTime", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.Arg(0) && e.WriteU64(e.Arg(0), e.ClockTicks()) ? 1 : 0);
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
    reg("HeapCreate", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, NewHeapHandle(*st, e));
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
    reg("RtlCreateHeap", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, NewHeapHandle(*st, e));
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
    // GetWriteWatch(flags, base, size, PVOID* addresses, PULONG_PTR count, PULONG granularity): 0 ok, ~0u error
    reg("GetWriteWatch", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(0));
        const uint64_t base = e.Arg(1), size = e.Arg(2), array = e.Arg(3), count_p = e.Arg(4), gran_p = e.Arg(5);
        uint64_t cap = 0;
        if ((flags & ~1u) != 0 || !array || !count_p || !gran_p || !e.IsWriteWatchRange(base, size) || !e.ReadU64(count_p, cap)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0xFFFFFFFFull);
            return true;
        }
        const auto pages = e.GetWriteWatch(base, size, static_cast<size_t>(std::min<uint64_t>(cap, 1u << 20)), (flags & 1u) != 0);
        for (size_t i = 0; i < pages.size(); ++i) e.WriteU64(array + i * 8, pages[i]);
        e.WriteU64(count_p, pages.size());
        e.WriteU32(gran_p, static_cast<uint32_t>(X64HybridExecutor::kPageSize));
        Ret(cpu, 0);
        return true;
    });
    reg("ResetWriteWatch", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.IsWriteWatchRange(e.Arg(0), e.Arg(1))) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0xFFFFFFFFull);
            return true;
        }
        e.ResetWriteWatch(e.Arg(0), e.Arg(1));
        Ret(cpu, 0);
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

    // ---- kernel32: ReadProcessMemory / WriteProcessMemory ----
    // BOOL ReadProcessMemory(HANDLE, LPCVOID base, LPVOID buffer, SIZE_T size, SIZE_T* bytes_read) and
    // BOOL WriteProcessMemory(HANDLE, LPVOID base, LPCVOID buffer, SIZE_T size, SIZE_T* bytes_written): only this process
    // exists (its pseudo handle or a Process object; anything else is ERROR_INVALID_HANDLE). The copy goes up to the first
    // unreadable / unwritable byte; a short copy is FALSE with ERROR_PARTIAL_COPY (299) and the count still stored, as
    // NtReadVirtualMemory / NtWriteVirtualMemory report STATUS_PARTIAL_COPY. WriteProcessMemory makes read-only pages (code)
    // writable for the copy on Windows, so a protection never stops it, and it flushes the instruction cache.
    // AoMRT_s.exe's anti-tamper resolves ReadProcessMemory by name hash (FNV-1a 0xf245ce6aaedfae25, a loader export-table
    // walk from 0x1437e4711) with VirtualProtect, GetLocalTime, ... and copies the first 16 bytes of each function (a hook
    // check); a miss is a NULL result and `movups xmm0,[r8]` faults at 0x1437e5036. Published lazily in kernel32 / kernelbase
    // at the first EnumDisplayMonitors (x64_shims_monitor_handle.cpp), not at registration.
    {
        constexpr uint32_t kErrorPartialCopy = 299, kErrorNoAccess = 998;
        auto is_self = [st](uint64_t h) {
            if (h == kCurrentProcessPseudo) return true;
            auto it = st->handles.find(h);
            return it != st->handles.end() && it->second->kind == State::KObject::Process;
        };
        auto copy_process_memory = [is_self](X64CpuState& cpu, X64HybridExecutor& e, bool write) {
            const uint64_t dst_or_src = e.Arg(1), buf = e.Arg(2), size = e.Arg(3), done_p = e.Arg(4);
            if (!is_self(e.Arg(0))) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
            if (size > (1ull << 31)) { SetLastError(e, kErrorNoAccess); Ret(cpu, 0); return true; }
            std::vector<uint8_t> tmp(static_cast<size_t>(size));
            uint64_t copied = 0;
            if (write) {
                // The source is the caller's buffer: an unreadable one is an access violation (ERROR_NOACCESS) up front.
                if (size != 0 && !e.ReadMem(buf, tmp.data(), tmp.size())) { SetLastError(e, kErrorNoAccess); Ret(cpu, 0); return true; }
                if (size != 0 && e.WriteMem(dst_or_src, tmp.data(), tmp.size())) copied = size;
                else while (copied < size && e.WriteMem(dst_or_src + copied, &tmp[static_cast<size_t>(copied)], 1)) ++copied;
                if (copied != 0) e.InvalidateNativeCode(dst_or_src, dst_or_src + copied);
            } else {
                if (size != 0 && e.ReadMem(dst_or_src, tmp.data(), tmp.size())) copied = size;
                else while (copied < size && e.ReadMem(dst_or_src + copied, &tmp[static_cast<size_t>(copied)], 1)) ++copied;
                if (copied != 0 && !e.WriteMem(buf, tmp.data(), static_cast<size_t>(copied))) { SetLastError(e, kErrorNoAccess); Ret(cpu, 0); return true; }
            }
            if (done_p) e.WriteU64(done_p, copied);
            if (copied != size) { SetLastError(e, kErrorPartialCopy); Ret(cpu, 0); return true; }
            Ret(cpu, 1);
            return true;
        };
        reg("ReadProcessMemory", [copy_process_memory](X64CpuState& cpu, X64HybridExecutor& e) { return copy_process_memory(cpu, e, false); });
        reg("WriteProcessMemory", [copy_process_memory](X64CpuState& cpu, X64HybridExecutor& e) { return copy_process_memory(cpu, e, true); });
    }

    // ---- kernel32: Power Request family and SetThreadExecutionState ----
    // HANDLE PowerCreateRequest(PREASON_CONTEXT): Version must be 0 and Flags 0, SIMPLE_STRING (1) or DETAILED_STRING (2);
    // otherwise INVALID_HANDLE_VALUE + ERROR_INVALID_PARAMETER. The REASON_CONTEXT (Version u32, Flags u32, union) is read and
    // not kept. The object lives in the handle table: CloseHandle / (Get|Set)HandleInformation treat it like any other.
    // PowerSetRequest / PowerClearRequest keep a count per request type (0..3). Nothing reaches the host: a Mac game never
    // needs the display or system kept awake by the guest, so the requests are bookkeeping only.
    // SetThreadExecutionState(esFlags): per guest thread; returns the previous state (ES_CONTINUOUS initially); unknown bits
    // return 0 with ERROR_INVALID_PARAMETER. Without ES_CONTINUOUS the flags are one-shot and the kept state does not change.
    // Published lazily in kernel32 / kernelbase at the first EnumDisplayMonitors (x64_shims_monitor_handle.cpp).
    {
        auto power_obj = [st](uint64_t h) -> std::shared_ptr<State::KObject> {
            auto it = st->handles.find(h);
            return it != st->handles.end() && it->second->kind == State::KObject::PowerRequest ? it->second : nullptr;
        };
        reg("PowerCreateRequest", [st](X64CpuState& cpu, X64HybridExecutor& e) {
            uint32_t version = 0, flags = 0;
            if (e.Arg(0) == 0 || !e.ReadU32(e.Arg(0), version) || !e.ReadU32(e.Arg(0) + 4, flags) || version != 0 || flags > 2) {
                SetLastError(e, kErrorInvalidParameter);
                Ret(cpu, ~0ull); // INVALID_HANDLE_VALUE
                return true;
            }
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::PowerRequest;
            Ret(cpu, st->NewHandle(o));
            return true;
        });
        auto power_op = [power_obj](bool set) {
            return [power_obj, set](X64CpuState& cpu, X64HybridExecutor& e) {
                const uint32_t type = static_cast<uint32_t>(e.Arg(1));
                auto o = power_obj(e.Arg(0));
                if (!o) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
                if (type > 3 || (!set && o->power_counts[type] == 0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
                if (set) ++o->power_counts[type]; else --o->power_counts[type];
                Ret(cpu, 1);
                return true;
            };
        };
        reg("PowerSetRequest", power_op(true));
        reg("PowerClearRequest", power_op(false));
        reg("SetThreadExecutionState", [st](X64CpuState& cpu, X64HybridExecutor& e) {
            constexpr uint32_t kEsContinuous = 0x80000000u, kEsKnown = kEsContinuous | 0x1 | 0x2 | 0x4 | 0x40;
            const uint32_t flags = static_cast<uint32_t>(e.Arg(0)), tid = e.CurrentThreadId();
            if (flags & ~kEsKnown) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            auto it = st->thread_execution_state.find(tid);
            const uint32_t prev = it == st->thread_execution_state.end() ? kEsContinuous : it->second;
            if (flags & kEsContinuous) st->thread_execution_state[tid] = flags;
            Ret(cpu, prev);
            return true;
        });
    }

    RegisterNtSyscalls(ex, st);
    RegisterNtFileIo(ex, st);
    RegisterNtSync(ex, st, config.stats);
    RegisterX64NtRegistrySyscalls(ex);

    // ---- TLS (TEB inline slots of each guest thread) ----
    reg("TlsAlloc", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        for (int i = 0; i < kTlsSlots; ++i) {
            if (!st->tls_used[i]) {
                st->tls_used[i] = true;
                for (X64Thread* t : e.Threads()) e.WriteU64(t->teb + kTebTlsSlots + 8 * i, 0); // every thread starts at 0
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
        e.ReadU64(e.Teb() + kTebTlsSlots + 8 * i, v);
        SetLastError(e, kErrorSuccess);
        Ret(cpu, v);
        return true;
    });
    reg("TlsSetValue", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t i = e.Arg(0) & 0xFFFFFFFFull;
        if (i >= kTlsSlots) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        e.WriteU64(e.Teb() + kTebTlsSlots + 8 * i, e.Arg(1));
        Ret(cpu, 1);
        return true;
    });

    // ---- synchronization: a lock another guest thread holds blocks the caller (BlockCurrentThread) ----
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
    // Takes the section for `tid` if it is free or already its own; false when another thread owns it.
    auto try_cs = [](X64HybridExecutor& e, uint64_t cs, uint32_t tid) {
        uint8_t* p = LockWords(e, cs, kCsBytes);
        return p && GuestCsTry(p, tid);
    };
    reg("EnterCriticalSection", [try_cs](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t cs = e.Arg(0);
        const uint32_t tid = e.CurrentThreadId();
        if (try_cs(e, cs, tid)) return true;
        const auto r = e.BlockCurrentThread([&e, cs, tid, try_cs] { return try_cs(e, cs, tid); }, true, 0,
                                            "EnterCriticalSection " + Hex(cs), cs);
        return r == X64HybridExecutor::WaitResult::Ready; // a deadlock stops the run (ShimFailed)
    });
    reg("TryEnterCriticalSection", [try_cs](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, try_cs(e, e.Arg(0), e.CurrentThreadId()) ? 1 : 0);
        return true;
    });
    reg("LeaveCriticalSection", [](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t cs = e.Arg(0);
        if (uint8_t* p = LockWords(e, cs, kCsBytes); p && GuestCsLeave(p)) e.WakeKey(cs);
        return true;
    });
    // SRWLOCK: one pointer. Exclusive owner = 1; shared owners counted in steps of 0x10.
    reg("InitializeSRWLock", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 0); });
    auto srw_try = [](X64HybridExecutor& e, uint64_t lk, bool shared) {
        uint8_t* p = LockWords(e, lk, 8);
        return p && (shared ? GuestSrwTryShared(p) : GuestSrwTryExclusive(p));
    };
    auto srw_release = [](X64HybridExecutor& e, uint64_t lk, bool shared) {
        uint8_t* p = LockWords(e, lk, 8);
        if (!p) return false;
        if (shared) GuestSrwReleaseShared(p);
        else GuestSrwReleaseExclusive(p);
        e.WakeKey(lk);
        return true;
    };
    for (const bool shared : {false, true}) {
        const std::string kind = shared ? "Shared" : "Exclusive";
        reg(("AcquireSRWLock" + kind).c_str(), [srw_try, shared, kind](X64CpuState&, X64HybridExecutor& e) {
            const uint64_t lk = e.Arg(0);
            if (srw_try(e, lk, shared)) return true;
            return e.BlockCurrentThread([&e, lk, srw_try, shared] { return srw_try(e, lk, shared); }, true, 0,
                                        "AcquireSRWLock" + kind + " " + Hex(lk), lk) == X64HybridExecutor::WaitResult::Ready;
        });
        reg(("ReleaseSRWLock" + kind).c_str(), [srw_release, shared](X64CpuState&, X64HybridExecutor& e) { return srw_release(e, e.Arg(0), shared); });
        reg(("TryAcquireSRWLock" + kind).c_str(), [srw_try, shared](X64CpuState& cpu, X64HybridExecutor& e) {
            Ret(cpu, srw_try(e, e.Arg(0), shared) ? 1 : 0);
            return true;
        });
    }
    reg("InitializeConditionVariable", [](X64CpuState&, X64HybridExecutor& e) { return e.WriteU64(e.Arg(0), 0); });
    reg("WakeAllConditionVariable", [st](X64CpuState&, X64HybridExecutor& e) {
        CondWake(*st, e.Arg(0), true);
        return true;
    });
    reg("WakeConditionVariable", [st](X64CpuState&, X64HybridExecutor& e) {
        CondWake(*st, e.Arg(0), false);
        return true;
    });
    // SleepConditionVariableSRW(cv, srw, ms, flags): CONDITION_VARIABLE_LOCKMODE_SHARED (1) = held shared.
    reg("SleepConditionVariableSRW", [st, srw_try, srw_release](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cv = e.Arg(0), lk = e.Arg(1);
        const uint32_t ms = static_cast<uint32_t>(e.Arg(2));
        const bool shared = (e.Arg(3) & 1) != 0;
        auto release = [&e, lk, shared, srw_release] { srw_release(e, lk, shared); };
        auto relock = [&e, lk, shared, srw_try] { return srw_try(e, lk, shared); };
        const auto r = CondSleep(*st, e, cv, ms == 0xFFFFFFFFu, uint64_t{ms} * 1000, release, relock,
                                 "SleepConditionVariableSRW " + Hex(cv), lk);
        if (r == X64HybridExecutor::WaitResult::Deadlock) return false;
        if (r == X64HybridExecutor::WaitResult::Timeout) SetLastError(e, 1460); // ERROR_TIMEOUT
        Ret(cpu, r == X64HybridExecutor::WaitResult::Ready ? 1 : 0);
        return true;
    });
    // SleepConditionVariableCS(cv, cs, ms): the section is left entirely and taken back with the same recursion.
    reg("SleepConditionVariableCS", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cv = e.Arg(0), cs = e.Arg(1);
        const uint32_t ms = static_cast<uint32_t>(e.Arg(2));
        const uint32_t tid = e.CurrentThreadId();
        uint8_t* p = LockWords(e, cs, kCsBytes);
        if (!p) return false;
        const uint32_t rec = GuestCsRecursion(p);
        auto release = [&e, cs, p, rec] { if (GuestCsLeave(p, rec)) e.WakeKey(cs); };
        auto relock = [&e, cs, rec, tid] {
            uint8_t* q = LockWords(e, cs, kCsBytes);
            return q && GuestCsTry(q, tid, rec ? rec : 1);
        };
        const auto r = CondSleep(*st, e, cv, ms == 0xFFFFFFFFu, uint64_t{ms} * 1000, release, relock,
                                 "SleepConditionVariableCS " + Hex(cv), cs);
        if (r == X64HybridExecutor::WaitResult::Deadlock) return false;
        if (r == X64HybridExecutor::WaitResult::Timeout) SetLastError(e, 1460); // ERROR_TIMEOUT
        Ret(cpu, r == X64HybridExecutor::WaitResult::Ready ? 1 : 0);
        return true;
    });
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
        if ((v & 3) == 1) { // another thread is initializing: wait until it completes (or fails and resets)
            const auto r = e.BlockCurrentThread([&e, io, &v] { e.ReadU64(io, v); return (v & 3) != 1; }, true, 0,
                                                "InitOnceBeginInitialize " + Hex(io));
            if (r != X64HybridExecutor::WaitResult::Ready) return false;
            if ((v & 3) == 2) {
                if (pending) e.WriteU32(pending, 0);
                if (ctx) e.WriteU64(ctx, v & ~3ull);
                Ret(cpu, 1);
                return true;
            }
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
    auto new_handle = [st](std::shared_ptr<State::KObject> obj) { return st->NewHandle(std::move(obj)); };
    // Named objects: opening an existing name returns a new handle to it + ERROR_ALREADY_EXISTS.
    auto find_named = [st](const std::string& name, State::KObject::Kind kind) -> std::shared_ptr<State::KObject> {
        if (name.empty()) return nullptr;
        for (auto& [h, o] : st->handles) {
            if (o->name == name && o->kind == kind) return o;
        }
        return nullptr;
    };
    constexpr uint32_t kErrorAlreadyExists = 183;
    auto create_event = [st, new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, bool manual, bool initial, const std::string& win32_name) {
        const std::string name = Win32ObjectName(win32_name);
        // A name another type of object holds: ERROR_INVALID_HANDLE (STATUS_OBJECT_TYPE_MISMATCH).
        if (auto other = FindNamedObject(*st, name, false); other && other->kind != State::KObject::Event) {
            SetLastError(e, kErrorInvalidHandle);
            Ret(cpu, 0);
            return true;
        }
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
        const std::string name = e.Arg(3) ? Utf16ToUtf8(ReadW(e, e.Arg(3))) : std::string();
        return create_event(cpu, e, e.Arg(1) != 0, e.Arg(2) != 0, name);
    });
    reg("CreateEventA", [create_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = e.Arg(3) ? e.ReadCString(e.Arg(3)) : std::string();
        return create_event(cpu, e, e.Arg(1) != 0, e.Arg(2) != 0, name);
    });
    reg("CreateEventExW", [create_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string name = e.Arg(1) ? Utf16ToUtf8(ReadW(e, e.Arg(1))) : std::string();
        const uint64_t flags = e.Arg(2); // CREATE_EVENT_MANUAL_RESET 1, CREATE_EVENT_INITIAL_SET 2
        return create_event(cpu, e, (flags & 1) != 0, (flags & 2) != 0, name);
    });
    auto create_mutex = [st, new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, bool owned, const std::string& win32_name) {
        const std::string name = Win32ObjectName(win32_name);
        // A name another type of object holds: ERROR_INVALID_HANDLE (STATUS_OBJECT_TYPE_MISMATCH).
        if (auto other = FindNamedObject(*st, name, false); other && other->kind != State::KObject::Mutex) {
            SetLastError(e, kErrorInvalidHandle);
            Ret(cpu, 0);
            return true;
        }
        if (auto o = find_named(name, State::KObject::Mutex)) {
            ++o->refs;
            Ret(cpu, new_handle(o));
            SetLastError(e, kErrorAlreadyExists);
            return true;
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Mutex;
        o->signaled = !owned;
        if (owned) { o->owner = e.CurrentThreadId(); o->recursion = 1; }
        o->name = name;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("CreateMutexW", [create_mutex](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_mutex(cpu, e, e.Arg(1) != 0, e.Arg(2) ? Utf16ToUtf8(ReadW(e, e.Arg(2))) : std::string());
    });
    reg("CreateMutexA", [create_mutex](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_mutex(cpu, e, e.Arg(1) != 0, e.Arg(2) ? e.ReadCString(e.Arg(2)) : std::string());
    });
    auto create_semaphore = [st, new_handle, find_named](X64CpuState& cpu, X64HybridExecutor& e, int64_t initial, int64_t max, const std::string& win32_name) {
        const std::string name = Win32ObjectName(win32_name);
        // A name another type of object holds: ERROR_INVALID_HANDLE (STATUS_OBJECT_TYPE_MISMATCH).
        if (auto other = FindNamedObject(*st, name, false); other && other->kind != State::KObject::Semaphore) {
            SetLastError(e, kErrorInvalidHandle);
            Ret(cpu, 0);
            return true;
        }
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
        return create_semaphore(cpu, e, static_cast<int32_t>(e.Arg(1)), static_cast<int32_t>(e.Arg(2)), e.Arg(3) ? Utf16ToUtf8(ReadW(e, e.Arg(3))) : std::string());
    });
    reg("CreateSemaphoreA", [create_semaphore](X64CpuState& cpu, X64HybridExecutor& e) {
        return create_semaphore(cpu, e, static_cast<int32_t>(e.Arg(1)), static_cast<int32_t>(e.Arg(2)), e.Arg(3) ? e.ReadCString(e.Arg(3)) : std::string());
    });
    // ---- kernel32: OpenEvent / OpenMutex / OpenSemaphore (A and W) ----
    // HANDLE OpenEventW(DWORD DesiredAccess, BOOL InheritHandle, LPCWSTR Name): a new handle to the named object of that
    // kind. NULL name: ERROR_INVALID_PARAMETER (87); no such name: ERROR_FILE_NOT_FOUND (2); the name belongs to another
    // type of object: ERROR_INVALID_HANDLE (6). Access rights are not enforced (every object grants all). Handles close
    // with CloseHandle and share the object with the creator. AoMRT_s.exe's anti-tamper resolves OpenEventW by name hash
    // (0xfdf4656c5923183c) and calls it (2 = EVENT_MODIFY_STATE, FALSE, L"DBWIN_BUFFER_READY", then "DBWIN_DATA_READY"): the
    // OutputDebugString monitor protocol, to know if a debugger already listens.
    auto open_named = [st, new_handle](X64CpuState& cpu, X64HybridExecutor& e, State::KObject::Kind kind, bool wide) {
        const uint64_t name_p = e.Arg(2);
        if (name_p == 0) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const std::string win32_name = wide ? Utf16ToUtf8(ReadW(e, name_p)) : e.ReadCString(name_p);
        if (win32_name.empty()) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = FindNamedObject(*st, Win32ObjectName(win32_name), false);
        if (!o) { SetLastError(e, kErrorFileNotFound); Ret(cpu, 0); return true; }
        if (o->kind != kind) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        ++o->refs;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    for (const bool wide : {true, false}) {
        const char* suffix = wide ? "W" : "A";
        reg((std::string("OpenEvent") + suffix).c_str(), [open_named, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            return open_named(cpu, e, State::KObject::Event, wide);
        });
        reg((std::string("OpenMutex") + suffix).c_str(), [open_named, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            return open_named(cpu, e, State::KObject::Mutex, wide);
        });
        reg((std::string("OpenSemaphore") + suffix).c_str(), [open_named, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            return open_named(cpu, e, State::KObject::Semaphore, wide);
        });
    }
    // ---- kernel32: file mappings backed by the paging file (CreateFileMapping / OpenFileMapping / MapViewOfFile) ----
    // The same Section objects NtCreateSection makes (one view at a time, written back on unmap), now with names, so a
    // creator and an opener share them. AoMRT_s.exe's anti-tamper follows OpenEventW with OpenFileMappingW (hash
    // 0x886c65c64792a24c, access FILE_MAP_READ, L"DBWIN_BUFFER") and, when it does not exist, CreateFileMappingW (hash
    // 0x48211b58d6e84138) of the 4 KiB OutputDebugString buffer, then MapViewOfFile: it becomes the debug monitor.
    constexpr uint64_t kInvalidHandleValue = ~0ull;
    constexpr uint32_t kFileMapCopy = 1, kFileMapWrite = 2, kFileMapRead = 4;
    // A file handle maps the file itself (SQLite's WAL index, name.db-shm, is one): PAGE_READWRITE needs a handle with
    // read and write access to a writable path, a size past the end grows the file, size 0 is the whole file.
    auto create_mapping = [st, new_handle](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t file = e.Arg(0), name_p = e.Arg(5);
        const uint32_t protect = static_cast<uint32_t>(e.Arg(2));
        const uint64_t size = (e.Arg(3) & 0xFFFFFFFFull) << 32 | (e.Arg(4) & 0xFFFFFFFFull);
        const uint32_t page = protect & 0xFF, attrs = protect & ~0xFFu;
        if (file != kInvalidHandleValue) {
            auto fail = [&](uint32_t error) { SetLastError(e, error); Ret(cpu, 0); return true; };
            auto it = st->handles.find(file);
            if (it == st->handles.end() || it->second->kind != State::KObject::File || !it->second->file) return fail(kErrorInvalidHandle);
            const auto& f = it->second;
            if (name_p != 0 || (attrs & ~0x8000000u) != 0 || size > (1ull << 32)) return false; // named, SEC_IMAGE...: not modelled
            if (page != 0x02 && page != 0x04 && page != 0x08) return fail(kErrorInvalidParameter);
            const uint32_t need = page == 0x04 ? 0x3u : 0x1u; // FILE_READ_DATA, and FILE_WRITE_DATA for PAGE_READWRITE
            if ((f->file_access & need) != need || f->file_info.IsDirectory() || (page == 0x04 && !f->host_writable))
                return fail(kErrorAccessDenied);
            struct stat sb {};
            if (::fstat(f->file->fd, &sb) != 0) return fail(kErrorAccessDenied);
            const uint64_t file_size = static_cast<uint64_t>(sb.st_size);
            if (size == 0 && file_size == 0) return fail(1006); // ERROR_FILE_INVALID
            if (size > file_size) {
                if (page != 0x04) return fail(kErrorNotEnoughMemory);
                if (::ftruncate(f->file->fd, static_cast<off_t>(size)) != 0) return fail(112); // ERROR_DISK_FULL
            }
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Section;
            o->section_protect = page;
            o->section_file = f->file; // the mapping keeps the file open after CloseHandle(hFile)
            o->section_file_size = size ? size : file_size;
            Ret(cpu, new_handle(o));
            SetLastError(e, kErrorSuccess);
            return true;
        }
        // PAGE_READONLY / PAGE_READWRITE / PAGE_WRITECOPY, with SEC_COMMIT (the default) and nothing else a paging-file
        // mapping of plain data uses; the rest (SEC_IMAGE, SEC_LARGE_PAGES, ...) is ERROR_INVALID_PARAMETER.
        if ((page != 0x02 && page != 0x04 && page != 0x08) || (attrs & ~0x8000000u) != 0 || size == 0 || size > (1ull << 32)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        const std::string name = name_p ? Win32ObjectName(wide ? Utf16ToUtf8(ReadW(e, name_p)) : e.ReadCString(name_p)) : std::string();
        if (!name.empty()) {
            if (auto o = FindNamedObject(*st, name, false)) {
                if (o->kind != State::KObject::Section) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
                ++o->refs; // the existing mapping wins (its size and protection stay)
                Ret(cpu, new_handle(o));
                SetLastError(e, 183); // ERROR_ALREADY_EXISTS
                return true;
            }
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Section;
        o->section_protect = page;
        o->section_bytes.assign(static_cast<size_t>(size), 0);
        o->name = name;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("CreateFileMappingW", [create_mapping](X64CpuState& cpu, X64HybridExecutor& e) { return create_mapping(cpu, e, true); });
    reg("CreateFileMappingA", [create_mapping](X64CpuState& cpu, X64HybridExecutor& e) { return create_mapping(cpu, e, false); });
    // HANDLE OpenFileMappingW(DWORD DesiredAccess, BOOL InheritHandle, LPCWSTR Name). Asking to write (or copy-on-write) a
    // read-only mapping is ERROR_ACCESS_DENIED; the other errors are the ones of OpenEvent.
    auto open_mapping = [st, new_handle](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t name_p = e.Arg(2);
        const uint32_t access = static_cast<uint32_t>(e.Arg(0));
        if (name_p == 0) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const std::string win32_name = wide ? Utf16ToUtf8(ReadW(e, name_p)) : e.ReadCString(name_p);
        if (win32_name.empty()) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = FindNamedObject(*st, Win32ObjectName(win32_name), false);
        if (!o) { SetLastError(e, kErrorFileNotFound); Ret(cpu, 0); return true; }
        if (o->kind != State::KObject::Section) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if ((access & kFileMapWrite) != 0 && (o->section_protect & 0xFF) == 0x02) {
            SetLastError(e, kErrorAccessDenied);
            Ret(cpu, 0);
            return true;
        }
        ++o->refs;
        Ret(cpu, new_handle(o));
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("OpenFileMappingW", [open_mapping](X64CpuState& cpu, X64HybridExecutor& e) { return open_mapping(cpu, e, true); });
    reg("OpenFileMappingA", [open_mapping](X64CpuState& cpu, X64HybridExecutor& e) { return open_mapping(cpu, e, false); });
    // LPVOID MapViewOfFile(HANDLE, DWORD DesiredAccess, DWORD OffsetHigh, DWORD OffsetLow, SIZE_T Bytes)
    // MapViewOfFileEx adds a base address (a NULL one is the same call). Not modelled (the shim stops the run): a fixed
    // address; for a paging-file mapping, an offset or a second simultaneous view; for a file, a view that overlaps
    // another one of the same file when either can write (they would not see each other's bytes).
    auto map_view = [st](X64CpuState& cpu, X64HybridExecutor& e, uint64_t base_hint) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::Section) {
            SetLastError(e, kErrorInvalidHandle);
            Ret(cpu, 0);
            return true;
        }
        auto sec = it->second;
        const uint32_t access = static_cast<uint32_t>(e.Arg(1));
        const uint64_t offset = (e.Arg(2) & 0xFFFFFFFFull) << 32 | (e.Arg(3) & 0xFFFFFFFFull);
        uint64_t bytes = e.Arg(4);
        if (base_hint != 0) return false;
        if (!sec->section_file && (offset != 0 || sec->section_view != 0)) return false;
        const bool section_ro = (sec->section_protect & 0xFF) == 0x02;
        uint32_t protect = 0x02; // PAGE_READONLY
        if (access & kFileMapWrite) protect = 0x04;           // FILE_MAP_WRITE / FILE_MAP_ALL_ACCESS
        else if (access & kFileMapCopy) protect = 0x08;       // FILE_MAP_COPY
        if (section_ro && protect != 0x02) { SetLastError(e, kErrorAccessDenied); Ret(cpu, 0); return true; }
        if (sec->section_file) {
            const uint64_t total = sec->section_file_size;
            if (offset & 0xFFFF) { SetLastError(e, 1132); Ret(cpu, 0); return true; } // ERROR_MAPPED_ALIGNMENT (64 KiB)
            if (bytes == 0 && offset < total) bytes = total - offset;
            if (offset >= total || bytes > total - offset) { SetLastError(e, kErrorAccessDenied); Ret(cpu, 0); return true; }
            struct stat sb {};
            if (::fstat(sec->section_file->fd, &sb) != 0) { SetLastError(e, kErrorAccessDenied); Ret(cpu, 0); return true; }
            State::FileView v;
            v.file = sec->section_file;
            v.dev = static_cast<uint64_t>(sb.st_dev);
            v.inode = static_cast<uint64_t>(sb.st_ino);
            v.offset = offset;
            v.size = bytes;
            v.writable = protect == 0x04;
            for (const auto& [other_base, o] : st->file_views) {
                (void)other_base;
                if (o.dev == v.dev && o.inode == v.inode && (o.writable || v.writable) && o.offset < v.offset + v.size &&
                    v.offset < o.offset + o.size) return false;
            }
            std::vector<uint8_t> data(static_cast<size_t>(bytes), 0);
            e.RunMaybeSlow([&] {
                for (size_t done = 0; done < data.size();) {
                    const ssize_t n = ::pread(v.file->fd, data.data() + done, data.size() - done, static_cast<off_t>(offset + done));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    done += static_cast<size_t>(n);
                }
            }, "MapViewOfFile");
            const uint64_t base = e.VirtualAlloc(0, bytes, X64HybridExecutor::kMemCommit | X64HybridExecutor::kMemReserve, protect);
            if (base == 0) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
            e.WriteMem(base, data.data(), data.size());
            st->file_views[base] = std::move(v);
            Ret(cpu, base);
            SetLastError(e, kErrorSuccess);
            return true;
        }
        const uint64_t total = sec->section_bytes.size();
        if (bytes == 0) bytes = total;
        if (bytes > total) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const uint64_t base = e.VirtualAlloc(0, bytes, X64HybridExecutor::kMemCommit | X64HybridExecutor::kMemReserve, protect);
        if (base == 0) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        e.WriteMem(base, sec->section_bytes.data(), static_cast<size_t>(bytes));
        sec->section_view = base;
        sec->section_view_size = bytes;
        st->section_views[base] = sec;
        Ret(cpu, base);
        SetLastError(e, kErrorSuccess);
        return true;
    };
    reg("MapViewOfFile", [map_view](X64CpuState& cpu, X64HybridExecutor& e) { return map_view(cpu, e, 0); });
    reg("MapViewOfFileEx", [map_view](X64CpuState& cpu, X64HybridExecutor& e) { return map_view(cpu, e, e.Arg(5)); });
    // BOOL UnmapViewOfFile(LPCVOID BaseAddress): the base a MapViewOfFile returned; anything else is
    // ERROR_INVALID_ADDRESS. The view's bytes go back to the mapping (the next view shows them).
    reg("UnmapViewOfFile", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (auto fv = st->file_views.find(e.Arg(0)); fv != st->file_views.end()) {
            const State::FileView& v = fv->second;
            if (v.writable) {
                std::vector<uint8_t> data(static_cast<size_t>(v.size));
                e.ReadMem(fv->first, data.data(), data.size());
                for (size_t done = 0; done < data.size();) {
                    const ssize_t n = ::pwrite(v.file->fd, data.data() + done, data.size() - done, static_cast<off_t>(v.offset + done));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    done += static_cast<size_t>(n);
                }
            }
            e.VirtualFree(fv->first, 0, X64HybridExecutor::kMemRelease);
            st->file_views.erase(fv);
            Ret(cpu, 1);
            SetLastError(e, kErrorSuccess);
            return true;
        }
        auto it = st->section_views.find(e.Arg(0));
        if (it == st->section_views.end()) { SetLastError(e, kErrorInvalidAddress); Ret(cpu, 0); return true; }
        auto sec = it->second;
        e.ReadMem(it->first, sec->section_bytes.data(), static_cast<size_t>(sec->section_view_size));
        e.VirtualFree(it->first, 0, X64HybridExecutor::kMemRelease);
        sec->section_view = 0;
        sec->section_view_size = 0;
        st->section_views.erase(it);
        Ret(cpu, 1);
        SetLastError(e, kErrorSuccess);
        return true;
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
        if (o->owner != e.CurrentThreadId()) { SetLastError(e, 288); Ret(cpu, 0); return true; } // ERROR_NOT_OWNER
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
        if (it == st->handles.end()) { // not a kernel object: maybe a registry key
            if (X64CloseRegistryKeyHandle(e.Arg(0))) { Ret(cpu, 1); return true; }
            SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true;
        }
        if (st->Protected(it->first)) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; } // HANDLE_FLAG_PROTECT_FROM_CLOSE
        if (it->second->kind == State::KObject::FileFind) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; } // closes with FindClose only
        --it->second->refs;
        st->DropHandle(it);
        Ret(cpu, 1);
        return true;
    });
    // BOOL SetHandleInformation(hObject, dwMask, dwFlags): only the bits in dwMask & 3 change. Pseudo handles (-1, -2) are valid
    // and carry no flags (the change is accepted and not kept).
    reg("SetHandleInformation", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        const uint32_t mask = static_cast<uint32_t>(e.Arg(1)) & 0x3, flags = static_cast<uint32_t>(e.Arg(2));
        if (h == kCurrentProcessPseudo || h == kCurrentThreadPseudo) { Ret(cpu, 1); return true; }
        if (!st->handles.count(h)) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        uint32_t& cur = st->handle_flags[h];
        cur = (cur & ~mask) | (flags & mask);
        if (cur == 0) st->handle_flags.erase(h);
        Ret(cpu, 1);
        return true;
    });
    // BOOL GetHandleInformation(hObject, LPDWORD lpdwFlags)
    reg("GetHandleInformation", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), out = e.Arg(1);
        const bool pseudo = h == kCurrentProcessPseudo || h == kCurrentThreadPseudo;
        if (!pseudo && !st->handles.count(h)) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (!out) { SetLastError(e, 87); Ret(cpu, 0); return true; } // ERROR_INVALID_PARAMETER
        const auto it = st->handle_flags.find(h);
        if (!e.WriteU32(out, pseudo || it == st->handle_flags.end() ? 0u : it->second)) { SetLastError(e, 998); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    // kernel32 waits: the same objects and the same blocking wait as the NT services (WaitObjects). A wait that no
    // thread can ever satisfy stops the run (ShimFailed naming the import) instead of hanging.
    auto wait_handles = [get_obj](X64CpuState& cpu, X64HybridExecutor& e, const std::vector<uint64_t>& hs, bool wait_all,
                                  uint32_t timeout_ms, const char* what) {
        std::vector<std::shared_ptr<State::KObject>> objs;
        for (uint64_t h : hs) {
            auto o = get_obj(h);
            if (!o && h != kCurrentProcessPseudo && h != kCurrentThreadPseudo) {
                SetLastError(e, kErrorInvalidHandle);
                Ret(cpu, 0xFFFFFFFFull); // WAIT_FAILED
                return true;
            }
            objs.push_back(o);
        }
        const bool infinite = timeout_ms == 0xFFFFFFFFu;
        uint32_t status = 0;
        std::string desc = what;
        for (uint64_t h : hs) desc += " " + Hex(h);
        const auto r = WaitObjects(e, objs, wait_all, infinite, infinite ? 0 : uint64_t{timeout_ms} * 1000, desc, status);
        if (r == X64HybridExecutor::WaitResult::Deadlock) return false; // INFINITE wait nothing can satisfy
        Ret(cpu, status); // WAIT_OBJECT_0 + i, WAIT_ABANDONED_0 + i, WAIT_TIMEOUT
        return true;
    };
    reg("WaitForSingleObject", [wait_handles](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_handles(cpu, e, {e.Arg(0)}, false, static_cast<uint32_t>(e.Arg(1)), "WaitForSingleObject");
    });
    reg("WaitForSingleObjectEx", [wait_handles](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_handles(cpu, e, {e.Arg(0)}, false, static_cast<uint32_t>(e.Arg(1)), "WaitForSingleObjectEx");
    });
    // WaitForMultipleObjects(Ex)(nCount, lpHandles, bWaitAll, dwMilliseconds[, bAlertable])
    auto wait_multiple = [wait_handles](X64CpuState& cpu, X64HybridExecutor& e, const char* what) {
        const uint32_t n = static_cast<uint32_t>(e.Arg(0));
        if (n == 0 || n > 64) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0xFFFFFFFFull); return true; }
        std::vector<uint64_t> hs(n);
        for (uint32_t i = 0; i < n; ++i) e.ReadU64(e.Arg(1) + 8ull * i, hs[i]);
        return wait_handles(cpu, e, hs, static_cast<uint32_t>(e.Arg(2)) != 0, static_cast<uint32_t>(e.Arg(3)), what);
    };
    reg("WaitForMultipleObjects", [wait_multiple](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_multiple(cpu, e, "WaitForMultipleObjects");
    });
    reg("WaitForMultipleObjectsEx", [wait_multiple](X64CpuState& cpu, X64HybridExecutor& e) {
        return wait_multiple(cpu, e, "WaitForMultipleObjectsEx");
    });
    // HRESULT CoWaitForMultipleHandles(DWORD dwFlags, DWORD dwTimeout, ULONG cHandles, LPHANDLE pHandles, LPDWORD lpdwindex):
    // no message pump to dispatch (the guest has no COM calls pending), so it is WaitForMultipleObjects(any) + the index.
    reg("CoWaitForMultipleHandles", [wait_handles](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t n = static_cast<uint32_t>(e.Arg(2));
        const uint64_t idx_p = e.Arg(4);
        if (n == 0 || n > 64 || !idx_p) { Ret(cpu, 0x80070057ull); return true; } // E_INVALIDARG
        std::vector<uint64_t> hs(n);
        for (uint32_t i = 0; i < n; ++i) e.ReadU64(e.Arg(3) + 8ull * i, hs[i]);
        const uint32_t timeout = static_cast<uint32_t>(e.Arg(1));
        const bool all = false;
        if (!wait_handles(cpu, e, hs, all, timeout, "CoWaitForMultipleHandles")) return false;
        const uint32_t st = static_cast<uint32_t>(cpu.gpr[X64CpuState::RAX]);
        if (st < n) { e.WriteU32(idx_p, st); Ret(cpu, 0); }                  // S_OK
        else if (st >= 0x80 && st < 0x80 + n) { e.WriteU32(idx_p, st - 0x80); Ret(cpu, 0); } // abandoned mutex: still signaled
        else if (st == 0x102) Ret(cpu, 0x8001011Full);                       // WAIT_TIMEOUT -> RPC_E_TIMEOUT
        else Ret(cpu, 0x80004005ull);                                        // E_FAIL
        return true;
    });
    // Sleep / SleepEx: only the caller sleeps (virtual deadline in serial mode); Sleep(0) and SwitchToThread yield.
    auto sleep_ms = [](X64HybridExecutor& e, uint32_t ms) {
        if (ms == 0) { e.YieldCurrentThread(); return true; }
        const bool infinite = ms == 0xFFFFFFFFu;
        return e.BlockCurrentThread([] { return false; }, infinite, infinite ? 0 : uint64_t{ms} * 1000, "Sleep") !=
               X64HybridExecutor::WaitResult::Deadlock;
    };
    reg("Sleep", [sleep_ms](X64CpuState&, X64HybridExecutor& e) { return sleep_ms(e, static_cast<uint32_t>(e.Arg(0))); });
    reg("SleepEx", [sleep_ms](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 0); // no APC yet: WAIT_IO_COMPLETION never
        return sleep_ms(e, static_cast<uint32_t>(e.Arg(0)));
    });
    reg("SwitchToThread", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.YieldCurrentThread() ? 1 : 0);
        return true;
    });

    // ---- threads: guest threads on their own host pthreads (NewGuestThread) ----
    auto create_thread = [st, stats](X64HybridExecutor& e, uint64_t stack, uint64_t start, uint64_t param, uint32_t flags, uint64_t tid_out) {
        uint32_t id = 0;
        X64HybridExecutor::ThreadOptions opt;
        opt.suspended = (flags & 4) != 0;                                   // CREATE_SUSPENDED
        opt.stack_size = (flags & 0x10000) ? stack : (stack > 0x100000 ? stack : 0); // STACK_SIZE_PARAM_IS_A_RESERVATION
        const uint64_t h = NewGuestThread(e, *st, stats, start, param, &id, opt);
        if (h == 0) { SetLastError(e, kErrorNotEnoughMemory); return uint64_t{0}; }
        if (tid_out) e.WriteU32(tid_out, id);
        return h;
    };
    // CreateThread(lpThreadAttributes, dwStackSize, lpStartAddress, lpParameter, dwCreationFlags, lpThreadId)
    reg("CreateThread", [create_thread](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, create_thread(e, e.Arg(1), e.Arg(2), e.Arg(3), static_cast<uint32_t>(e.Arg(4)), e.Arg(5)));
        return true;
    });
    // _beginthreadex(security, stack_size, start_address, arglist, initflag, thrdaddr)
    reg("_beginthreadex", [create_thread](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(2) == 0) { Ret(cpu, 0); return true; } // EINVAL
        Ret(cpu, create_thread(e, e.Arg(1), e.Arg(2), e.Arg(3), static_cast<uint32_t>(e.Arg(4)), e.Arg(5)));
        return true;
    });
    auto thread_obj = [get_obj](X64HybridExecutor& e, uint64_t h) -> X64Thread* {
        if (h == kCurrentThreadPseudo) return &e.CurrentThread();
        auto o = get_obj(h);
        return o && o->kind == State::KObject::Thread ? e.FindThread(o->thread_id) : nullptr;
    };
    reg("ResumeThread", [thread_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        X64Thread* t = thread_obj(e, e.Arg(0));
        if (!t) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0xFFFFFFFFull); return true; }
        Ret(cpu, e.ResumeGuestThread(*t)); // previous suspend count
        return true;
    });
    reg("SuspendThread", [thread_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        X64Thread* t = thread_obj(e, e.Arg(0));
        if (!t || t->state == X64Thread::State::Finished) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0xFFFFFFFFull); return true; }
        const uint32_t previous = t->suspend_count;
        Ret(cpu, previous);
        if (t == &e.CurrentThread() && e.Threads().size() == 1) return false; // nobody could resume it
        e.SuspendGuestThread(*t);
        cpu.gpr[R::RAX] = previous; // SuspendGuestThread on itself ran other threads meanwhile
        return true;
    });
    // BOOL GetThreadContext(hThread, LPCONTEXT) / SetThreadContext(hThread, const CONTEXT*): the same helpers as the
    // NT services; FALSE + ERROR_INVALID_HANDLE for a bad handle, ERROR_NOACCESS for a bad CONTEXT.
    for (const bool set : {false, true}) {
        reg(set ? "SetThreadContext" : "GetThreadContext", [st, thread_obj, set](X64CpuState& cpu, X64HybridExecutor& e) {
            constexpr uint32_t kErrorNoAccess = 998, kErrorGenFailure = 31;
            X64Thread* t = thread_obj(e, e.Arg(0));
            if (!t) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
            uint32_t status;
            {
                std::lock_guard<std::mutex> lock(st->debug_regs_mu);
                X64DebugRegisters& dr = st->debug_regs[t->id];
                status = e.Arg(1) == 0 ? 0xC0000005 : set ? X64SetThreadContext(e, *t, e.Arg(1), dr, 1) : X64GetThreadContext(e, *t, e.Arg(1), dr);
            }
            if (status == 0) {
                // A self-set with CONTEXT_CONTROL resumed at the new Rip (ResumeGuest): RAX is the context's already.
                uint32_t flags = 0;
                e.ReadU32(e.Arg(1) + 0x30, flags);
                const bool resumed = set && t == &e.CurrentThread() && (flags & 0x100001u) == 0x100001u;
                if (!resumed) Ret(cpu, 1);
                return true;
            }
            SetLastError(e, status == 0xC0000005 ? kErrorNoAccess : kErrorGenFailure);
            Ret(cpu, 0);
            return true;
        });
    }
    // ExitThread / _endthreadex / RtlExitUserThread: the calling thread ends here (on the main thread, the process).
    for (const char* name : {"ExitThread", "_endthreadex", "RtlExitUserThread"}) {
        reg(name, [](X64CpuState&, X64HybridExecutor& e) {
            e.ExitCurrentThread(static_cast<uint32_t>(e.Arg(0)));
            return true;
        });
    }
    // BOOL TerminateThread(HANDLE hThread, DWORD dwExitCode): terminates the target guest thread and signals its handle.
    reg("TerminateThread", [thread_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        X64Thread* t = thread_obj(e, e.Arg(0));
        static const bool at_trace = std::getenv("MACKY_AT_TRACE") != nullptr;
        if (at_trace) {
            std::fprintf(stderr, "[at_trace] tid=0x%x TerminateThread h=0x%llx -> target_tid=0x%x exit=0x%x\n",
                         e.CurrentThreadId(), (unsigned long long)e.Arg(0), t ? t->id : 0u,
                         static_cast<uint32_t>(e.Arg(1)));
            std::fflush(stderr);
        }
        if (!t) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        e.TerminateGuestThread(*t, static_cast<uint32_t>(e.Arg(1)));
        return true;
    });
    // GetExitCodeThread(hThread, lpExitCode): STILL_ACTIVE (0x103) until the thread ends.
    reg("GetExitCodeThread", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        uint32_t code = 0x103;
        if (h != kCurrentThreadPseudo) {
            auto o = get_obj(h);
            if (!o || o->kind != State::KObject::Thread) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
            code = o->exit_code;
        }
        Ret(cpu, e.WriteU32(e.Arg(1), code) ? 1 : 0);
        return true;
    });
    // msvcp140 <xthreads.h> thread handles. _Thrd_t is { HANDLE _Hnd; unsigned _Id; } (16 bytes, so the x64 ABI passes a
    // POINTER to the caller's copy in rcx). _Thrd_result: 0 success, 4 error. Both close the handle exactly like CloseHandle.
    reg("_Thrd_detach", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t h = 0;
        auto it = e.ReadU64(e.Arg(0), h) ? st->handles.find(h) : st->handles.end();
        if (it == st->handles.end() || st->Protected(h)) { Ret(cpu, 4); return true; }
        --it->second->refs;
        st->DropHandle(it);
        Ret(cpu, 0);
        return true;
    });
    // _Thrd_join(_Thrd_t* thr, int* code): waits (INFINITE) for the thread, stores its exit code, closes the handle.
    reg("_Thrd_join", [st, get_obj, wait_handles](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t h = 0;
        if (!e.ReadU64(e.Arg(0), h)) { Ret(cpu, 4); return true; }
        const uint64_t code_va = e.Arg(1);
        auto o = get_obj(h);
        if (!o || o->kind != State::KObject::Thread) { Ret(cpu, 4); return true; }
        if (!wait_handles(cpu, e, {h}, false, 0xFFFFFFFFu, "_Thrd_join")) return false; // deadlock: stop the run
        if (cpu.gpr[X64CpuState::RAX] != 0) { Ret(cpu, 4); return true; } // not WAIT_OBJECT_0
        if (code_va) e.WriteU32(code_va, o->exit_code);
        auto it = st->handles.find(h);
        if (it != st->handles.end()) { --it->second->refs; st->DropHandle(it); }
        Ret(cpu, 0);
        return true;
    });
    // 100 ns ticks since 1970-01-01 UTC (std::chrono::system_clock).
    reg("_Xtime_get_ticks", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, e.SystemFileTime() - 116444736000000000ull);
        return true;
    });
    // notify_all_at_thread_exit: the (cnd, mtx) pairs a thread registered. _Cnd_do_broadcast_at_thread_exit (called by the
    // std::thread start routine after the user function) unlocks each mutex the thread still owns and broadcasts.
    reg("_Cnd_register_at_thread_exit", [st](X64CpuState&, X64HybridExecutor& e) {
        st->cnd_at_exit[e.CurrentThreadId()].push_back({e.Arg(0), e.Arg(1)});
        return true;
    });
    reg("_Cnd_unregister_at_thread_exit", [st](X64CpuState&, X64HybridExecutor& e) {
        auto it = st->cnd_at_exit.find(e.CurrentThreadId());
        if (it == st->cnd_at_exit.end()) return true;
        auto& v = it->second;
        for (auto r = v.begin(); r != v.end(); ++r)
            if (r->second == e.Arg(0)) { v.erase(r); break; } // arg0 = the mutex
        if (v.empty()) st->cnd_at_exit.erase(it);
        return true;
    });
    reg("_Cnd_do_broadcast_at_thread_exit", [st](X64CpuState&, X64HybridExecutor& e) {
        auto it = st->cnd_at_exit.find(e.CurrentThreadId());
        if (it == st->cnd_at_exit.end()) return true;
        const auto list = std::move(it->second);
        st->cnd_at_exit.erase(it);
        for (const auto& [cnd, mtx] : list) {
            uint32_t owner = 0, count = 0;
            if (mtx && e.ReadU32(mtx + 0x48, owner) && e.ReadU32(mtx + 0x4C, count) && count != 0 &&
                owner == e.CurrentThreadId()) {
                e.WriteU32(mtx + 0x4C, 0);
                e.WriteU32(mtx + 0x48, 0xFFFFFFFFu);
            }
            CondWake(*st, cnd, true);
        }
        return true;
    });
    // ---- timer queues (kernel32 / kernelbase: CreateTimerQueue and siblings) ----
    // A queue is served by one guest worker thread (a real guest thread of the executor, created with the queue's first timer,
    // started at the private import MackyTimerQueueWorker so its start routine is a shim). The worker blocks on the virtual
    // clock (BlockCurrentThread, so a Change / Delete wakes it at once and a sleeping guest lets the clock jump to the deadline)
    // and runs each due callback as WAITORTIMERCALLBACK(Parameter, TimerOrWaitFired = TRUE) through CallGuest. It leaves when
    // its queue is deleted; a queue still alive when the executor stops is killed with the other guest threads (StopThreads),
    // so nothing is left hanging. Deviations: one worker per queue (Windows uses the process thread pool), so two timers of a
    // queue never run concurrently; WT_EXECUTEINTIMERTHREAD and the other flags are accepted and have no further effect.
    constexpr uint32_t kErrorIoPending = 997;
    constexpr uint32_t kTimerInfinite = 0xFFFFFFFFu;
    auto signal_event = [get_obj](uint64_t h) {
        auto o = get_obj(h);
        if (o && o->kind == State::KObject::Event) o->signaled = true;
    };
    // A live queue by handle (a deleted one is invalid); NULL is the default queue, made at its first timer.
    auto find_queue = [st](uint64_t h) -> std::shared_ptr<State::TimerQueue> {
        auto it = st->timer_queues.find(h);
        return it == st->timer_queues.end() || it->second->deleted ? nullptr : it->second;
    };
    constexpr const char* kTimerWorker = "MackyTimerQueueWorker";
    reg(kTimerWorker, [st, signal_event](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, 0);
        auto qit = st->timer_queues.find(e.Arg(0));
        if (qit == st->timer_queues.end()) return true;
        const std::shared_ptr<State::TimerQueue> q = qit->second;
        q->worker_tid = e.CurrentThreadId();
        auto queue_done = [&] {
            if (q->deleted && q->running == 0 && q->completion) {
                signal_event(q->completion);
                q->completion = 0;
            }
        };
        while (!q->deleted) {
            std::shared_ptr<State::TimerQueueTimer> next;
            for (auto& t : q->timers)
                if (t->active && (!next || t->due_us < next->due_us)) next = t;
            const uint64_t now = e.VirtualNow();
            if (!next || next->due_us > now) {
                const bool idle = !next;
                const auto r = e.BlockCurrentThread(
                    [q] {
                        if (!q->deleted && !q->dirty) return false;
                        q->dirty = false;
                        return true;
                    },
                    idle, idle ? 0 : next->due_us - now, "timer queue");
                if (r == X64HybridExecutor::WaitResult::Deadlock) break;
                if (r == X64HybridExecutor::WaitResult::Ready) continue; // added / changed / deleted: look again
            }
            // `next` is due. A one-shot disarms (it stays valid until deleted); a periodic one is due again one period after
            // its previous due time, never in the past (a slow callback does not queue a burst).
            if (next->period_ms) next->due_us = std::max(next->due_us + uint64_t{next->period_ms} * 1000, e.VirtualNow() + 1);
            else next->active = false;
            ++next->running;
            ++q->running;
            e.CallGuest(next->callback, {next->param, 1}); // TimerOrWaitFired = TRUE for a timer
            const bool failed = e.GuestCallFailed();
            --next->running;
            --q->running;
            if (next->running == 0 && next->completion) {
                signal_event(next->completion);
                next->completion = 0;
            }
            queue_done();
            if (failed) return false;
        }
        queue_done();
        auto it = st->timer_queues.find(q->handle);
        if (it != st->timer_queues.end() && it->second == q && q->handle != 0) st->timer_queues.erase(it);
        return true;
    });
    // HANDLE CreateTimerQueue(void)
    reg("CreateTimerQueue", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.HeapAlloc(16, true); // an opaque guest pointer, as the heap block Windows hands out
        if (!h) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        auto q = std::make_shared<State::TimerQueue>();
        q->handle = h;
        st->timer_queues[h] = q;
        Ret(cpu, h);
        return true;
    });
    // BOOL CreateTimerQueueTimer(PHANDLE phNewTimer, HANDLE TimerQueue, WAITORTIMERCALLBACK Callback, PVOID Parameter,
    //                            DWORD DueTime, DWORD Period, ULONG Flags)
    reg("CreateTimerQueueTimer", [st, find_queue](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out = e.Arg(0), qh = e.Arg(1), cb = e.Arg(2), param = e.Arg(3);
        const uint32_t due = static_cast<uint32_t>(e.Arg(4)), period = static_cast<uint32_t>(e.Arg(5));
        if (!out || !cb) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::shared_ptr<State::TimerQueue> q;
        if (qh == 0) {
            auto& slot = st->timer_queues[0]; // the process default queue, never deleted
            if (!slot) { slot = std::make_shared<State::TimerQueue>(); }
            q = slot;
        } else {
            q = find_queue(qh);
        }
        if (!q) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        const uint64_t th = e.HeapAlloc(16, true);
        if (!th) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        auto t = std::make_shared<State::TimerQueueTimer>();
        t->handle = th;
        t->queue = q;
        t->callback = cb;
        t->param = param;
        t->period_ms = period;
        t->active = due != kTimerInfinite;
        t->due_us = e.VirtualNow() + (t->active ? uint64_t{due} * 1000 : 0);
        if (!e.WriteU64(out, th)) { SetLastError(e, 998); Ret(cpu, 0); return true; } // ERROR_NOACCESS
        if (!q->worker_started) {
            X64Thread* w = e.CreateGuestThread(e.AddImportTrampoline("kernel32.dll", kTimerWorker), q->handle, {});
            if (!w) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
            q->worker_started = true;
            q->worker_tid = w->id;
        }
        q->timers.push_back(t);
        st->timer_handles[th] = t;
        q->dirty = true;
        Ret(cpu, 1);
        return true;
    });
    // The (queue, timer) pair of Change / Delete: NULL queue = the default one. A bad queue is ERROR_INVALID_HANDLE, a timer
    // that does not exist (never made, deleted, or of another queue) ERROR_INVALID_PARAMETER.
    auto find_timer = [st, find_queue](X64HybridExecutor& e, uint64_t qh, uint64_t th,
                                       std::shared_ptr<State::TimerQueueTimer>& t) {
        if (qh != 0 && !find_queue(qh)) { SetLastError(e, kErrorInvalidHandle); return false; }
        auto it = st->timer_handles.find(th);
        if (it == st->timer_handles.end() || it->second->queue->handle != qh) { SetLastError(e, kErrorInvalidParameter); return false; }
        t = it->second;
        return true;
    };
    // BOOL ChangeTimerQueueTimer(HANDLE TimerQueue, HANDLE Timer, ULONG DueTime, ULONG Period)
    reg("ChangeTimerQueueTimer", [find_timer](X64CpuState& cpu, X64HybridExecutor& e) {
        std::shared_ptr<State::TimerQueueTimer> t;
        if (!find_timer(e, e.Arg(0), e.Arg(1), t)) { Ret(cpu, 0); return true; }
        const uint32_t due = static_cast<uint32_t>(e.Arg(2));
        t->active = due != kTimerInfinite;
        t->due_us = e.VirtualNow() + (t->active ? uint64_t{due} * 1000 : 0);
        t->period_ms = static_cast<uint32_t>(e.Arg(3));
        t->queue->dirty = true;
        Ret(cpu, 1);
        return true;
    });
    // BOOL DeleteTimerQueueTimer(HANDLE TimerQueue, HANDLE Timer, HANDLE CompletionEvent)
    // No callback running: TRUE (a CompletionEvent is signaled at once). A callback running: NULL event -> FALSE + ERROR_IO_PENDING,
    // INVALID_HANDLE_VALUE -> waits for it to end, then TRUE (from the callback itself that would deadlock on Windows: here it is
    // FALSE + ERROR_IO_PENDING), an event handle -> FALSE + ERROR_IO_PENDING and the event is signaled when the callback ends.
    reg("DeleteTimerQueueTimer", [st, find_timer, signal_event](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t qh = e.Arg(0), th = e.Arg(1), evt = e.Arg(2);
        std::shared_ptr<State::TimerQueueTimer> t;
        if (!find_timer(e, qh, th, t)) { Ret(cpu, 0); return true; }
        auto& q = t->queue;
        q->timers.erase(std::remove(q->timers.begin(), q->timers.end(), t), q->timers.end());
        st->timer_handles.erase(th);
        t->active = false;
        q->dirty = true;
        if (t->running == 0) {
            if (evt != 0 && evt != ~0ull) signal_event(evt);
            Ret(cpu, 1);
            return true;
        }
        if (evt == ~0ull && e.CurrentThreadId() != q->worker_tid) {
            e.BlockCurrentThread([t] { return t->running == 0; }, true, 0, "DeleteTimerQueueTimer (callback running)");
            Ret(cpu, 1);
            return true;
        }
        if (evt != 0 && evt != ~0ull) t->completion = evt;
        SetLastError(e, kErrorIoPending);
        Ret(cpu, 0);
        return true;
    });
    // BOOL DeleteTimerQueueEx(HANDLE TimerQueue, HANDLE CompletionEvent): the same completion rules, for every timer of the queue.
    auto delete_queue = [st, find_queue, signal_event](X64CpuState& cpu, X64HybridExecutor& e, uint64_t qh, uint64_t evt) {
        auto q = qh ? find_queue(qh) : nullptr; // NULL: the default queue cannot be deleted
        if (!q) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        q->deleted = true;
        q->dirty = true;
        st->timer_queues.erase(qh);
        for (auto& t : q->timers) {
            st->timer_handles.erase(t->handle);
            t->active = false;
        }
        q->timers.clear();
        if (q->running == 0) {
            if (evt != 0 && evt != ~0ull) signal_event(evt);
            Ret(cpu, 1);
            return true;
        }
        if (evt == ~0ull && e.CurrentThreadId() != q->worker_tid) {
            e.BlockCurrentThread([q] { return q->running == 0; }, true, 0, "DeleteTimerQueueEx (callbacks running)");
            Ret(cpu, 1);
            return true;
        }
        if (evt != 0 && evt != ~0ull) q->completion = evt;
        SetLastError(e, kErrorIoPending);
        Ret(cpu, 0);
        return true;
    };
    reg("DeleteTimerQueueEx", [delete_queue](X64CpuState& cpu, X64HybridExecutor& e) { return delete_queue(cpu, e, e.Arg(0), e.Arg(1)); });
    // BOOL DeleteTimerQueue(HANDLE TimerQueue) = DeleteTimerQueueEx(TimerQueue, NULL)
    reg("DeleteTimerQueue", [delete_queue](X64CpuState& cpu, X64HybridExecutor& e) { return delete_queue(cpu, e, e.Arg(0), 0); });

    // BOOL SetThreadPriority(hThread, nPriority): kept per thread; TIME_CRITICAL changes the schedule (PickNext). In a process
    // of normal class the levels are IDLE (-15), LOWEST..HIGHEST (-2..2) and TIME_CRITICAL (15), plus the background mode.
    auto thread_of = [thread_obj](X64HybridExecutor& e, uint64_t h) { return h == kCurrentThreadPseudo ? &e.CurrentThread() : thread_obj(e, h); };
    reg("SetThreadPriority", [thread_of](X64CpuState& cpu, X64HybridExecutor& e) {
        X64Thread* t = thread_of(e, e.Arg(0));
        const int32_t p = static_cast<int32_t>(e.Arg(1));
        if (!t) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (p == 0x10000 || p == 0x20000) { Ret(cpu, 1); return true; } // THREAD_MODE_BACKGROUND_BEGIN / END: the level stays
        if (p != -15 && p != 15 && (p < -2 || p > 2)) { SetLastError(e, 87); Ret(cpu, 0); return true; } // ERROR_INVALID_PARAMETER
        __atomic_store_n(&t->priority, p, __ATOMIC_RELAXED); // its own thread reads it on the way to the executor lock
        Ret(cpu, 1);
        return true;
    });
    reg("GetThreadPriority", [thread_of](X64CpuState& cpu, X64HybridExecutor& e) {
        X64Thread* t = thread_of(e, e.Arg(0));
        if (!t) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0x7FFFFFFF); return true; } // THREAD_PRIORITY_ERROR_RETURN
        Ret(cpu, static_cast<uint32_t>(t->priority));
        return true;
    });
    reg("SetThreadDescription", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; }); // S_OK
    reg("SetThreadAffinityMask", [](X64CpuState& cpu, X64HybridExecutor&) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        if (n > 63) n = 63;
        Ret(cpu, (1ull << n) - 1); // previous mask: all processors
        return true;
    });
    reg("SetThreadIdealProcessor", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    // HANDLE OpenProcess(access, inherit, pid) / OpenThread(access, inherit, tid): the same objects as NtOpenProcess /
    // NtOpenThread (this process; System is ERROR_ACCESS_DENIED; unknown ids ERROR_INVALID_PARAMETER).
    reg("OpenProcess", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t pid = static_cast<uint32_t>(e.Arg(2));
        if (pid == X64HybridExecutor::kGuestProcessId) {
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Process;
            Ret(cpu, st->NewHandle(o));
            return true;
        }
        SetLastError(e, pid == 4 ? kErrorAccessDenied : kErrorInvalidParameter);
        Ret(cpu, 0);
        return true;
    });
    reg("OpenThread", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t tid = static_cast<uint32_t>(e.Arg(2));
        bool found = false;
        for (X64Thread* t : e.Threads()) found = found || t->id == tid;
        if (!found) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Thread;
        o->thread_id = tid;
        Ret(cpu, st->NewHandle(o));
        return true;
    });
    reg("GetThreadId", [get_obj](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        if (h == kCurrentThreadPseudo) { Ret(cpu, e.CurrentThreadId()); return true; }
        auto o = get_obj(h);
        if (!o || o->kind != State::KObject::Thread) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        Ret(cpu, o->thread_id);
        return true;
    });

    // ---- process token + SIDs (advapi32 / kernelbase) ----
    // The guest's one account: S-1-5-21-1000-2000-3000-1001, medium integrity (S-1-16-8192), session 1, not elevated.
    auto make_sid = [](uint8_t authority, std::initializer_list<uint32_t> subs) {
        std::vector<uint8_t> sid = {1, static_cast<uint8_t>(subs.size()), 0, 0, 0, 0, 0, authority};
        for (uint32_t sub : subs)
            for (int i = 0; i < 4; ++i) sid.push_back(static_cast<uint8_t>(sub >> (8 * i)));
        return sid;
    };
    // Reads the SID at `p` (revision 1, at most 15 sub authorities); false for anything else.
    auto read_sid = [](X64HybridExecutor& e, uint64_t p, std::vector<uint8_t>& out) {
        uint8_t hdr[8] = {};
        if (!p || !e.ReadMem(p, hdr, 8) || hdr[0] != 1 || hdr[1] > 15) return false;
        out.assign(8 + 4u * hdr[1], 0);
        return e.ReadMem(p, out.data(), out.size());
    };
    auto sid_text = [](const std::vector<uint8_t>& sid) {
        uint64_t auth = 0;
        for (int i = 2; i < 8; ++i) auth = (auth << 8) | sid[i];
        std::string s = "S-1-";
        if (auth >= (1ull << 32)) {
            char b[24];
            std::snprintf(b, sizeof(b), "0x%012llX", static_cast<unsigned long long>(auth));
            s += b;
        } else {
            s += std::to_string(auth);
        }
        for (uint8_t i = 0; i < sid[1]; ++i) {
            uint32_t sub = 0;
            std::memcpy(&sub, &sid[8 + 4u * i], 4);
            s += "-" + std::to_string(sub);
        }
        return s;
    };
    // BOOL OpenProcessToken(HANDLE Process, DWORD Access, PHANDLE Token): this process only.
    reg("OpenProcessToken", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), out = e.Arg(2);
        auto it = st->handles.find(h);
        const bool proc = h == kCurrentProcessPseudo || (it != st->handles.end() && it->second->kind == State::KObject::Process);
        if (!proc) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (!out) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::Token;
        e.WriteU64(out, st->NewHandle(o));
        Ret(cpu, 1);
        return true;
    });
    // BOOL OpenThreadToken(HANDLE Thread, DWORD Access, BOOL OpenAsSelf, PHANDLE Token): threads do not impersonate.
    reg("OpenThreadToken", [](X64CpuState& cpu, X64HybridExecutor& e) {
        SetLastError(e, 1008); // ERROR_NO_TOKEN
        Ret(cpu, 0);
        return true;
    });
    // BOOL GetTokenInformation(HANDLE Token, TOKEN_INFORMATION_CLASS, PVOID Info, DWORD Length, PDWORD ReturnLength)
    reg("GetTokenInformation", [st, make_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), out = e.Arg(2), ret_p = e.Arg(4);
        const uint32_t cls = static_cast<uint32_t>(e.Arg(1)), len = static_cast<uint32_t>(e.Arg(3));
        auto it = st->handles.find(h);
        if (it == st->handles.end() || it->second->kind != State::KObject::Token) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        if (!ret_p) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::vector<uint8_t> data;
        auto put_u32 = [&](uint32_t v) { data.assign(4, 0); std::memcpy(data.data(), &v, 4); };
        // SID_AND_ATTRIBUTES (16 bytes: PSID at +0, Attributes at +8) followed by the SID.
        auto sid_and_attrs = [&](const std::vector<uint8_t>& sid, uint32_t attrs) {
            data.assign(16 + sid.size(), 0);
            std::memcpy(data.data() + 16, sid.data(), sid.size());
            std::memcpy(data.data() + 8, &attrs, 4);
        };
        switch (cls) {
            case 1:  sid_and_attrs(make_sid(5, {21, 1000, 2000, 3000, 1001}), 0); break; // TokenUser
            case 12: put_u32(1); break;                                                   // TokenSessionId
            case 18: put_u32(1); break;                                                   // TokenElevationType: Default
            case 20: put_u32(0); break;                                                   // TokenElevation: not elevated
            case 25: sid_and_attrs(make_sid(16, {8192}), 0x60); break;                    // TokenIntegrityLevel: medium
            default:
                std::fprintf(stderr, "[x64 token] GetTokenInformation class %u not modelled\n", cls);
                SetLastError(e, kErrorInvalidParameter);
                Ret(cpu, 0);
                return true;
        }
        e.WriteU32(ret_p, static_cast<uint32_t>(data.size()));
        if (!out || len < data.size()) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
        if (cls == 1 || cls == 25) { const uint64_t psid = out + 16; std::memcpy(data.data(), &psid, 8); }
        e.WriteMem(out, data.data(), data.size());
        Ret(cpu, 1);
        return true;
    });
    reg("IsValidSid", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        Ret(cpu, read_sid(e, e.Arg(0), sid) ? 1 : 0);
        return true;
    });
    reg("GetLengthSid", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        Ret(cpu, read_sid(e, e.Arg(0), sid) ? sid.size() : 0);
        return true;
    });
    reg("GetSidSubAuthorityCount", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        Ret(cpu, read_sid(e, e.Arg(0), sid) ? e.Arg(0) + 1 : 0); // PUCHAR into the SID itself
        return true;
    });
    reg("GetSidSubAuthority", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        const uint32_t idx = static_cast<uint32_t>(e.Arg(1));
        Ret(cpu, read_sid(e, e.Arg(0), sid) && idx < sid[1] ? e.Arg(0) + 8 + 4ull * idx : 0); // PDWORD into the SID
        return true;
    });
    reg("EqualSid", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> a, b;
        Ret(cpu, read_sid(e, e.Arg(0), a) && read_sid(e, e.Arg(1), b) && a == b ? 1 : 0);
        return true;
    });
    // BOOL ConvertSidToStringSidA(PSID, LPSTR*): the W variant lives in x64_shims_user32_windows.cpp.
    reg("ConvertSidToStringSidA", [read_sid, sid_text](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        if (!e.Arg(1) || !read_sid(e, e.Arg(0), sid)) { SetLastError(e, 1337); Ret(cpu, 0); return true; } // ERROR_INVALID_SID
        const uint64_t p = AllocString(e, sid_text(sid)); // heap block: LocalFree / HeapFree release it
        if (!p) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        e.WriteU64(e.Arg(1), p);
        Ret(cpu, 1);
        return true;
    });
    // BOOL CheckTokenMembership(HANDLE Token, PSID, PBOOL IsMember): the account is in no extra group.
    reg("CheckTokenMembership", [read_sid](X64CpuState& cpu, X64HybridExecutor& e) {
        std::vector<uint8_t> sid;
        if (!e.Arg(2) || !read_sid(e, e.Arg(1), sid)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        e.WriteU32(e.Arg(2), 0);
        Ret(cpu, 1);
        return true;
    });
    // Privilege family: the standard names and their canonical LUID LowPart (HighPart 0).
    struct PrivEntry { const char* name; uint32_t luid; };
    static const PrivEntry kPrivs[] = {
        {"SeCreateTokenPrivilege", 2}, {"SeAssignPrimaryTokenPrivilege", 3}, {"SeLockMemoryPrivilege", 4},
        {"SeIncreaseQuotaPrivilege", 5}, {"SeMachineAccountPrivilege", 6}, {"SeTcbPrivilege", 7},
        {"SeSecurityPrivilege", 8}, {"SeTakeOwnershipPrivilege", 9}, {"SeLoadDriverPrivilege", 10},
        {"SeSystemProfilePrivilege", 11}, {"SeSystemtimePrivilege", 12}, {"SeProfileSingleProcessPrivilege", 13},
        {"SeIncreaseBasePriorityPrivilege", 14}, {"SeCreatePagefilePrivilege", 15}, {"SeCreatePermanentPrivilege", 16},
        {"SeBackupPrivilege", 17}, {"SeRestorePrivilege", 18}, {"SeShutdownPrivilege", 19},
        {"SeDebugPrivilege", 20}, {"SeAuditPrivilege", 21}, {"SeSystemEnvironmentPrivilege", 22},
        {"SeChangeNotifyPrivilege", 23}, {"SeRemoteShutdownPrivilege", 24}, {"SeUndockPrivilege", 25},
        {"SeManageVolumePrivilege", 28}, {"SeImpersonatePrivilege", 29}, {"SeCreateGlobalPrivilege", 30},
    };
    auto priv_by_name = [](const std::string& n, uint32_t& luid) {
        auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
        const std::string ln = lower(n);
        for (const PrivEntry& p : kPrivs) if (lower(p.name) == ln) { luid = p.luid; return true; }
        return false;
    };
    auto lookup_value = [priv_by_name](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t name_p = e.Arg(1), luid_p = e.Arg(2);
        if (!name_p || !luid_p) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::string n;
        if (wide) { for (char16_t ch : ReadW(e, name_p, 256)) n.push_back(ch < 0x80 ? static_cast<char>(ch) : '?'); }
        else n = e.ReadCString(name_p, 256);
        uint32_t luid = 0;
        if (!priv_by_name(n, luid)) { SetLastError(e, 1313); Ret(cpu, 0); return true; } // ERROR_NO_SUCH_PRIVILEGE
        e.WriteU32(luid_p, luid);
        e.WriteU32(luid_p + 4, 0);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("LookupPrivilegeValueW", [lookup_value](X64CpuState& cpu, X64HybridExecutor& e) { return lookup_value(cpu, e, true); });
    reg("LookupPrivilegeValueA", [lookup_value](X64CpuState& cpu, X64HybridExecutor& e) { return lookup_value(cpu, e, false); });
    // BOOL LookupPrivilegeName(LPCSTR system, PLUID, LPSTR name, LPDWORD cchName): *cchName excludes the NUL on success,
    // includes it when the buffer is too small.
    auto lookup_name = [](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t luid_p = e.Arg(1), out = e.Arg(2), cch_p = e.Arg(3);
        uint32_t lo = 0, hi = 0, cch = 0;
        if (!luid_p || !cch_p || !e.ReadU32(luid_p, lo) || !e.ReadU32(luid_p + 4, hi) || !e.ReadU32(cch_p, cch)) {
            SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true;
        }
        const char* found = nullptr;
        if (hi == 0) for (const PrivEntry& p : kPrivs) if (p.luid == lo) { found = p.name; break; }
        if (!found) { SetLastError(e, 1313); Ret(cpu, 0); return true; }
        const uint32_t len = static_cast<uint32_t>(std::strlen(found));
        if (!out || cch < len + 1) {
            e.WriteU32(cch_p, len + 1);
            SetLastError(e, kErrorInsufficientBuffer);
            Ret(cpu, 0);
            return true;
        }
        if (wide) {
            for (uint32_t i = 0; i <= len; ++i) { const uint16_t ch = static_cast<uint8_t>(found[i]); e.WriteMem(out + 2ull * i, &ch, 2); }
        } else {
            e.WriteMem(out, found, len + 1);
        }
        e.WriteU32(cch_p, len);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("LookupPrivilegeNameW", [lookup_name](X64CpuState& cpu, X64HybridExecutor& e) { return lookup_name(cpu, e, true); });
    reg("LookupPrivilegeNameA", [lookup_name](X64CpuState& cpu, X64HybridExecutor& e) { return lookup_name(cpu, e, false); });
    // BOOL AdjustTokenPrivileges(Token, DisableAll, NewState, BufferLength, PreviousState, ReturnLength): a non-elevated
    // token holds only SeChangeNotifyPrivilege, so anything else succeeds with ERROR_NOT_ALL_ASSIGNED.
    reg("AdjustTokenPrivileges", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::Token) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        const bool disable_all = (e.Arg(1) & 0xFFFFFFFFu) != 0;
        const uint64_t news = e.Arg(2), prev = e.Arg(4), ret_p = e.Arg(5);
        const uint32_t buflen = static_cast<uint32_t>(e.Arg(3));
        uint32_t count = 0;
        bool not_all = false;
        if (!disable_all && news && e.ReadU32(news, count)) {
            if (count > 64) count = 64;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t lo = 0;
                if (!e.ReadU32(news + 4 + 12ull * i, lo) || lo != 23) { not_all = true; break; }
            }
        }
        if (prev && buflen >= 4) e.WriteU32(prev, 0);
        if (ret_p) e.WriteU32(ret_p, 4);
        SetLastError(e, not_all ? 1300 : 0); // ERROR_NOT_ALL_ASSIGNED
        Ret(cpu, 1);
        return true;
    });
    // BOOL AllocateAndInitializeSid(PSID_IDENTIFIER_AUTHORITY, BYTE count, DWORD sub0..sub7, PSID*): a heap block.
    reg("AllocateAndInitializeSid", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t auth_p = e.Arg(0), out_p = e.Arg(10);
        const uint32_t n = static_cast<uint32_t>(e.Arg(1)) & 0xFF;
        uint8_t auth[6] = {};
        if (!auth_p || !out_p || n < 1 || n > 8 || !e.ReadMem(auth_p, auth, 6)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        std::vector<uint8_t> sid = {1, static_cast<uint8_t>(n), auth[0], auth[1], auth[2], auth[3], auth[4], auth[5]};
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t sub = static_cast<uint32_t>(e.Arg(2 + i));
            for (int b = 0; b < 4; ++b) sid.push_back(static_cast<uint8_t>(sub >> (8 * b)));
        }
        const uint64_t p = e.HeapAlloc(sid.size(), true);
        if (!p) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        e.WriteMem(p, sid.data(), sid.size());
        e.WriteU64(out_p, p);
        Ret(cpu, 1);
        return true;
    });
    reg("FreeSid", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0));
        Ret(cpu, 0); // returns NULL
        return true;
    });

    // SLIST_HEADER (16 bytes): empty list = all zero.
    reg("InitializeSListHead", [](X64CpuState&, X64HybridExecutor& e) { return GuestFill(e, e.Arg(0), 0, 16); });
    // x64 SLIST_HEADER (HeaderX64): qword 0 = Depth (bits 0-15) | Sequence (16-63); qword 1 = HeaderType/Init/Reserved
    // (bits 0-3) | NextEntry (16-byte aligned address of the first entry). Each SLIST_ENTRY starts with its Next pointer.
    // Guest threads hold the executor's serial token while a shim runs, so these updates are atomic for the guest.
    struct SList {
        uint64_t q0 = 0, q1 = 0;
        uint64_t First() const { return q1 & ~0xFull; }
        uint32_t Depth() const { return static_cast<uint32_t>(q0 & 0xFFFF); }
        void Set(uint64_t first, uint32_t depth, bool bump) {
            const uint64_t seq = (q0 >> 16) + (bump ? 1 : 0);
            q0 = (seq << 16) | (depth & 0xFFFF);
            q1 = (q1 & 0xF) | (first & ~0xFull);
        }
    };
    auto slist_read = [](X64HybridExecutor& e, uint64_t h, SList& l) { return h && e.ReadU64(h, l.q0) && e.ReadU64(h + 8, l.q1); };
    auto slist_write = [](X64HybridExecutor& e, uint64_t h, const SList& l) { e.WriteU64(h, l.q0); e.WriteU64(h + 8, l.q1); };
    // PSLIST_ENTRY InterlockedPushEntrySList(head, entry): the previous first entry.
    auto slist_push = [slist_read, slist_write](X64CpuState& cpu, X64HybridExecutor& e) {
        SList l;
        const uint64_t h = e.Arg(0), entry = e.Arg(1);
        if (!slist_read(e, h, l) || !entry) return false;
        const uint64_t prev = l.First();
        e.WriteU64(entry, prev);
        l.Set(entry, l.Depth() + 1, true);
        slist_write(e, h, l);
        Ret(cpu, prev);
        return true;
    };
    reg("InterlockedPushEntrySList", slist_push);
    reg("RtlInterlockedPushEntrySList", slist_push);
    // PSLIST_ENTRY InterlockedPopEntrySList(head): the removed first entry, or NULL.
    auto slist_pop = [slist_read, slist_write](X64CpuState& cpu, X64HybridExecutor& e) {
        SList l;
        const uint64_t h = e.Arg(0);
        if (!slist_read(e, h, l)) return false;
        const uint64_t first = l.First();
        if (first) {
            uint64_t next = 0;
            if (!e.ReadU64(first, next)) return false;
            l.Set(next, l.Depth() - 1, false);
            slist_write(e, h, l);
        }
        Ret(cpu, first);
        return true;
    };
    reg("InterlockedPopEntrySList", slist_pop);
    reg("RtlInterlockedPopEntrySList", slist_pop);
    // PSLIST_ENTRY InterlockedFlushSList(head): the whole chain (first entry), leaving the list empty.
    auto slist_flush = [slist_read, slist_write](X64CpuState& cpu, X64HybridExecutor& e) {
        SList l;
        const uint64_t h = e.Arg(0);
        if (!slist_read(e, h, l)) return false;
        const uint64_t first = l.First();
        if (first) {
            l.Set(0, 0, false);
            slist_write(e, h, l);
        }
        Ret(cpu, first);
        return true;
    };
    reg("InterlockedFlushSList", slist_flush);
    reg("RtlInterlockedFlushSList", slist_flush);
    // USHORT QueryDepthSList(head)
    auto slist_depth = [slist_read](X64CpuState& cpu, X64HybridExecutor& e) {
        SList l;
        if (!slist_read(e, e.Arg(0), l)) return false;
        Ret(cpu, l.Depth());
        return true;
    };
    reg("QueryDepthSList", slist_depth);
    reg("RtlQueryDepthSList", slist_depth);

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
            // A game DLL lives next to the exe (application directory); system DLLs in System32.
            const std::string guest_file = e.GuestDllFileName(h);
            const size_t exe_slash = st->cfg.module_path.find_last_of('\\');
            if (!guest_file.empty() && exe_slash != std::string::npos)
                name = st->cfg.module_path.substr(0, exe_slash + 1) + guest_file;
            else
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
        // A real guest DLL answers from its own export table: the export's VA, or NULL with
        // ERROR_PROC_NOT_FOUND when it does not export that name (no trampoline that would stop later).
        if (e.FindGuestDllBase(dll) == h) {
            const uint64_t va = e.FindGuestDllExport(dll, fn);
            if (!va) SetLastError(e, kErrorProcNotFound);
            Ret(cpu, va);
            return true;
        }
        Ret(cpu, e.AddImportTrampoline(dll, fn));
        return true;
    });
    // LoadLibrary: modules already in the loader, then the game's own PE32+ DLLs from the application
    // directory (first in the Windows search order), mapped and initialized as on Windows (DllMain).
    // LOAD_LIBRARY_AS_DATAFILE / _EXCLUSIVE / AS_IMAGE_RESOURCE never run code: they only see loaded modules.
    auto load_library = [get_module](X64CpuState& cpu, X64HybridExecutor& e, const std::string& name, uint64_t flags) {
        uint64_t h = get_module(e, name);
        if (!h && (flags & 0x62) == 0) h = e.LoadGuestDllFromDirectory(name);
        if (e.GuestCallFailed()) return true;
        if (!h && xinput::IsInboxDll(NormalizeDll(name))) h = e.AddLoaderModule(NormalizeDll(name)); // System32
        if (!h) SetLastError(e, kErrorModNotFound);
        Ret(cpu, h);
        return true;
    };
    reg("LoadLibraryA", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, e.ReadCString(e.Arg(0)), 0); });
    reg("LoadLibraryW", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, Narrow(ReadW(e, e.Arg(0))), 0); });
    reg("LoadLibraryExA", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, e.ReadCString(e.Arg(0)), e.Arg(2)); });
    reg("LoadLibraryExW", [load_library](X64CpuState& cpu, X64HybridExecutor& e) { return load_library(cpu, e, Narrow(ReadW(e, e.Arg(0))), e.Arg(2)); });
    reg("FreeLibrary", [](X64CpuState& cpu, X64HybridExecutor&) {
        Ret(cpu, 1);
        return true;
    });
    // VOID FreeLibraryAndExitThread(HMODULE, DWORD code): FreeLibrary (modules stay mapped) and then ExitThread(code).
    reg("FreeLibraryAndExitThread", [](X64CpuState&, X64HybridExecutor& e) {
        e.ExitCurrentThread(static_cast<uint32_t>(e.Arg(1)));
        return true;
    });
    // PVOID RtlPcToFileHeader(PVOID pc, PVOID* base): the image (main exe, guest DLL or loader module) whose
    // [base, base + SizeOfImage) holds pc; NULL (and *base = NULL) otherwise. The static vcruntime of guest DLLs
    // calls it from _CxxThrowException to find the image of its ThrowInfo.
    reg("RtlPcToFileHeader", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t pc = e.Arg(0);
        uint64_t found = 0;
        std::vector<uint64_t> bases = e.LoaderModuleBases();
        bases.insert(bases.begin(), e.ImageBase());
        for (uint64_t b : bases) {
            uint32_t lfanew = 0, size = 0;
            if (!b || pc < b || !e.ReadU32(b + 0x3C, lfanew) || !e.ReadU32(b + lfanew + 0x18 + 56, size)) continue;
            if (pc - b < size) { found = b; break; }
        }
        if (e.Arg(1)) e.WriteU64(e.Arg(1), found);
        Ret(cpu, found);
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
    // SetCurrentDirectory{W,A}: the name is resolved like every other Win32 path (against the current directory, "." and
    // ".." collapsed, through GuestPathMap) and must be an existing directory. The new directory is what
    // GetCurrentDirectory reports and what every relative name (CreateFile, GetFileAttributes, NtCreateFile through
    // RtlDosPathNameToNtPathName_U, DeleteFile...) is resolved against, because they all read st->current_dir.
    // NULL: ERROR_INVALID_NAME; "": ERROR_PATH_NOT_FOUND; missing folder holding it: ERROR_PATH_NOT_FOUND; missing last
    // name: ERROR_FILE_NOT_FOUND; a file: ERROR_DIRECTORY (267).
    auto set_current_dir = [st](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        auto fail = [&](uint32_t err) { SetLastError(e, err); Ret(cpu, 0); return true; };
        const uint64_t name_va = e.Arg(0);
        if (name_va == 0) return fail(123);
        const std::string win = wide ? Narrow(ReadW(e, name_va)) : e.ReadCString(name_va);
        if (win.empty()) return fail(3);
        const GuestFileLookup f = st->paths.FromWin32(st->current_dir, win);
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] SetCurrentDirectory \"%s\" (from \"%s\") -> \"%s\" %s\n", win.c_str(),
                         st->current_dir.c_str(), f.host.c_str(), f.status == GuestFileLookup::Found ? "found" : "missing");
        switch (f.status) {
            case GuestFileLookup::Found:
                if (f.ads || !f.IsDirectory()) return fail(267); // ERROR_DIRECTORY
                st->current_dir = f.dos; // "C:\dir" (no trailing backslash) or "C:\"
                SetLastError(e, 0);
                Ret(cpu, 1);
                return true;
            case GuestFileLookup::VolumeDevice:
            case GuestFileLookup::NameNotFound: return fail(2);  // ERROR_FILE_NOT_FOUND
            case GuestFileLookup::PathNotFound: return fail(3);  // ERROR_PATH_NOT_FOUND
            case GuestFileLookup::NameInvalid:
            case GuestFileLookup::PathSyntaxBad: return fail(123); // ERROR_INVALID_NAME
            case GuestFileLookup::NotModelled:
                std::fprintf(stderr, "[x64 files] SetCurrentDirectory \"%s\": %s not modelled\n", win.c_str(), f.why.c_str());
                return false;
        }
        return fail(123);
    };
    reg("SetCurrentDirectoryW", [set_current_dir](X64CpuState& cpu, X64HybridExecutor& e) { return set_current_dir(cpu, e, true); });
    reg("SetCurrentDirectoryA", [set_current_dir](X64CpuState& cpu, X64HybridExecutor& e) { return set_current_dir(cpu, e, false); });

    // ---- kernel32: volume enumeration & drive info family ----
    auto volume_guid_path = []() {
        struct statfs sfs {};
        if (::statfs("/", &sfs) != 0) { sfs.f_fsid.val[0] = 0x1a2b3c4d; sfs.f_fsid.val[1] = 0x5e6f7081; }
        const uint32_t a = static_cast<uint32_t>(sfs.f_fsid.val[0]);
        const uint32_t b = static_cast<uint32_t>(sfs.f_fsid.val[1]);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "\\\\?\\Volume{%08x-%04x-4%03x-8%03x-%08x%04x}\\",
                      a ? a : 0x1a2b3c4du, static_cast<unsigned>(b & 0xFFFFu),
                      static_cast<unsigned>((b >> 16) & 0x0FFFu), static_cast<unsigned>((a >> 4) & 0x0FFFu),
                      b ? b : 0x5e6f7081u, static_cast<unsigned>((a >> 16) & 0xFFFFu));
        return std::string(buf);
    };
    auto find_first_vol = [st, volume_guid_path](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t out = e.Arg(0);
        const uint32_t cch = static_cast<uint32_t>(e.Arg(1));
        const std::string path = volume_guid_path();
        if (!out || cch < path.size() + 1) {
            SetLastError(e, 206); // ERROR_FILENAME_EXCED_RANGE
            Ret(cpu, ~0ull); // INVALID_HANDLE_VALUE
            return true;
        }
        if (wide) {
            const std::u16string w = Widen(path);
            e.WriteMem(out, w.c_str(), (w.size() + 1) * 2);
        } else {
            e.WriteMem(out, path.c_str(), path.size() + 1);
        }
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::VolumeFind;
        o->count = 1;
        const uint64_t h = st->NewHandle(o);
        SetLastError(e, 0);
        Ret(cpu, h);
        return true;
    };
    auto find_next_vol = [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::VolumeFind) {
            SetLastError(e, 6); // ERROR_INVALID_HANDLE
            Ret(cpu, 0);
            return true;
        }
        SetLastError(e, 18); // ERROR_NO_MORE_FILES
        Ret(cpu, 0);
        return true;
    };
    reg("FindFirstVolumeW", [find_first_vol](X64CpuState& cpu, X64HybridExecutor& e) { return find_first_vol(cpu, e, true); });
    reg("FindFirstVolumeA", [find_first_vol](X64CpuState& cpu, X64HybridExecutor& e) { return find_first_vol(cpu, e, false); });
    reg("FindNextVolumeW", [find_next_vol](X64CpuState& cpu, X64HybridExecutor& e) { return find_next_vol(cpu, e); });
    reg("FindNextVolumeA", [find_next_vol](X64CpuState& cpu, X64HybridExecutor& e) { return find_next_vol(cpu, e); });
    reg("FindVolumeClose", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::VolumeFind) {
            SetLastError(e, 6);
            Ret(cpu, 0);
            return true;
        }
        st->DropHandle(it);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    auto vol_name_for_mount = [volume_guid_path](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t out = e.Arg(1);
        const uint32_t cch = static_cast<uint32_t>(e.Arg(2));
        const std::string path = volume_guid_path();
        if (!out || cch < path.size() + 1) {
            SetLastError(e, 206);
            Ret(cpu, 0);
            return true;
        }
        if (wide) {
            const std::u16string w = Widen(path);
            e.WriteMem(out, w.c_str(), (w.size() + 1) * 2);
        } else {
            e.WriteMem(out, path.c_str(), path.size() + 1);
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("GetVolumeNameForVolumeMountPointW", [vol_name_for_mount](X64CpuState& cpu, X64HybridExecutor& e) { return vol_name_for_mount(cpu, e, true); });
    reg("GetVolumeNameForVolumeMountPointA", [vol_name_for_mount](X64CpuState& cpu, X64HybridExecutor& e) { return vol_name_for_mount(cpu, e, false); });
    auto vol_path_names = [](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t out = e.Arg(1);
        const uint32_t cch = static_cast<uint32_t>(e.Arg(2));
        const uint64_t ret_p = e.Arg(3);
        const uint32_t needed = 5; // "C:\\\0\0"
        if (ret_p) e.WriteU32(ret_p, needed);
        if (!out || cch < needed) {
            SetLastError(e, 234); // ERROR_MORE_DATA
            Ret(cpu, 0);
            return true;
        }
        if (wide) {
            const uint16_t ms[5] = {'C', ':', '\\', 0, 0};
            e.WriteMem(out, ms, sizeof(ms));
        } else {
            const char ms[5] = {'C', ':', '\\', 0, 0};
            e.WriteMem(out, ms, sizeof(ms));
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("GetVolumePathNamesForVolumeNameW", [vol_path_names](X64CpuState& cpu, X64HybridExecutor& e) { return vol_path_names(cpu, e, true); });
    reg("GetVolumePathNamesForVolumeNameA", [vol_path_names](X64CpuState& cpu, X64HybridExecutor& e) { return vol_path_names(cpu, e, false); });
    auto vol_info = [](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t name_buf = e.Arg(1);
        const uint32_t name_cch = static_cast<uint32_t>(e.Arg(2));
        const uint64_t serial_p = e.Arg(3), max_comp_p = e.Arg(4), flags_p = e.Arg(5);
        const uint64_t fs_buf = e.Arg(6);
        const uint32_t fs_cch = static_cast<uint32_t>(e.Arg(7));
        struct statfs sfs {};
        if (::statfs("/", &sfs) != 0) { sfs.f_fsid.val[0] = 0x1a2b3c4d; sfs.f_fsid.val[1] = 0; }
        const uint32_t serial32 = static_cast<uint32_t>(sfs.f_fsid.val[0]) ^ static_cast<uint32_t>(sfs.f_fsid.val[1]);
        if (name_buf && name_cch > 0) {
            const std::string lbl = "Local Disk";
            const size_t n = std::min<size_t>(lbl.size(), name_cch - 1);
            if (wide) { std::u16string w = Widen(lbl.substr(0, n)); e.WriteMem(name_buf, w.c_str(), (w.size() + 1) * 2); }
            else { std::string s = lbl.substr(0, n); e.WriteMem(name_buf, s.c_str(), s.size() + 1); }
        }
        if (serial_p) e.WriteU32(serial_p, serial32 ? serial32 : 0x1A2B3C4Du);
        if (max_comp_p) e.WriteU32(max_comp_p, 255u);
        if (flags_p) e.WriteU32(flags_p, 0x0000001Fu);
        if (fs_buf && fs_cch > 0) {
            const std::string fs = "NTFS";
            const size_t n = std::min<size_t>(fs.size(), fs_cch - 1);
            if (wide) { std::u16string w = Widen(fs.substr(0, n)); e.WriteMem(fs_buf, w.c_str(), (w.size() + 1) * 2); }
            else { std::string s = fs.substr(0, n); e.WriteMem(fs_buf, s.c_str(), s.size() + 1); }
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("GetVolumeInformationW", [vol_info](X64CpuState& cpu, X64HybridExecutor& e) { return vol_info(cpu, e, true); });
    reg("GetVolumeInformationA", [vol_info](X64CpuState& cpu, X64HybridExecutor& e) { return vol_info(cpu, e, false); });
    auto logical_drives = [](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint32_t cch = static_cast<uint32_t>(e.Arg(0));
        const uint64_t out = e.Arg(1);
        if (!out || cch < 5) { Ret(cpu, 5); return true; }
        if (wide) { const uint16_t ms[5] = {'C', ':', '\\', 0, 0}; e.WriteMem(out, ms, sizeof(ms)); }
        else { const char ms[5] = {'C', ':', '\\', 0, 0}; e.WriteMem(out, ms, sizeof(ms)); }
        Ret(cpu, 4);
        return true;
    };
    reg("GetLogicalDriveStringsW", [logical_drives](X64CpuState& cpu, X64HybridExecutor& e) { return logical_drives(cpu, e, true); });
    reg("GetLogicalDriveStringsA", [logical_drives](X64CpuState& cpu, X64HybridExecutor& e) { return logical_drives(cpu, e, false); });
    reg("GetDriveTypeW", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 3 /* DRIVE_FIXED */); return true; });
    reg("GetDriveTypeA", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 3 /* DRIVE_FIXED */); return true; });

    // ---- kernel32: computer name family (real macOS hostname) ----
    auto host_computer_name = [](uint32_t fmt) {
        char buf[256] = {};
        if (::gethostname(buf, sizeof(buf) - 1) != 0 || buf[0] == '\0') std::strcpy(buf, "Mac");
        std::string name(buf);
        // Strip ".local" for NetBIOS / DNS hostname forms (0, 1, 4, 5); keep full for FQDN (3, 7).
        if (fmt == 0 || fmt == 1 || fmt == 4 || fmt == 5) {
            const size_t dot = name.find('.');
            if (dot != std::string::npos) name.resize(dot);
        } else if (fmt == 2 || fmt == 6) { // ComputerNameDnsDomain / PhysicalDnsDomain
            name.clear();
        }
        return name;
    };
    auto get_comp_name = [host_computer_name](X64CpuState& cpu, X64HybridExecutor& e, uint32_t fmt, uint64_t out,
                                              uint64_t size_p, bool wide, bool ex_form) {
        if (!size_p) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        uint32_t cap = 0;
        if (!e.ReadU32(size_p, cap)) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        const std::string name = host_computer_name(fmt);
        const uint32_t need = static_cast<uint32_t>(name.size() + 1);
        if (!out || cap < need) {
            e.WriteU32(size_p, need);
            SetLastError(e, ex_form ? 234u /* ERROR_MORE_DATA */ : 111u /* ERROR_BUFFER_OVERFLOW */);
            Ret(cpu, 0);
            return true;
        }
        if (wide) {
            const std::u16string w = Widen(name);
            e.WriteMem(out, w.c_str(), (w.size() + 1) * 2);
        } else {
            e.WriteMem(out, name.c_str(), name.size() + 1);
        }
        e.WriteU32(size_p, static_cast<uint32_t>(name.size()));
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("GetComputerNameW", [get_comp_name](X64CpuState& cpu, X64HybridExecutor& e) {
        return get_comp_name(cpu, e, 0, e.Arg(0), e.Arg(1), true, false);
    });
    reg("GetComputerNameA", [get_comp_name](X64CpuState& cpu, X64HybridExecutor& e) {
        return get_comp_name(cpu, e, 0, e.Arg(0), e.Arg(1), false, false);
    });
    reg("GetComputerNameExW", [get_comp_name](X64CpuState& cpu, X64HybridExecutor& e) {
        return get_comp_name(cpu, e, static_cast<uint32_t>(e.Arg(0)), e.Arg(1), e.Arg(2), true, true);
    });
    reg("GetComputerNameExA", [get_comp_name](X64CpuState& cpu, X64HybridExecutor& e) {
        return get_comp_name(cpu, e, static_cast<uint32_t>(e.Arg(0)), e.Arg(1), e.Arg(2), false, true);
    });

    // ---- kernel32: SetConsoleCtrlHandler ----
    // BOOL SetConsoleCtrlHandler(PHANDLER_ROUTINE, BOOL Add): there is no console, so no control event is ever sent, but the
    // handler list is kept so a remove only succeeds for a handler that was added (ERROR_INVALID_PARAMETER otherwise, as on
    // Windows). A NULL routine toggles "ignore Ctrl+C" and always succeeds. AoMRT_s.exe's anti-tamper resolves it by name
    // hash (0x0dd72603a5ff68b7) from the EnumDisplayMonitors callback and calls it with (0x14372131c, TRUE).
    reg("SetConsoleCtrlHandler", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t fn = e.Arg(0);
        const bool add = (e.Arg(1) & 0xFFFFFFFFull) != 0;
        if (!fn) { st->ctrl_ignore = add; SetLastError(e, 0); Ret(cpu, 1); return true; }
        auto it = std::find(st->ctrl_handlers.begin(), st->ctrl_handlers.end(), fn);
        if (add) {
            if (it == st->ctrl_handlers.end()) st->ctrl_handlers.push_back(fn);
        } else {
            if (it == st->ctrl_handlers.end()) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            st->ctrl_handlers.erase(it);
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });

    // ---- kernelbase: BaseGetNamedObjectDirectory ----
    // NTSTATUS BaseGetNamedObjectDirectory(HANDLE* Directory): kernelbase's cached, process-wide handle to the directory where
    // this session's named objects live (\Sessions\1\BaseNamedObjects; callers never close it, it is the root of the names
    // CreateEventW / OpenMutexW / ... build). AoMRT_s.exe's anti-tamper resolves it by its plain name (a case-insensitive
    // _stricmp walk over the export names of kernel32.dll, the name decoded on the stack, from 0x1438b3bc0), calls it with a
    // zeroed local and uses the handle as RootDirectory of an NtOpenMutant / NtCreateMutant (0x1438e20a0, access 0x1f0001).
    // Like the other Open* exports it is published at the first EnumDisplayMonitors, not at registration.
    reg("BaseGetNamedObjectDirectory", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out = e.Arg(0);
        if (!out) { Ret(cpu, kStatusInvalidParameter); return true; }
        auto it = st->handles.find(st->named_object_dir);
        if (st->named_object_dir == 0 || it == st->handles.end() || it->second->kind != State::KObject::Directory) {
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Directory;
            o->dir_path = "\\Sessions\\1\\BaseNamedObjects";
            st->named_object_dir = st->NewHandle(o);
        }
        if (!e.WriteU64(out, st->named_object_dir)) { Ret(cpu, kStatusAccessViolation); return true; }
        Ret(cpu, kStatusSuccess);
        return true;
    });

    // ---- ntdll: LdrRegisterDllNotification / LdrUnregisterDllNotification ----
    // NTSTATUS LdrRegisterDllNotification(ULONG Flags, PLDR_DLL_NOTIFICATION_FUNCTION, PVOID Context, PVOID* Cookie) and
    // NTSTATUS LdrUnregisterDllNotification(PVOID Cookie). AoMRT_s.exe's anti-tamper resolves both by name hash from the
    // EnumDisplayMonitors callback (FNV-1a 0x1056a6a113ccfe83 from wrapper 0x1438c7810, 0x7aea46fc921ab7be from 0x1438c79df).
    // Published lazily in ntdll.dll at the first EnumDisplayMonitors (x64_shims_monitor_handle.cpp), not at registration, so
    // the AomClockFlag budget (13278379) is untouched. Registrations are only stored; nothing fires the callback on later loads.
    reg("LdrRegisterDllNotification", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t flags = e.Arg(0) & 0xFFFFFFFFull, fn = e.Arg(1), context = e.Arg(2), cookie_out = e.Arg(3);
        if (flags != 0 || !fn || !cookie_out) { Ret(cpu, kStatusInvalidParameter); return true; }
        const uint64_t cookie = st->next_dll_notification_cookie;
        if (!e.WriteU64(cookie_out, cookie)) { Ret(cpu, kStatusAccessViolation); return true; }
        st->next_dll_notification_cookie += 0x40;
        st->dll_notifications[cookie] = {fn, context};
        Ret(cpu, kStatusSuccess);
        return true;
    });
    reg("LdrUnregisterDllNotification", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cookie = e.Arg(0);
        if (!cookie || st->dll_notifications.erase(cookie) == 0) { Ret(cpu, kStatusInvalidParameter); return true; }
        Ret(cpu, kStatusSuccess);
        return true;
    });

    // ---- kernel32 / advapi32: GetProductInfo & GetCurrentHwProfile ----
    reg("GetProductInfo", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out_p = e.Arg(4);
        if (!out_p) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        e.WriteU32(out_p, 0x00000030u); // PRODUCT_PROFESSIONAL
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    auto hw_profile = [](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t out = e.Arg(0);
        if (!out) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        struct statfs sfs {};
        if (::statfs("/", &sfs) != 0) { sfs.f_fsid.val[0] = 0x1a2b3c4d; sfs.f_fsid.val[1] = 0x5e6f7081; }
        const uint32_t a = static_cast<uint32_t>(sfs.f_fsid.val[0]);
        const uint32_t b = static_cast<uint32_t>(sfs.f_fsid.val[1]);
        char guid[48];
        std::snprintf(guid, sizeof(guid), "{%08x-%04x-4%03x-8%03x-%08x%04x}",
                      a ? a : 0x1a2b3c4du, static_cast<unsigned>(b & 0xFFFFu),
                      static_cast<unsigned>((b >> 16) & 0x0FFFu), static_cast<unsigned>((a >> 4) & 0x0FFFu),
                      b ? b : 0x5e6f7081u, static_cast<unsigned>((a >> 16) & 0xFFFFu));
        const std::string name = "Profile 1";
        if (wide) {
            std::vector<uint8_t> buf(244, 0);
            const uint32_t dock = 2; // DOCKINFO_DOCKED
            std::memcpy(&buf[0], &dock, 4);
            const std::u16string wg = Widen(guid);
            const std::u16string wn = Widen(name);
            std::memcpy(&buf[4], wg.data(), std::min<size_t>(wg.size(), 38) * 2);
            std::memcpy(&buf[82], wn.data(), std::min<size_t>(wn.size(), 79) * 2);
            e.WriteMem(out, buf.data(), buf.size());
        } else {
            std::vector<uint8_t> buf(124, 0);
            const uint32_t dock = 2;
            std::memcpy(&buf[0], &dock, 4);
            std::memcpy(&buf[4], guid, std::min<size_t>(std::strlen(guid), 38));
            std::memcpy(&buf[43], name.c_str(), std::min<size_t>(name.size(), 79));
            e.WriteMem(out, buf.data(), buf.size());
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("GetCurrentHwProfileW", [hw_profile](X64CpuState& cpu, X64HybridExecutor& e) { return hw_profile(cpu, e, true); });
    reg("GetCurrentHwProfileA", [hw_profile](X64CpuState& cpu, X64HybridExecutor& e) { return hw_profile(cpu, e, false); });

    // ---- files (read-only view through path_map) ----
    auto file_attributes = [st](X64CpuState& cpu, X64HybridExecutor& e, const std::string& win) {
        GuestFileLookup f;
        const std::string cwd = st->current_dir;
        e.RunMaybeSlow([&] { f = st->paths.FromWin32(cwd, win); }, "GetFileAttributes");
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] GetFileAttributes \"%s\" -> \"%s\" %s\n", win.c_str(), f.host.c_str(),
                         f.status == GuestFileLookup::Found ? "found" : "missing");
        switch (f.status) {
            case GuestFileLookup::Found:
                if (f.trailing_separator && !f.IsDirectory()) break; // "file\" names no file
                Ret(cpu, f.Attributes());
                return true;
            case GuestFileLookup::VolumeDevice:
            case GuestFileLookup::NameNotFound: SetLastError(e, kErrorFileNotFound); Ret(cpu, 0xFFFFFFFFull); return true;
            case GuestFileLookup::PathNotFound: SetLastError(e, 3); Ret(cpu, 0xFFFFFFFFull); return true; // ERROR_PATH_NOT_FOUND
            case GuestFileLookup::NameInvalid:
            case GuestFileLookup::PathSyntaxBad: break;
            case GuestFileLookup::NotModelled: {
                GuestFileData root; // an unmapped drive root ("C:\\") still exists
                if (GuestQueryFileData(st->paths, st->current_dir, win, root) == 0) { Ret(cpu, root.attributes); return true; }
                std::fprintf(stderr, "[x64 files] GetFileAttributes \"%s\": %s not modelled\n", win.c_str(), f.why.c_str());
                return false;
            }
        }
        SetLastError(e, 123); // ERROR_INVALID_NAME
        Ret(cpu, 0xFFFFFFFFull); // INVALID_FILE_ATTRIBUTES
        return true;
    };
    reg("GetFileAttributesW", [file_attributes](X64CpuState& cpu, X64HybridExecutor& e) { return file_attributes(cpu, e, Narrow(ReadW(e, e.Arg(0)))); });
    reg("GetFileAttributesA", [file_attributes](X64CpuState& cpu, X64HybridExecutor& e) { return file_attributes(cpu, e, e.ReadCString(e.Arg(0))); });

    // ---- CreateFileA / CreateFileW (read-only host view, same lookup as NtCreateFile) ----
    // HANDLE CreateFile(name, access, share, security, disposition, flags, template). The A variant takes the ANSI name
    // (read as bytes, the same view the other A shims use); both end in one path. Writing or replacing is denied
    // (ERROR_ACCESS_DENIED) like the NtCreateFile model; creating a missing file is not modelled (the run stops).
    auto create_file = [st](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        constexpr uint64_t kInvalid = 0xFFFFFFFFFFFFFFFFull;
        auto fail = [&](uint32_t err) { SetLastError(e, err); Ret(cpu, kInvalid); return true; };
        const uint64_t name_p = e.Arg(0);
        const uint32_t access = static_cast<uint32_t>(e.Arg(1)), disposition = static_cast<uint32_t>(e.Arg(4)),
                       flags = static_cast<uint32_t>(e.Arg(5));
        if (name_p == 0) return fail(3); // ERROR_PATH_NOT_FOUND
        const std::string win = wide ? Utf16ToUtf8(ReadW(e, name_p, 0x8000)) : e.ReadCString(name_p);
        if (win.empty()) return fail(3);
        if (disposition < 1 || disposition > 5) return fail(87); // ERROR_INVALID_PARAMETER
        GuestFileLookup f;
        std::string host_nul;
        {
            std::string up = Lower(win);
            if (up == "nul") { // the NUL device: reads end at once, writes are discarded
                f.status = GuestFileLookup::Found;
                f.host = "/dev/null";
                f.dos = "NUL";
                ::stat("/dev/null", &f.st);
            } else if (up == "conout$" || up == "conin$") {
                std::fprintf(stderr, "[x64 files] CreateFile \"%s\": console handle not modelled\n", win.c_str());
                return false;
            } else {
                const std::string cwd = st->current_dir;
                e.RunMaybeSlow([&] { f = st->paths.FromWin32(cwd, win); }, "CreateFile");
            }
        }
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] CreateFile%c \"%s\" -> \"%s\" status %d (access %#x, disposition %u, flags %#x)\n",
                         wide ? 'W' : 'A', win.c_str(), f.host.c_str(), static_cast<int>(f.status), access, disposition, flags);
        const uint32_t granted = MapFileAccess(access);
        const bool nul_device = f.host == "/dev/null";
        bool created = false;
        switch (f.status) {
            case GuestFileLookup::Found: break;
            case GuestFileLookup::NameNotFound: {
                if (f.absent_device || disposition == 3 || disposition == 5) return fail(kErrorFileNotFound);
                // CREATE_NEW / CREATE_ALWAYS / OPEN_ALWAYS on a name that does not exist: only inside writable_prefixes.
                if (f.ads || f.trailing_separator) return fail(123); // ERROR_INVALID_NAME
                if (!IsGuestWritable(st->paths, st->writable, f)) {
                    // A folder the host view keeps read-only (the install directory above all): the open fails as it does on
                    // Windows for a folder the user may not write to.
                    if (st->cfg.trace_files) std::fprintf(stderr, "[x64 files] CreateFile \"%s\": not inside writable_prefixes -> access denied\n", win.c_str());
                    return fail(5);
                }
                const int fd = ::open(f.host.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
                if (fd < 0) return fail(errno == EEXIST ? 80u : 5u);
                auto hf = std::make_shared<State::HostFile>();
                hf->fd = fd;
                ::fstat(fd, &f.st);
                f.status = GuestFileLookup::Found;
                auto o = std::make_shared<State::KObject>();
                o->kind = State::KObject::File;
                o->file = hf;
                o->file_info = f;
                o->file_access = granted;
                o->file_synchronous = (flags & 0x40000000u) == 0;
                o->host_writable = true;
                const uint64_t h = st->NewHandle(o);
                SetLastError(e, 0);
                Ret(cpu, h);
                created = true;
                break;
            }
            case GuestFileLookup::PathNotFound: return fail(3);
            case GuestFileLookup::NameInvalid:
            case GuestFileLookup::PathSyntaxBad: return fail(123); // ERROR_INVALID_NAME
            case GuestFileLookup::VolumeDevice:
            case GuestFileLookup::NotModelled:
                std::fprintf(stderr, "[x64 files] CreateFile \"%s\": %s not modelled\n", win.c_str(),
                             f.status == GuestFileLookup::VolumeDevice ? "volume device" : f.why.c_str());
                return false;
        }
        if (created) return true;
        const bool dir = f.IsDirectory();
        if (f.trailing_separator && !dir) return fail(123);
        if (disposition == 1) return fail(80); // CREATE_NEW on an existing file: ERROR_FILE_EXISTS
        const bool wants_write = (granted & kFileWriteRights) || disposition == 2 || disposition == 5;
        // NUL accepts writes (discarded); any other write needs a path inside writable_prefixes.
        const bool may_write = nul_device || (!dir && IsGuestWritable(st->paths, st->writable, f));
        if (wants_write && !may_write) return fail(5); // ERROR_ACCESS_DENIED
        if (dir && !(flags & 0x02000000u)) return fail(5); // a directory needs FILE_FLAG_BACKUP_SEMANTICS
        const bool data_write = (granted & 0x6) != 0 || disposition == 2 || disposition == 5; // FILE_WRITE_DATA | FILE_APPEND_DATA
        if (disposition == 5 && !(granted & 0x2)) return fail(87); // TRUNCATE_EXISTING needs GENERIC_WRITE
        if (wants_write && !nul_device) {
            struct stat l {};
            if (::lstat(f.host.c_str(), &l) != 0 || S_ISLNK(l.st_mode)) return fail(5); // never write through a link
            if (data_write && (f.Attributes() & 0x1)) return fail(5); // read-only attribute
        }
        auto hf = std::make_shared<State::HostFile>();
        const int oflags = !wants_write ? O_RDONLY : data_write ? (O_RDWR | (disposition == 2 || disposition == 5 ? O_TRUNC : 0)) : O_RDONLY;
        hf->fd = ::open(f.host.c_str(), oflags | (wants_write && !nul_device ? O_NOFOLLOW : 0));
        if (hf->fd < 0) return fail(errno == EACCES ? 5u : kErrorFileNotFound);
        if (oflags & O_TRUNC) ::fstat(hf->fd, &f.st);
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::File;
        o->file = hf;
        o->file_info = f;
        o->file_access = granted;
        o->file_synchronous = (flags & 0x40000000u) == 0; // no FILE_FLAG_OVERLAPPED: the handle keeps a position
        o->host_writable = wants_write;
        const uint64_t h = st->NewHandle(o);
        SetLastError(e, disposition == 4 || disposition == 2 ? 183u : 0u); // OPEN_ALWAYS / CREATE_ALWAYS on an existing file: ERROR_ALREADY_EXISTS, still a handle
        Ret(cpu, h);
        return true;
    };
    reg("CreateFileW", [create_file](X64CpuState& cpu, X64HybridExecutor& e) { return create_file(cpu, e, true); });
    reg("CreateFileA", [create_file](X64CpuState& cpu, X64HybridExecutor& e) { return create_file(cpu, e, false); });

    auto file_of = [st](X64HybridExecutor& e, uint64_t h) -> std::shared_ptr<State::KObject> {
        auto it = st->handles.find(h);
        if (it == st->handles.end() || it->second->kind != State::KObject::File) { SetLastError(e, kErrorInvalidHandle); return nullptr; }
        return it->second;
    };
    // BOOL ReadFile(hFile, buf, n, LPDWORD read, LPOVERLAPPED): a synchronous handle reads at its position (or at the
    // OVERLAPPED offset) and moves it; EOF is success with 0 bytes. A pipe gives what it holds, waits while it is empty, and
    // fails with ERROR_BROKEN_PIPE once it is empty and nobody can write, or ERROR_OPERATION_ABORTED on CancelSynchronousIo.
    reg("ReadFile", [st, file_of](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        const uint64_t buf = e.Arg(1), read_p = e.Arg(3), ov = e.Arg(4);
        const uint32_t len = static_cast<uint32_t>(e.Arg(2));
        if (!read_p && !ov) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        if (!(o->file_access & kFileReadData)) { SetLastError(e, 5); Ret(cpu, 0); return true; }
        if (o->file_info.IsDirectory()) { SetLastError(e, 5); Ret(cpu, 0); return true; }
        uint64_t offset = o->file_position;
        if (ov) {
            if (!o->file_synchronous) { std::fprintf(stderr, "[x64 files] ReadFile with OVERLAPPED on an overlapped handle not modelled\n"); return false; }
            uint32_t lo = 0, hi = 0;
            if (!e.ReadU32(ov + 0x10, lo) || !e.ReadU32(ov + 0x14, hi)) { SetLastError(e, 998); Ret(cpu, 0); return true; }
            offset = (static_cast<uint64_t>(hi) << 32) | lo;
        }
        if (len != 0 && !e.Memory().IsMapped(buf, 1)) { SetLastError(e, 998); Ret(cpu, 0); return true; }
        // A regular file or device is read at the handle's position with pread (a shared fd never disturbs other
        // readers). A pipe (CreatePipe) has no position.
        const auto pipe = o->file->pipe;
        const bool seekable = ::lseek(o->file->fd, 0, SEEK_CUR) != static_cast<off_t>(-1);
        std::vector<uint8_t> data(len);
        uint64_t done = 0;
        // A synchronous handle does one operation at a time: its position is read and moved around the disk access.
        while (o->file_busy)
            if (e.BlockCurrentThread([&] { return !o->file_busy; }, true, 0, "ReadFile: handle in use") != X64HybridExecutor::WaitResult::Ready) return false;
        if (!ov) offset = o->file_position;
        struct Busy {
            State::KObject& o;
            explicit Busy(State::KObject& k) : o(k) { o.file_busy = true; }
            ~Busy() { o.file_busy = false; }
        };
        uint32_t pipe_error = 0;
        if (pipe) {
            Busy busy(*o);
            struct Pending { // what CancelSynchronousIo can end
                State& st;
                uint32_t tid;
                std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
                Pending(State& s, uint32_t t) : st(s), tid(t) { st.sync_io[tid] = cancel; }
                ~Pending() { st.sync_io.erase(tid); }
            } pending(*st, e.CurrentThreadId());
            e.RunMaybeSlow([&] {
                for (;;) {
                    struct pollfd p {o->file->fd, POLLIN, 0};
                    const int n = ::poll(&p, 1, 0);
                    if (n > 0) {
                        const ssize_t got = ::read(o->file->fd, data.data(), len);
                        if (got < 0 && errno == EINTR) continue;
                        if (got > 0 || len == 0) done = static_cast<uint64_t>(got);
                        else pipe_error = 109; // ERROR_BROKEN_PIPE
                        return;
                    }
                    pipe->last_empty_ns.store(X64HostNowNs(), std::memory_order_release);
                    if (*pending.cancel || e.StopRequested()) { pipe_error = 995; return; } // ERROR_OPERATION_ABORTED
                    ::poll(&p, 1, 10);
                }
            }, "ReadFile on a pipe");
        } else {
            Busy busy(*o);
            e.RunMaybeSlow([&] {
                while (done < len) {
                    const ssize_t n = seekable ? ::pread(o->file->fd, data.data() + done, len - done, static_cast<off_t>(offset + done))
                                               : ::read(o->file->fd, data.data() + done, len - done);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    done += static_cast<uint64_t>(n);
                }
            }, "ReadFile");
        }
        if (pipe_error) {
            if (read_p) e.WriteU32(read_p, 0);
            SetLastError(e, pipe_error);
            Ret(cpu, 0);
            return true;
        }
        if (done && !e.WriteMem(buf, data.data(), static_cast<size_t>(done))) { SetLastError(e, 998); Ret(cpu, 0); return true; }
        if (read_p) e.WriteU32(read_p, static_cast<uint32_t>(done));
        o->file_position = offset + done;
        if (ov) { e.WriteU64(ov, 0); e.WriteU64(ov + 8, done); }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL CancelSynchronousIo(HANDLE hThread): ends the pipe read that thread waits in; ERROR_NOT_FOUND when it waits in none.
    reg("CancelSynchronousIo", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        auto it = st->handles.find(h);
        const bool thread = it != st->handles.end() && it->second->kind == State::KObject::Thread;
        if (!thread && h != kCurrentThreadPseudo) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        const auto io = st->sync_io.find(thread ? it->second->thread_id : e.CurrentThreadId());
        if (io == st->sync_io.end()) { SetLastError(e, 1168); Ret(cpu, 0); return true; }
        *io->second = true;
        Ret(cpu, 1);
        return true;
    });
    reg("GetFileSizeEx", [file_of](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        if (!e.Arg(1)) { SetLastError(e, 87); Ret(cpu, 0); return true; }
        struct stat sb {};
        ::fstat(o->file->fd, &sb);
        e.WriteU64(e.Arg(1), S_ISREG(sb.st_mode) ? static_cast<uint64_t>(sb.st_size) : 0);
        Ret(cpu, 1);
        return true;
    });
    reg("GetFileSize", [file_of](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0xFFFFFFFFull); return true; }
        struct stat sb {};
        ::fstat(o->file->fd, &sb);
        const uint64_t size = S_ISREG(sb.st_mode) ? static_cast<uint64_t>(sb.st_size) : 0;
        if (e.Arg(1)) e.WriteU32(e.Arg(1), static_cast<uint32_t>(size >> 32));
        SetLastError(e, 0);
        Ret(cpu, size & 0xFFFFFFFFull);
        return true;
    });
    // SetFilePointerEx(h, LARGE_INTEGER dist, PLARGE_INTEGER new, method) / SetFilePointer(h, lo, PLONG hi, method)
    auto seek = [file_of](X64HybridExecutor& e, uint64_t h, int64_t dist, uint32_t method, uint64_t& out) {
        auto o = file_of(e, h);
        if (!o) return false;
        struct stat sb {};
        ::fstat(o->file->fd, &sb);
        const int64_t base = method == 0 ? 0 : method == 1 ? static_cast<int64_t>(o->file_position) : static_cast<int64_t>(sb.st_size);
        if (method > 2) { SetLastError(e, 87); return false; }
        const int64_t np = base + dist;
        if (np < 0) { SetLastError(e, 131); return false; } // ERROR_NEGATIVE_SEEK
        o->file_position = static_cast<uint64_t>(np);
        out = o->file_position;
        return true;
    };
    reg("SetFilePointerEx", [seek](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t out = 0;
        if (!seek(e, e.Arg(0), static_cast<int64_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(3)), out)) { Ret(cpu, 0); return true; }
        if (e.Arg(2)) e.WriteU64(e.Arg(2), out);
        Ret(cpu, 1);
        return true;
    });
    reg("SetFilePointer", [seek](X64CpuState& cpu, X64HybridExecutor& e) {
        int64_t dist = static_cast<int32_t>(e.Arg(1));
        if (e.Arg(2)) { uint32_t hi = 0; e.ReadU32(e.Arg(2), hi); dist = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | (e.Arg(1) & 0xFFFFFFFFull)); }
        uint64_t out = 0;
        if (!seek(e, e.Arg(0), dist, static_cast<uint32_t>(e.Arg(3)), out)) { Ret(cpu, 0xFFFFFFFFull); return true; }
        if (e.Arg(2)) e.WriteU32(e.Arg(2), static_cast<uint32_t>(out >> 32));
        SetLastError(e, 0);
        Ret(cpu, out & 0xFFFFFFFFull);
        return true;
    });


    // ---- file / directory operations (x64_files.hpp): the host view is read-only except writable_prefixes ----
    // Shared by the W and A variants; `names` are UTF-8. A null or empty name is ERROR_PATH_NOT_FOUND.
    auto file_op_done = [st](X64CpuState& cpu, X64HybridExecutor& e, const char* api, const std::string& desc, uint32_t err) {
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] %s %s -> %s\n", api, desc.c_str(), err == 0 ? "ok" : (err == kFileOpNotModelled ? "not modelled" : ("error " + std::to_string(err)).c_str()));
        if (err == kFileOpNotModelled) {
            std::fprintf(stderr, "[x64 files] %s %s: name not modelled\n", api, desc.c_str());
            return false;
        }
        if (err != 0) SetLastError(e, err);
        Ret(cpu, err == 0 ? 1 : 0);
        return true;
    };
    auto name_arg = [](X64HybridExecutor& e, uint64_t p, bool wide, std::string& out) {
        if (p == 0) return false;
        out = wide ? Utf16ToUtf8(ReadW(e, p, 0x8000)) : e.ReadCString(p);
        return !out.empty();
    };
    auto reg_name_op = [&](const char* base, const char* api, uint32_t (*op)(const GuestPathMap&, const std::vector<std::string>&, const std::string&, const std::string&)) {
        for (const bool wide : {true, false}) {
            const std::string fn = std::string(base) + (wide ? "W" : "A");
            reg(fn.c_str(), [=](X64CpuState& cpu, X64HybridExecutor& e) {
                std::string name;
                const uint32_t err = !name_arg(e, e.Arg(0), wide, name) ? 3u : op(st->paths, st->writable, st->current_dir, name);
                char ptr[32];
                std::snprintf(ptr, sizeof ptr, " (arg0 0x%llx)", static_cast<unsigned long long>(e.Arg(0)));
                return file_op_done(cpu, e, api, "\"" + name + "\"" + (name.empty() ? ptr : ""), err);
            });
        }
    };
    reg_name_op("DeleteFile", "DeleteFile", GuestDeleteFile);
    reg_name_op("RemoveDirectory", "RemoveDirectory", GuestRemoveDirectory);
    reg_name_op("CreateDirectory", "CreateDirectory", GuestCreateDirectory);
    for (const bool wide : {true, false}) {
        const char sfx = wide ? 'W' : 'A';
        // MoveFile(existing, new) = MoveFileEx(existing, new, 0); MoveFileEx(existing, new|NULL, flags).
        for (const bool ex_variant : {false, true}) {
            const std::string fn = std::string(ex_variant ? "MoveFileEx" : "MoveFile") + sfx;
            reg(fn.c_str(), [=](X64CpuState& cpu, X64HybridExecutor& e) {
                std::string from, to;
                const bool has_from = name_arg(e, e.Arg(0), wide, from);
                const bool has_to = name_arg(e, e.Arg(1), wide, to);
                const uint32_t flags = ex_variant ? static_cast<uint32_t>(e.Arg(2)) : 0;
                const uint32_t err = !has_from ? 3u
                                     : (!has_to && !ex_variant) ? 3u
                                     : GuestMoveFile(st->paths, st->writable, st->current_dir, from, to, has_to, flags);
                return file_op_done(cpu, e, ex_variant ? "MoveFileEx" : "MoveFile", "\"" + from + "\" -> \"" + to + "\"", err);
            });
        }
        const std::string cf = std::string("CopyFile") + sfx;
        reg(cf.c_str(), [=](X64CpuState& cpu, X64HybridExecutor& e) {
            std::string from, to;
            const bool ok = name_arg(e, e.Arg(0), wide, from) && name_arg(e, e.Arg(1), wide, to);
            const uint32_t err = !ok ? 3u : GuestCopyFile(st->paths, st->writable, st->current_dir, from, to, (e.Arg(2) & 0xFFFFFFFFull) != 0);
            return file_op_done(cpu, e, "CopyFile", "\"" + from + "\" -> \"" + to + "\"", err);
        });
    }

    // ---- api-ms-win-core-file: GetFileAttributesEx, FindFirstFile family, handle information, writes, paths, disk space ----
    // Every name goes through GuestPathMap; the host is read-only except inside writable_prefixes, where a handle opened for
    // writing (CreateFile above) is marked host_writable. WriteFile / SetEndOfFile / SetFileTime / SetFileInformationByHandle /
    // FlushFileBuffers act only on such a handle: any other answers ERROR_ACCESS_DENIED without touching the host.
    auto put32 = [](uint8_t* b, size_t off, uint32_t v) { std::memcpy(b + off, &v, 4); };
    auto put64 = [](uint8_t* b, size_t off, uint64_t v) { std::memcpy(b + off, &v, 8); };
    // WIN32_FILE_ATTRIBUTE_DATA, and the first 36 bytes of WIN32_FIND_DATA: attributes, three FILETIMEs, size high / low.
    auto put_data36 = [put32, put64](uint8_t* b, const GuestFileData& d) {
        put32(b, 0, d.attributes);
        put64(b, 4, d.creation);
        put64(b, 12, d.access);
        put64(b, 20, d.write);
        put32(b, 28, static_cast<uint32_t>(d.size >> 32));
        put32(b, 32, static_cast<uint32_t>(d.size));
    };
    auto trace_file = [st](const char* api, const std::string& name, uint32_t err) {
        if (st->cfg.trace_files)
            std::fprintf(stderr, "[x64 files] %s \"%s\" -> %s\n", api, name.c_str(),
                         err == 0 ? "ok" : err == kFileOpNotModelled ? "not modelled" : ("error " + std::to_string(err)).c_str());
    };
    auto fail_with = [](X64CpuState& cpu, X64HybridExecutor& e, uint32_t err, uint64_t ret = 0) {
        SetLastError(e, err);
        Ret(cpu, ret);
        return true;
    };

    // BOOL GetFileAttributesEx{A,W}(name, fInfoLevelId, LPVOID lpFileInformation)
    for (const bool wide : {true, false}) {
        reg(wide ? "GetFileAttributesExW" : "GetFileAttributesExA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t name_p = e.Arg(0), out_p = e.Arg(2);
            if (!name_p || !out_p || (e.Arg(1) & 0xFFFFFFFFull) != 0) return fail_with(cpu, e, 87); // only GetFileExInfoStandard
            std::string win;
            if (!name_arg(e, name_p, wide, win)) return fail_with(cpu, e, 3);
            GuestFileData d;
            const uint32_t err = GuestQueryFileData(st->paths, st->current_dir, win, d);
            trace_file("GetFileAttributesEx", win, err);
            if (err == kFileOpNotModelled) {
                std::fprintf(stderr, "[x64 files] GetFileAttributesEx \"%s\": name not modelled\n", win.c_str());
                return false;
            }
            if (err != 0) return fail_with(cpu, e, err);
            uint8_t buf[36] = {};
            put_data36(buf, d);
            if (!e.WriteMem(out_p, buf, sizeof buf)) return fail_with(cpu, e, 998);
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        });
    }

    // WIN32_FIND_DATAW (592 bytes) / WIN32_FIND_DATAA (320 bytes); cAlternateFileName stays empty (no 8.3 names on the host).
    auto put_find_data = [put_data36](X64HybridExecutor& e, uint64_t out, const GuestFindEntry& entry, bool wide) {
        std::vector<uint8_t> buf(wide ? 592 : 320, 0);
        put_data36(buf.data(), entry.data);
        if (wide) {
            const std::u16string w = Utf8ToUtf16(entry.name);
            std::memcpy(&buf[44], w.data(), 2 * std::min<size_t>(w.size(), 259));
        } else {
            std::memcpy(&buf[44], entry.name.data(), std::min<size_t>(entry.name.size(), 259));
        }
        return e.WriteMem(out, buf.data(), buf.size());
    };
    // HANDLE FindFirstFile{A,W}(name, data) / FindFirstFileEx{A,W}(name, infoLevel, data, searchOp, filter, flags)
    auto find_first = [=](X64CpuState& cpu, X64HybridExecutor& e, bool wide, bool ex_variant) {
        constexpr uint64_t kInvalidHandle = 0xFFFFFFFFFFFFFFFFull;
        const uint64_t name_p = e.Arg(0), data_p = ex_variant ? e.Arg(2) : e.Arg(1);
        if (ex_variant) {
            const uint32_t level = static_cast<uint32_t>(e.Arg(1)), op = static_cast<uint32_t>(e.Arg(3));
            if (level > 1 /* FindExInfoStandard / Basic */ || op > 2) return fail_with(cpu, e, 87, kInvalidHandle);
            if (op == 2) return fail_with(cpu, e, 50, kInvalidHandle); // FindExSearchLimitToDevices: ERROR_NOT_SUPPORTED
            if (e.Arg(4) != 0) return fail_with(cpu, e, 87, kInvalidHandle); // a search filter only exists for LimitToDevices
        }
        std::string win;
        if (!name_arg(e, name_p, wide, win)) return fail_with(cpu, e, 3, kInvalidHandle);
        if (!data_p) return fail_with(cpu, e, 87, kInvalidHandle);
        std::vector<GuestFindEntry> entries;
        uint32_t err = 0;
        const std::string cwd = st->current_dir;
        e.RunMaybeSlow([&] { err = GuestListDirectory(st->paths, cwd, win, entries); }, "FindFirstFile");
        trace_file(ex_variant ? "FindFirstFileEx" : "FindFirstFile", win, err);
        if (err == kFileOpNotModelled) {
            std::fprintf(stderr, "[x64 files] FindFirstFile \"%s\": name not modelled\n", win.c_str());
            return false;
        }
        if (err != 0) return fail_with(cpu, e, err, kInvalidHandle);
        if (!put_find_data(e, data_p, entries[0], wide)) return fail_with(cpu, e, 998, kInvalidHandle);
        auto o = std::make_shared<State::KObject>();
        o->kind = State::KObject::FileFind;
        o->find_entries = std::move(entries);
        o->find_next = 1;
        SetLastError(e, 0);
        Ret(cpu, st->NewHandle(o));
        return true;
    };
    reg("FindFirstFileW", [find_first](X64CpuState& cpu, X64HybridExecutor& e) { return find_first(cpu, e, true, false); });
    reg("FindFirstFileA", [find_first](X64CpuState& cpu, X64HybridExecutor& e) { return find_first(cpu, e, false, false); });
    reg("FindFirstFileExW", [find_first](X64CpuState& cpu, X64HybridExecutor& e) { return find_first(cpu, e, true, true); });
    reg("FindFirstFileExA", [find_first](X64CpuState& cpu, X64HybridExecutor& e) { return find_first(cpu, e, false, true); });
    auto find_next = [=](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::FileFind) return fail_with(cpu, e, kErrorInvalidHandle);
        State::KObject& o = *it->second;
        if (o.find_next >= o.find_entries.size()) return fail_with(cpu, e, 18); // ERROR_NO_MORE_FILES
        if (!e.Arg(1) || !put_find_data(e, e.Arg(1), o.find_entries[o.find_next], wide)) return fail_with(cpu, e, 998);
        ++o.find_next;
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    };
    reg("FindNextFileW", [find_next](X64CpuState& cpu, X64HybridExecutor& e) { return find_next(cpu, e, true); });
    reg("FindNextFileA", [find_next](X64CpuState& cpu, X64HybridExecutor& e) { return find_next(cpu, e, false); });
    reg("FindClose", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || it->second->kind != State::KObject::FileFind) return fail_with(cpu, e, kErrorInvalidHandle);
        --it->second->refs;
        st->DropHandle(it);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });

    // ---- handle information ----
    // The handle's file with the live stat (a write changes the size and times), nullptr + last error when it is not a file.
    auto live_file = [=](X64HybridExecutor& e, uint64_t h, GuestFileLookup& now) -> std::shared_ptr<State::KObject> {
        auto o = file_of(e, h);
        if (!o) return nullptr;
        now = o->file_info;
        struct stat sb {};
        if (::fstat(o->file->fd, &sb) == 0) now.st = sb;
        return o;
    };
    auto is_nul = [](const State::KObject& o) { return o.file_info.host == "/dev/null"; };
    // BOOL GetFileInformationByHandle(h, LPBY_HANDLE_FILE_INFORMATION): 52 bytes.
    reg("GetFileInformationByHandle", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        GuestFileLookup now;
        auto o = live_file(e, e.Arg(0), now);
        if (!o) { Ret(cpu, 0); return true; }
        if (!e.Arg(1)) return fail_with(cpu, e, 87);
        if (is_nul(*o)) return fail_with(cpu, e, 1); // ERROR_INVALID_FUNCTION: a character device has no file information
        const GuestFileData d = GuestFileDataOf(now);
        uint8_t buf[52] = {};
        put32(buf, 0, d.attributes);
        put64(buf, 4, d.creation);
        put64(buf, 12, d.access);
        put64(buf, 20, d.write);
        put32(buf, 28, 0x1A2B3C4Du); // volume serial (the one GetVolumeInformation reports when the host gives none)
        put32(buf, 32, static_cast<uint32_t>(d.size >> 32));
        put32(buf, 36, static_cast<uint32_t>(d.size));
        put32(buf, 40, static_cast<uint32_t>(now.st.st_nlink));
        put32(buf, 44, static_cast<uint32_t>(now.st.st_ino >> 32));
        put32(buf, 48, static_cast<uint32_t>(now.st.st_ino));
        if (!e.WriteMem(e.Arg(1), buf, sizeof buf)) return fail_with(cpu, e, 998);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL GetFileInformationByHandleEx(h, FILE_INFO_BY_HANDLE_CLASS, buf, size)
    reg("GetFileInformationByHandleEx", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        GuestFileLookup now;
        auto o = live_file(e, e.Arg(0), now);
        if (!o) { Ret(cpu, 0); return true; }
        const uint32_t cls = static_cast<uint32_t>(e.Arg(1)), size = static_cast<uint32_t>(e.Arg(3));
        const uint64_t out = e.Arg(2);
        if (!out) return fail_with(cpu, e, 87);
        if (is_nul(*o)) return fail_with(cpu, e, 1);
        const GuestFileData d = GuestFileDataOf(now);
        std::vector<uint8_t> buf;
        uint32_t short_error = 24; // ERROR_BAD_LENGTH
        switch (cls) {
            case 0: // FileBasicInfo: creation, access, write, change (LARGE_INTEGER each), attributes
                buf.assign(40, 0);
                { uint64_t t[4] = {}; now.FileTimes(t); put64(buf.data(), 0, t[0]); put64(buf.data(), 8, t[1]); put64(buf.data(), 16, t[2]); put64(buf.data(), 24, t[3]); }
                put32(buf.data(), 32, d.attributes);
                break;
            case 1: // FileStandardInfo: allocation, end of file, links, delete pending, directory
                buf.assign(24, 0);
                put64(buf.data(), 0, (d.size + 4095) & ~4095ull);
                put64(buf.data(), 8, d.size);
                put32(buf.data(), 16, static_cast<uint32_t>(now.st.st_nlink));
                buf[21] = now.IsDirectory() ? 1 : 0;
                break;
            case 2: { // FileNameInfo: byte length + the path without the drive letter
                const std::u16string w = Utf8ToUtf16(now.dos.size() > 2 ? now.dos.substr(2) : std::string("\\"));
                buf.assign(4 + 2 * w.size(), 0);
                put32(buf.data(), 0, static_cast<uint32_t>(2 * w.size()));
                std::memcpy(&buf[4], w.data(), 2 * w.size());
                short_error = 234; // ERROR_MORE_DATA
                break;
            }
            case 9: // FileAttributeTagInfo: attributes, reparse tag
                buf.assign(8, 0);
                put32(buf.data(), 0, d.attributes);
                break;
            case 18: // FileIdInfo: volume serial (8), file id (128 bits)
                buf.assign(24, 0);
                put64(buf.data(), 0, 0x1A2B3C4Dull);
                put64(buf.data(), 8, static_cast<uint64_t>(now.st.st_ino));
                break;
            default:
                if (cls >= 0x24) return fail_with(cpu, e, 87);
                std::fprintf(stderr, "[x64 files] GetFileInformationByHandleEx class %u not modelled\n", cls);
                return false;
        }
        if (size < buf.size()) return fail_with(cpu, e, short_error);
        if (!e.WriteMem(out, buf.data(), buf.size())) return fail_with(cpu, e, 998);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL GetFileTime(h, creation*, access*, write*): each pointer optional.
    reg("GetFileTime", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        GuestFileLookup now;
        auto o = live_file(e, e.Arg(0), now);
        if (!o) { Ret(cpu, 0); return true; }
        if (is_nul(*o)) return fail_with(cpu, e, 1);
        const GuestFileData d = GuestFileDataOf(now);
        const uint64_t v[3] = {d.creation, d.access, d.write};
        for (int i = 0; i < 3; ++i)
            if (e.Arg(1 + i) && !e.WriteU64(e.Arg(1 + i), v[i])) return fail_with(cpu, e, 998);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // Sets access / write times of a host_writable handle. A FILETIME of 0 or 0xFFFFFFFFFFFFFFFF leaves a time alone; the
    // creation time cannot be set on the host.
    auto apply_times = [](int fd, uint64_t access, uint64_t write) {
        auto ts = [](uint64_t ft) {
            struct timespec t {};
            if (ft == 0 || ft == ~0ull || ft < 11644473600ull * 10000000ull) { t.tv_nsec = UTIME_OMIT; return t; }
            t.tv_sec = static_cast<time_t>(ft / 10000000ull - 11644473600ull);
            t.tv_nsec = static_cast<long>((ft % 10000000ull) * 100);
            return t;
        };
        const struct timespec both[2] = {ts(access), ts(write)};
        return ::futimens(fd, both) == 0;
    };
    reg("SetFileTime", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        if (!(o->file_access & 0x100) || !o->host_writable) return fail_with(cpu, e, 5); // FILE_WRITE_ATTRIBUTES on a writable path
        uint64_t access = 0, write = 0;
        if (e.Arg(2) && !e.ReadU64(e.Arg(2), access)) return fail_with(cpu, e, 998);
        if (e.Arg(3) && !e.ReadU64(e.Arg(3), write)) return fail_with(cpu, e, 998);
        if (!apply_times(o->file->fd, access, write)) return fail_with(cpu, e, 5);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // DWORD GetFileType(h): FILE_TYPE_DISK 1, FILE_TYPE_CHAR 2 (NUL). An unknown handle is FILE_TYPE_UNKNOWN + ERROR_INVALID_HANDLE.
    reg("GetFileType", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto it = st->handles.find(e.Arg(0));
        if (it == st->handles.end() || (it->second->kind != State::KObject::File && it->second->kind != State::KObject::Volume))
            return fail_with(cpu, e, kErrorInvalidHandle);
        SetLastError(e, 0);
        Ret(cpu, it->second->kind == State::KObject::File && is_nul(*it->second) ? 2 : 1);
        return true;
    });
    // Writes `s` to buf (nbuf characters, wide or ANSI): the length without the NUL, or the size needed with it when it does not fit.
    auto put_result = [](X64CpuState& cpu, X64HybridExecutor& e, const std::string& s, uint64_t buf, uint32_t nbuf, bool wide) {
        const std::u16string w = wide ? Utf8ToUtf16(s) : std::u16string();
        const size_t len = wide ? w.size() : s.size();
        if (buf == 0 || nbuf < len + 1) { Ret(cpu, len + 1); return false; }
        if (wide) e.WriteMem(buf, w.c_str(), 2 * (len + 1));
        else e.WriteMem(buf, s.c_str(), len + 1);
        Ret(cpu, len);
        return true;
    };
    // DWORD GetFinalPathNameByHandle{A,W}(h, buf, cch, flags): VOLUME_NAME_DOS 0 ("\\?\C:\..."), _NT 2, _NONE 4; FILE_NAME_OPENED 8.
    for (const bool wide : {true, false}) {
        reg(wide ? "GetFinalPathNameByHandleW" : "GetFinalPathNameByHandleA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            GuestFileLookup now;
            auto o = live_file(e, e.Arg(0), now);
            if (!o) { Ret(cpu, 0); return true; }
            const uint32_t flags = static_cast<uint32_t>(e.Arg(3));
            if ((flags & ~0xFu) || (flags & 0x7) == 3 || (flags & 0x7) > 4) return fail_with(cpu, e, 87);
            if (is_nul(*o)) return fail_with(cpu, e, 1);
            const std::string tail = now.dos.size() > 2 ? now.dos.substr(2) : std::string("\\");
            std::string path;
            switch (flags & 0x7) {
                case 0: path = "\\\\?\\" + now.dos; break;
                case 2: path = std::string(kNtDeviceForDriveC) + tail; break;
                case 4: path = tail; break;
                default: // VOLUME_NAME_GUID
                    std::fprintf(stderr, "[x64 files] GetFinalPathNameByHandle VOLUME_NAME_GUID not modelled\n");
                    return false;
            }
            const bool ok = put_result(cpu, e, path, e.Arg(1), static_cast<uint32_t>(e.Arg(2)), wide);
            SetLastError(e, ok ? 0 : 8); // ERROR_NOT_ENOUGH_MEMORY when the buffer is too small
            return true;
        });
    }

    // ---- writes (only handles on writable_prefixes, see CreateFile) ----
    // BOOL WriteFile(h, buf, n, LPDWORD written, LPOVERLAPPED)
    reg("WriteFile", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        const uint64_t buf = e.Arg(1), written_p = e.Arg(3), ov = e.Arg(4);
        const uint32_t len = static_cast<uint32_t>(e.Arg(2));
        if (!written_p && !ov) return fail_with(cpu, e, 87);
        if (!(o->file_access & 0x6) || !o->host_writable || o->file_info.IsDirectory()) return fail_with(cpu, e, 5); // FILE_WRITE_DATA | FILE_APPEND_DATA
        const bool append_only = !(o->file_access & 0x2); // FILE_APPEND_DATA without FILE_WRITE_DATA: always at the end
        uint64_t offset = o->file_position;
        bool at_end = append_only;
        if (ov) {
            if (!o->file_synchronous) { std::fprintf(stderr, "[x64 files] WriteFile with OVERLAPPED on an overlapped handle not modelled\n"); return false; }
            uint32_t lo = 0, hi = 0;
            if (!e.ReadU32(ov + 0x10, lo) || !e.ReadU32(ov + 0x14, hi)) return fail_with(cpu, e, 998);
            if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) at_end = true; // "write at the end of the file"
            else offset = (static_cast<uint64_t>(hi) << 32) | lo;
        }
        if (len != 0 && !e.Memory().IsMapped(buf, 1)) return fail_with(cpu, e, 998);
        std::vector<uint8_t> data(len);
        if (len != 0 && !e.ReadMem(buf, data.data(), len)) return fail_with(cpu, e, 998);
        if (at_end) { struct stat sb {}; ::fstat(o->file->fd, &sb); offset = static_cast<uint64_t>(sb.st_size); }
        // Same as ReadFile: a pipe has no position, write() sends the bytes straight to the other end.
        const bool seekable = ::lseek(o->file->fd, 0, SEEK_CUR) != static_cast<off_t>(-1);
        uint64_t done = 0;
        while (done < len) {
            const ssize_t n = seekable ? ::pwrite(o->file->fd, data.data() + done, len - done, static_cast<off_t>(offset + done))
                                       : ::write(o->file->fd, data.data() + done, len - done);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EPIPE) return fail_with(cpu, e, 109); // ERROR_BROKEN_PIPE (the read end was closed)
            if (n <= 0) return fail_with(cpu, e, errno == ENOSPC ? 112u : 5u); // ERROR_DISK_FULL / ERROR_ACCESS_DENIED
            done += static_cast<uint64_t>(n);
        }
        o->file_position = offset + done;
        if (written_p) e.WriteU32(written_p, static_cast<uint32_t>(done));
        if (ov) { e.WriteU64(ov, 0); e.WriteU64(ov + 8, done); }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL FlushFileBuffers(h): needs a write right (a read-only handle is ERROR_ACCESS_DENIED, as on Windows).
    reg("FlushFileBuffers", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        if (!(o->file_access & 0x6) || !o->host_writable) return fail_with(cpu, e, 5);
        if (!is_nul(*o)) ::fsync(o->file->fd);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL SetEndOfFile(h): the file ends at the current position.
    reg("SetEndOfFile", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        if (!(o->file_access & 0x2) || !o->host_writable || o->file_info.IsDirectory()) return fail_with(cpu, e, 5);
        if (::ftruncate(o->file->fd, static_cast<off_t>(o->file_position)) != 0) return fail_with(cpu, e, errno == ENOSPC ? 112u : 5u);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL SetFileInformationByHandle(h, class, buf, size): FileBasicInfo 0 (times), FileAllocationInfo 5, FileEndOfFileInfo 6,
    // FileDispositionInfo 4 / Ex 21 with "do not delete". Rename and delete-on-close stop the run (not modelled).
    reg("SetFileInformationByHandle", [=](X64CpuState& cpu, X64HybridExecutor& e) {
        auto o = file_of(e, e.Arg(0));
        if (!o) { Ret(cpu, 0); return true; }
        const uint32_t cls = static_cast<uint32_t>(e.Arg(1)), size = static_cast<uint32_t>(e.Arg(3));
        const uint64_t in = e.Arg(2);
        if (!in || cls >= 0x24) return fail_with(cpu, e, 87);
        uint8_t buf[40] = {};
        auto read_in = [&](uint32_t need) { return size >= need && e.ReadMem(in, buf, need); };
        switch (cls) {
            case 0: { // FileBasicInfo
                if (!read_in(40)) return fail_with(cpu, e, 24);
                if (!(o->file_access & 0x100) || !o->host_writable) return fail_with(cpu, e, 5);
                uint64_t access = 0, write = 0;
                std::memcpy(&access, buf + 8, 8);
                std::memcpy(&write, buf + 16, 8);
                if (!apply_times(o->file->fd, access, write)) return fail_with(cpu, e, 5);
                break;
            }
            case 5: // FileAllocationInfo: the allocation is the host's business
            case 6: { // FileEndOfFileInfo
                if (!read_in(8)) return fail_with(cpu, e, 24);
                if (!(o->file_access & 0x2) || !o->host_writable || o->file_info.IsDirectory()) return fail_with(cpu, e, 5);
                uint64_t n = 0;
                std::memcpy(&n, buf, 8);
                if (cls == 6 && ::ftruncate(o->file->fd, static_cast<off_t>(n)) != 0) return fail_with(cpu, e, errno == ENOSPC ? 112u : 5u);
                break;
            }
            case 4: case 21: { // FileDispositionInfo (BOOLEAN) / FileDispositionInfoEx (flags)
                if (!read_in(cls == 4 ? 1 : 4)) return fail_with(cpu, e, 24);
                uint32_t v = buf[0];
                if (cls == 21) std::memcpy(&v, buf, 4);
                if (v & 1) { std::fprintf(stderr, "[x64 files] SetFileInformationByHandle delete-on-close not modelled\n"); return false; }
                if (!(o->file_access & 0x10000) || !o->host_writable) return fail_with(cpu, e, 5); // DELETE
                break;
            }
            default:
                std::fprintf(stderr, "[x64 files] SetFileInformationByHandle class %u not modelled\n", cls);
                return false;
        }
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // Byte-range locks: one process, no sharing between guests, so a range is never contended. LockFile / UnlockFile / the Ex
    // forms only validate the handle (and OVERLAPPED for the Ex forms) and succeed.
    for (const char* name : {"LockFile", "UnlockFile"})
        reg(name, [=](X64CpuState& cpu, X64HybridExecutor& e) {
            if (!file_of(e, e.Arg(0))) { Ret(cpu, 0); return true; }
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        });
    reg("LockFileEx", [=](X64CpuState& cpu, X64HybridExecutor& e) { // (h, flags, reserved, lenLow, lenHigh, overlapped)
        if (!file_of(e, e.Arg(0))) { Ret(cpu, 0); return true; }
        if (!e.Arg(5) || (e.Arg(2) & 0xFFFFFFFFull) != 0) return fail_with(cpu, e, 87);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    reg("UnlockFileEx", [=](X64CpuState& cpu, X64HybridExecutor& e) { // (h, reserved, lenLow, lenHigh, overlapped)
        if (!file_of(e, e.Arg(0))) { Ret(cpu, 0); return true; }
        if (!e.Arg(4) || (e.Arg(1) & 0xFFFFFFFFull) != 0) return fail_with(cpu, e, 87);
        SetLastError(e, 0);
        Ret(cpu, 1);
        return true;
    });
    // BOOL SetFileAttributes{A,W}(name, attrs): FILE_ATTRIBUTE_READONLY toggles the owner write bit of a file inside
    // writable_prefixes; the other bits are accepted and not kept. Anywhere else an existing name is ERROR_ACCESS_DENIED.
    for (const bool wide : {true, false}) {
        reg(wide ? "SetFileAttributesW" : "SetFileAttributesA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            std::string win;
            if (!name_arg(e, e.Arg(0), wide, win)) return fail_with(cpu, e, 3);
            const uint32_t attrs = static_cast<uint32_t>(e.Arg(1));
            const GuestFileLookup f = st->paths.FromWin32(st->current_dir, win);
            trace_file("SetFileAttributes", win, f.status == GuestFileLookup::Found ? 0 : static_cast<uint32_t>(f.status) + 1000);
            switch (f.status) {
                case GuestFileLookup::Found: break;
                case GuestFileLookup::NameNotFound:
                case GuestFileLookup::VolumeDevice: return fail_with(cpu, e, kErrorFileNotFound);
                case GuestFileLookup::PathNotFound: return fail_with(cpu, e, 3);
                case GuestFileLookup::NameInvalid:
                case GuestFileLookup::PathSyntaxBad: return fail_with(cpu, e, 123);
                case GuestFileLookup::NotModelled:
                    std::fprintf(stderr, "[x64 files] SetFileAttributes \"%s\": %s not modelled\n", win.c_str(), f.why.c_str());
                    return false;
            }
            if (!IsGuestWritable(st->paths, st->writable, f)) return fail_with(cpu, e, 5);
            if (!f.IsDirectory()) {
                const mode_t m = f.st.st_mode & 07777;
                const mode_t want = (attrs & 0x1) ? static_cast<mode_t>(m & ~0222) : static_cast<mode_t>(m | 0200);
                if (want != m && ::chmod(f.host.c_str(), want) != 0) return fail_with(cpu, e, 5);
            }
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        });
    }

    // ---- paths ----
    // DWORD GetFullPathName{A,W}(name, nBuf, buf, LPSTR* filePart): the drive path, "." / ".." collapsed, a trailing '\' kept.
    for (const bool wide : {true, false}) {
        reg(wide ? "GetFullPathNameW" : "GetFullPathNameA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t buf = e.Arg(2), part_p = e.Arg(3);
            std::string win;
            if (!e.Arg(0)) return fail_with(cpu, e, 87);
            if (!name_arg(e, e.Arg(0), wide, win)) return fail_with(cpu, e, 123); // ERROR_INVALID_NAME for ""
            std::string full;
            bool device = false;
            {
                const std::string low = Lower(win);
                for (const char* d : {"nul", "con", "prn", "aux"}) device = device || low == d;
            }
            if (device) full = "\\\\.\\" + Lower(win); // a DOS device name is "\\.\NAME"
            else full = crt_fs::FullPath(st->current_dir, win);
            if (device) for (char& c : full) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            const uint32_t nbuf = static_cast<uint32_t>(e.Arg(1));
            const bool ok = put_result(cpu, e, full, buf, nbuf, wide);
            if (ok && part_p) {
                const size_t slash = full.find_last_of('\\');
                const bool has_part = !device && slash != std::string::npos && slash + 1 < full.size();
                size_t units = 0; // offset of the file part, in characters of the output
                if (has_part) units = wide ? Utf8ToUtf16(full.substr(0, slash + 1)).size() : slash + 1;
                e.WriteU64(part_p, has_part ? buf + units * (wide ? 2 : 1) : 0);
            }
            if (ok) SetLastError(e, 0);
            return true;
        });
    }
    // DWORD GetTempPath{A,W}(nBuf, buf): TMP, then TEMP, then the profile's Temp folder; always ends in '\'.
    auto temp_dir = [st]() {
        for (const char* var : {"tmp", "temp"})
            for (const std::string& kv : st->cfg.environment) {
                const size_t eq = kv.find('=');
                if (eq != std::string::npos && eq > 0 && Lower(kv.substr(0, eq)) == var && kv.size() > eq + 1) {
                    std::string v = kv.substr(eq + 1);
                    if (v.back() != '\\') v += '\\';
                    return v;
                }
            }
        return std::string("C:\\Users\\macky\\AppData\\Local\\Temp\\");
    };
    for (const bool wide : {true, false})
        reg(wide ? "GetTempPathW" : "GetTempPathA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const bool ok = put_result(cpu, e, temp_dir(), e.Arg(1), static_cast<uint32_t>(e.Arg(0)), wide);
            if (ok) SetLastError(e, 0);
            return true;
        });
    // UINT GetTempFileName{A,W}(dir, prefix, unique, out[MAX_PATH]): "<dir>\<prefix, 3 chars><hex>.tmp". With unique 0 the
    // file is created (inside writable_prefixes only; elsewhere ERROR_ACCESS_DENIED), with a unique number it is only named.
    auto temp_counter = std::make_shared<uint32_t>(0);
    for (const bool wide : {true, false})
        reg(wide ? "GetTempFileNameW" : "GetTempFileNameA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            std::string dir, prefix;
            if (!e.Arg(0) || !e.Arg(3)) return fail_with(cpu, e, 87);
            if (!name_arg(e, e.Arg(0), wide, dir)) return fail_with(cpu, e, 3);
            if (e.Arg(1)) { const std::string p = wide ? Utf16ToUtf8(ReadW(e, e.Arg(1), 64)) : e.ReadCString(e.Arg(1)); prefix = p.substr(0, 3); }
            const std::string base = crt_fs::FullPath(st->current_dir, dir.back() == '\\' || dir.back() == '/' ? dir : dir + "\\");
            if (base.size() + 14 > 260) return fail_with(cpu, e, 111); // ERROR_BUFFER_OVERFLOW
            const GuestFileLookup d = st->paths.FromWin32(st->current_dir, base);
            if (d.status != GuestFileLookup::Found || !d.IsDirectory()) {
                if (d.status == GuestFileLookup::NotModelled) { std::fprintf(stderr, "[x64 files] GetTempFileName \"%s\": %s not modelled\n", dir.c_str(), d.why.c_str()); return false; }
                return fail_with(cpu, e, 3);
            }
            uint32_t unique = static_cast<uint32_t>(e.Arg(2)) & 0xFFFF;
            std::string name;
            auto compose = [&](uint32_t u) {
                char hex[16];
                std::snprintf(hex, sizeof hex, "%X", u);
                return base + (base.back() == '\\' ? "" : "\\") + prefix + hex + ".tmp";
            };
            if (unique != 0) {
                name = compose(unique);
            } else {
                bool made = false;
                for (int tries = 0; tries < 0x10000 && !made; ++tries) {
                    unique = (++*temp_counter & 0xFFFF);
                    if (unique == 0) continue;
                    name = compose(unique);
                    const GuestFileLookup f = st->paths.FromWin32(st->current_dir, name);
                    if (f.status != GuestFileLookup::NameNotFound) continue;
                    if (!IsGuestWritable(st->paths, st->writable, f)) return fail_with(cpu, e, 5);
                    const int fd = ::open(f.host.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
                    if (fd >= 0) { ::close(fd); made = true; }
                }
                if (!made) return fail_with(cpu, e, 80);
            }
            if (wide) { const std::u16string w = Utf8ToUtf16(name); e.WriteMem(e.Arg(3), w.c_str(), 2 * (w.size() + 1)); }
            else e.WriteMem(e.Arg(3), name.c_str(), name.size() + 1);
            SetLastError(e, 0);
            Ret(cpu, unique);
            return true;
        });

    // ---- drives and free space ----
    reg("GetLogicalDrives", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 1u << 2); return true; }); // C:, as GetLogicalDriveStrings says
    // statfs of the volume holding `root` (NULL / "" = the current directory). Drive roots with no mapping answer for "/".
    auto volume_stat = [st](const std::string& root, struct statfs& sfs) -> uint32_t {
        const std::string name = root.empty() ? st->current_dir : root;
        const GuestFileLookup f = st->paths.FromWin32(st->current_dir, name);
        std::string host;
        switch (f.status) {
            case GuestFileLookup::Found: host = f.host; break;
            case GuestFileLookup::VolumeDevice: host = "/"; break;
            case GuestFileLookup::NameNotFound:
            case GuestFileLookup::PathNotFound: return 3;
            case GuestFileLookup::NameInvalid:
            case GuestFileLookup::PathSyntaxBad: return 123;
            case GuestFileLookup::NotModelled:
                if (AbsoluteDosPath(st->current_dir, name).size() <= 3 && name.rfind("\\\\", 0) != 0) { host = "/"; break; }
                return kFileOpNotModelled;
        }
        return ::statfs(host.c_str(), &sfs) == 0 ? 0u : 3u;
    };
    // BOOL GetDiskFreeSpaceEx{A,W}(dir, PULARGE_INTEGER availableToCaller, total, totalFree)
    for (const bool wide : {true, false})
        reg(wide ? "GetDiskFreeSpaceExW" : "GetDiskFreeSpaceExA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            std::string dir;
            if (e.Arg(0) && !name_arg(e, e.Arg(0), wide, dir)) return fail_with(cpu, e, 3);
            struct statfs sfs {};
            const uint32_t err = volume_stat(dir, sfs);
            trace_file("GetDiskFreeSpaceEx", dir, err);
            if (err == kFileOpNotModelled) { std::fprintf(stderr, "[x64 files] GetDiskFreeSpaceEx \"%s\": name not modelled\n", dir.c_str()); return false; }
            if (err != 0) return fail_with(cpu, e, err);
            const uint64_t bs = sfs.f_bsize;
            const uint64_t v[3] = {static_cast<uint64_t>(sfs.f_bavail) * bs, static_cast<uint64_t>(sfs.f_blocks) * bs, static_cast<uint64_t>(sfs.f_bfree) * bs};
            for (int i = 0; i < 3; ++i)
                if (e.Arg(1 + i) && !e.WriteU64(e.Arg(1 + i), v[i])) return fail_with(cpu, e, 998);
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        });
    // BOOL GetDiskFreeSpace{A,W}(root, LPDWORD sectorsPerCluster, bytesPerSector, freeClusters, totalClusters): 8 x 512-byte sectors.
    for (const bool wide : {true, false})
        reg(wide ? "GetDiskFreeSpaceW" : "GetDiskFreeSpaceA", [=](X64CpuState& cpu, X64HybridExecutor& e) {
            std::string dir;
            if (e.Arg(0) && !name_arg(e, e.Arg(0), wide, dir)) return fail_with(cpu, e, 3);
            struct statfs sfs {};
            const uint32_t err = volume_stat(dir, sfs);
            trace_file("GetDiskFreeSpace", dir, err);
            if (err == kFileOpNotModelled) { std::fprintf(stderr, "[x64 files] GetDiskFreeSpace \"%s\": name not modelled\n", dir.c_str()); return false; }
            if (err != 0) return fail_with(cpu, e, err);
            const uint64_t cluster = 8 * 512;
            const auto clamp = [](uint64_t v) { return static_cast<uint32_t>(std::min<uint64_t>(v, 0xFFFFFFFFull)); };
            const uint32_t v[4] = {8, 512, clamp(static_cast<uint64_t>(sfs.f_bavail) * sfs.f_bsize / cluster), clamp(static_cast<uint64_t>(sfs.f_blocks) * sfs.f_bsize / cluster)};
            for (int i = 0; i < 4; ++i)
                if (e.Arg(1 + i) && !e.WriteU32(e.Arg(1 + i), v[i])) return fail_with(cpu, e, 998);
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        });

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

    // user32 monitors + DuplicateHandle (x64_shims_monitor_handle.cpp) over this handle table. A
    // duplicate is another handle to the same KObject (shared state, name and file position); the
    // object lives until its last handle closes.
    X64HandleOps ops;
    ops.is_current_process = [st](uint64_t h) {
        if (h == kCurrentProcessPseudo) return true;
        auto it = st->handles.find(h);
        return it != st->handles.end() && it->second->kind == State::KObject::Process;
    };
    X64HybridExecutor* exp = &ex; // the lambdas live in ex's own handler table
    ops.duplicate = [st, exp](uint64_t src, bool close_source, uint64_t* dst) -> uint32_t {
        std::shared_ptr<State::KObject> obj;
        if (src == kCurrentProcessPseudo || src == kCurrentThreadPseudo) {
            const uint32_t tid = exp->CurrentThreadId();
            auto& slot = src == kCurrentProcessPseudo ? st->self_process : st->self_threads[tid];
            if (!slot) {
                slot = std::make_shared<State::KObject>();
                slot->kind = src == kCurrentProcessPseudo ? State::KObject::Process : State::KObject::Thread;
                slot->refs = 0;
                if (src == kCurrentThreadPseudo) slot->thread_id = tid;
            }
            obj = slot; // a pseudo handle cannot be closed: CLOSE_SOURCE leaves it alone
            close_source = false;
        } else {
            auto it = st->handles.find(src);
            if (it == st->handles.end()) return kErrorInvalidHandle;
            obj = it->second;
        }
        ++obj->refs;
        *dst = st->NewHandle(obj);
        if (close_source) {
            --obj->refs;
            st->handle_flags.erase(src);
            st->handles.erase(src);
        }
        return 0;
    };
    ops.close = [st](uint64_t h) -> uint32_t {
        auto it = st->handles.find(h);
        if (it == st->handles.end()) return X64CloseRegistryKeyHandle(h) ? 0 : kErrorInvalidHandle;
        if (st->Protected(h)) return kErrorInvalidHandle;
        --it->second->refs;
        st->DropHandle(it);
        return 0;
    };
    RegisterX64MonitorAndHandleShims(ex, std::move(ops));
    // A guest thread ended: its Thread objects are signaled with the exit code, and the mutexes it still owned are
    // abandoned (the next wait takes them with WAIT_ABANDONED, as on Windows).
    ex.SetThreadExitHook([st](X64Thread& t) {
        auto mark = [&t](State::KObject& o) {
            if (o.kind == State::KObject::Thread && o.thread_id == t.id) {
                o.signaled = true;
                o.exit_code = t.exit_code;
            } else if (o.kind == State::KObject::Mutex && o.owner == t.id) {
                o.owner = 0;
                o.recursion = 0;
                o.signaled = true;
                o.abandoned = true;
            }
        };
        for (auto& [h, o] : st->handles) mark(*o);
        if (auto it = st->self_threads.find(t.id); it != st->self_threads.end()) mark(*it->second);
    });
    RegisterX64User32AndRegistryShims(ex); // advapi32 registry + user32 window / DPI
    RegisterX64User32WindowShims(ex);      // user32 windows, messages, input, cursor, clipboard
    RegisterX64Gdi32Shims(ex);             // gdi32 objects, DCs, bitmaps / DIBs, blits, text state
    RegisterX64Imm32Shims(ex);             // imm32 input contexts (no IME installed)
    RegisterX64ConsoleShims(ex);           // console family of a process without a console
    RegisterX64SysinfoShims(ex);           // GetLogicalProcessorInformation[Ex], processor / NUMA counts
    {
        // api-ms-win-crt-filesystem: splitpath / makepath / fullpath, stat, access, mkdir, unlink, rename, chdir, getcwd.
        X64CrtFsEnv fs;
        fs.paths = [st]() -> const GuestPathMap& { return st->paths; };
        fs.writable = [st]() -> const std::vector<std::string>& { return st->writable; };
        fs.cwd = [st]() { return st->current_dir; };
        fs.set_cwd = [st](const std::string& dos) { st->current_dir = dos; };
        fs.set_errno = [st, errno_va](X64HybridExecutor& e, int v) { e.WriteU32(errno_va(e), static_cast<uint32_t>(v)); };
        fs.invalid_parameter = [st](X64HybridExecutor& e) {
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
        };
        fs.trace_files = st->cfg.trace_files;
        RegisterX64CrtFsShims(ex, std::move(fs));
    }
    {
        // api-ms-win-crt-runtime error messages: strerror[_s], _strerror[_s], _wcserror[_s], __wcserror[_s], errno accessors.
        X64CrtErrEnv er;
        er.errno_va = errno_va;
        er.doserrno_va = [st](X64HybridExecutor& e) {
            if (!st->doserrno_va) st->doserrno_va = AllocInt(e, 0);
            return st->doserrno_va;
        };
        er.invalid_parameter = [st](X64HybridExecutor& e) {
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
        };
        RegisterX64CrtErrorShims(ex, std::move(er));
    }
    {
        // api-ms-win-crt-environment: getenv / _putenv / _dupenv_s family over the same table as Get/SetEnvironmentVariable.
        X64CrtEnvEnv ce;
        ce.table = [st]() -> std::vector<std::string>& { return st->cfg.environment; };
        ce.set_errno = [errno_va](X64HybridExecutor& e, int v) { e.WriteU32(errno_va(e), static_cast<uint32_t>(v)); };
        ce.invalid_parameter = [st](X64HybridExecutor& e) {
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
        };
        RegisterX64CrtEnvShims(ex, std::move(ce));
    }
    {
        // api-ms-win-crt-stdio: FILE* family, CRT descriptors, scanf engines and the vfprintf entry points onto real streams.
        // Writes only inside writable_prefixes (EACCES elsewhere).
        X64CrtStdioEnv so;
        so.paths = [st]() -> const GuestPathMap& { return st->paths; };
        so.writable = [st]() -> const std::vector<std::string>& { return st->writable; };
        so.cwd = [st]() { return st->current_dir; };
        so.set_errno = [errno_va](X64HybridExecutor& e, int v) { e.WriteU32(errno_va(e), static_cast<uint32_t>(v)); };
        so.invalid_parameter = [st](X64HybridExecutor& e) {
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
        };
        so.dup_handle_fd = [st](uint64_t h, bool& writable) -> int {
            auto it = st->handles.find(h);
            if (it == st->handles.end() || it->second->kind != State::KObject::File || !it->second->file) return -1;
            writable = it->second->host_writable;
            return ::dup(it->second->file->fd);
        };
        so.trace_files = st->cfg.trace_files;
        RegisterX64CrtStdioShims(ex, std::move(so));
    }
    {
        // api-ms-win-crt-convert: strtol / wcstol family (long = 32 bits), strtof / wcstod, atoi family, _itoa / _itow family.
        X64CrtConvertEnv cv;
        cv.set_errno = [errno_va](X64HybridExecutor& e, int v) { e.WriteU32(errno_va(e), static_cast<uint32_t>(v)); };
        cv.invalid_parameter = [st](X64HybridExecutor& e) {
            if (st->invalid_parameter_handler) e.CallGuest(st->invalid_parameter_handler, {0, 0, 0, 0, 0});
        };
        RegisterX64CrtConvertShims(ex, std::move(cv));
    }
    RegisterX64LocaleShims(ex);            // UCRT locales (setlocale, _create_locale, localeconv...), GetLocaleInfoEx
    RegisterX64IpHelperShims(ex);          // iphlpapi: GetAdaptersInfo / GetAdaptersAddresses / GetIpForwardTable (real cards)
    RegisterX64BcryptShims(ex, st->random_fill); // bcrypt: CNG (RNG, hashes, HMAC, AES, PBKDF2) over CommonCrypto
    RegisterX64Crypt32Shims(ex);           // crypt32: certificate stores / chains over the macOS root CAs
    RegisterX64SspiShims(ex);              // SspiCli / secur32: Schannel DTLS over OpenSSL 3 (when linked)
    RegisterX64Ws2_32Shims(ex);            // ws2_32: Winsock 2 over BSD sockets, by name and ordinal
    RegisterX64WinHttpShims(ex);           // winhttp: HTTP/1.1 client over BSD sockets, HTTPS via SecureTransport
    RegisterX64WinInetShims(ex);           // wininet: HTTP/1.1 client over BSD sockets, HTTPS via SecureTransport (A/W)
    RegisterX64VersionShims(ex, [st](const std::string& win) { return st->paths.FromWin32(st->current_dir, win); }); // version.dll family
    RegisterX64OsVersionShims(ex);         // RtlGetVersion, VerifyVersionInfo, GetVersionEx...
    {   // GetSystemPowerStatus, Get/SetPriorityClass, GetProcessAffinityMask, psapi, FormatMessage, Get{Date,Time}Format, GetStringType,
        // CompareString, lstrlen, ExpandEnvironmentStrings, FlushViewOfFile, GetStdHandle: x64_shims_win32_sysmisc.cpp.
        X64Win32SysMiscOptions so;
        so.module_path = st->cfg.module_path;
        so.environment = st->cfg.environment;
        so.is_current_process = [st](uint64_t h) {
            if (h == kCurrentProcessPseudo) return true;
            auto it = st->handles.find(h);
            return it != st->handles.end() && it->second->kind == State::KObject::Process;
        };
        RegisterX64Win32SysMiscShims(ex, std::move(so));
    }
    {   // CreatePipe, job objects, toolhelp32 module snapshots, GetOverlappedResult, CancelIo[Ex], CancelSynchronousIo,
        // GetExitCodeProcess, DebugBreak: x64_shims_win32_ops.cpp. CreatePipe ends are File handles of this table, so
        // ReadFile / WriteFile (non-seekable path) and CloseHandle act on them; jobs and snapshots are inert objects.
        X64Win32OpsOptions oo;
        oo.module_path = st->cfg.module_path;
        oo.trace = st->cfg.trace_files;
        oo.register_fd = [st](int fd, bool readable, bool writable, const std::string& name,
                                std::shared_ptr<X64PipeState> pipe) -> uint64_t {
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::File;
            o->file = std::make_shared<State::HostFile>();
            o->file->fd = fd;
            o->file->pipe = std::move(pipe);
            o->file_access = (readable ? kFileReadData : 0u) | (writable ? 0x2u : 0u); // FILE_READ_DATA / FILE_WRITE_DATA
            o->host_writable = writable;
            o->file_synchronous = true;
            o->name = name;
            o->file_info.status = GuestFileLookup::Found;
            o->file_info.host = name;
            o->file_info.dos = name;
            return st->NewHandle(o);
        };
        oo.register_object = [st](const std::string& name) -> uint64_t {
            auto o = std::make_shared<State::KObject>();
            o->kind = State::KObject::Event; // inert kernel object: only CloseHandle / handle queries act on it
            o->name = name;
            return st->NewHandle(o);
        };
        oo.is_live_handle = [st](uint64_t h) { return st->handles.count(h) != 0; };
        oo.is_current_process = [st](uint64_t h) {
            if (h == kCurrentProcessPseudo) return true;
            auto it = st->handles.find(h);
            return it != st->handles.end() && it->second->kind == State::KObject::Process;
        };
        oo.start_child = [st, programs = config.child_programs](const std::string& image, const std::vector<std::string>& args,
                                                                const uint64_t (&std_handles)[3], X64Win32OpsOptions::Child& out) -> uint32_t {
            const auto host = programs.find(Lower(image.substr(image.find_last_of("\\/") + 1)));
            if (host == programs.end()) return 2; // ERROR_FILE_NOT_FOUND
            X64ChildProcess::Stdio io;
            int* fds[3] = {&io.in, &io.out, &io.err};
            for (int i = 0; i < 3; ++i) {
                const auto it = st->handles.find(std_handles[i]);
                if (it == st->handles.end() || it->second->kind != State::KObject::File || !it->second->file) continue;
                *fds[i] = it->second->file->fd;
                if (i > 0 && it->second->file->pipe) io.output_pipes.push_back(it->second->file->pipe);
            }
            uint32_t error = 0;
            const auto child = X64ChildProcess::Start(host->second, args, io, &error);
            if (!child) return error;
            for (uint64_t* h : {&out.process, &out.thread}) {
                auto o = std::make_shared<State::KObject>();
                o->kind = State::KObject::ChildProcess;
                o->child = child;
                *h = st->NewHandle(o);
            }
            out.pid = static_cast<uint32_t>(child->Pid());
            return 0;
        };
        oo.child_exit_code = [st](uint64_t h, uint32_t& code) {
            const auto it = st->handles.find(h);
            if (it == st->handles.end() || it->second->kind != State::KObject::ChildProcess) return false;
            code = it->second->child->Finished() ? it->second->child->ExitCode() : 259u;
            return true;
        };
        oo.credentials_path = config.credentials_path;
        ex.AddHostWakeSource([weak = std::weak_ptr<State>(st)](uint32_t tid) {
            const auto s = weak.lock();
            return s && s->child_waits.count(tid) != 0;
        });
        RegisterX64Win32OpsShims(ex, std::move(oo));
    }
    RegisterX64WinmmShims(ex);             // winmm: timeBeginPeriod / timeEndPeriod / timeGetTime / timeGetDevCaps
    RegisterX64XinputShims(ex);            // xinput1_4 / 9_1_0: no controller connected
    RegisterX64Oleaut32Shims(ex);          // oleaut32: BSTR (Sys*String*) and VARIANT (Init / Clear / Copy / ChangeType), by name and ordinal
    RegisterX64BugsplatShims(ex);          // bugsplat64.dll MiniDmpSender (inert crash reporter)
    {   // steam_api64.dll over the real steam_bridge: steam_appid.txt is looked up in the install folder, the command line
        // past the program name goes into steam://run/<id>//<args>.
        SteamApiOptions so;
        if (config.steam_config) so.config = *config.steam_config;
        so.isolation_dir = config.steam_isolation_dir;
        so.isolation_invites = config.steam_isolation_invites;
        if (so.config.app_dir.empty()) so.config.app_dir = st->paths.FromWin32(st->current_dir, st->current_dir).host;
        if (so.config.command_line_args.empty()) {
            const std::string& cl = st->command_line;
            size_t i = 0;
            if (!cl.empty() && cl[0] == '"') { i = cl.find('"', 1); i = i == std::string::npos ? cl.size() : i + 1; }
            else { i = cl.find(' '); if (i == std::string::npos) i = cl.size(); }
            while (i < cl.size() && cl[i] == ' ') ++i;
            so.config.command_line_args = cl.substr(i);
        }
        RegisterX64SteamApiShims(ex, so);
    }
    RegisterX64Shell32Shims(ex, st->cfg.module_path);                                                       // shell32 + CoTaskMem
    {
        auto com_registry = RegisterX64ComShims(ex, st->random_fill); // ole32 / combase / api-ms-win-core-com: apartments, GUIDs, CoCreateInstance
        RegisterX64WasapiShims(ex, *com_registry); // MMDeviceEnumerator and the IAudioClient family over CoreAudio
        RegisterX64WinrtShims(ex); // HSTRING + RoGetActivationFactory / RoActivateInstance (class registry is empty: honest REGDB_E_CLASSNOTREG)
        RegisterX64MsxmlSaxShims(ex, *com_registry, [st](const std::string& win) { return st->paths.FromWin32(st->current_dir, win); }); // SAXXMLReader60 / 40 / 30
        RegisterX64WicShims(*com_registry); // WICImagingFactory 1 / 2: PNG, JPEG, BMP... decoding
    }
    RegisterX64InlineImports(ex); // last: registering a name again drops its inline version
}

} // namespace macky
