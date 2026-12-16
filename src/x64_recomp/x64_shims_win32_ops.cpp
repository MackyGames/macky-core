// Internal Win32 I/O, pipe, job, toolhelp32 and process ops for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_win32_ops.hpp"

#include "macky/win32_shims/win32_cred.hpp"
#include "macky/x64_recomp/x64_paths.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

using E = X64HybridExecutor;
using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint32_t kErrorNotEnoughMemory = 8;
constexpr uint32_t kErrorNoMoreFiles = 18;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kStillActive = 259;

constexpr uint64_t kInvalidHandle = ~0ull;
constexpr uint32_t kGuestProcessId = X64HybridExecutor::kGuestProcessId;

// TH32CS_* flags (tlhelp32.h).
constexpr uint32_t kTh32csSnapModule = 0x00000008;
constexpr uint32_t kTh32csSnapModule32 = 0x00000010;

// sizeof(MODULEENTRY32W) / sizeof(MODULEENTRY32) on x64.
constexpr uint32_t kModuleEntryWSize = 1080;
constexpr uint32_t kModuleEntryASize = 568;

void Ret(R& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
void SetErr(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
bool Ok(R& cpu, E& e) { SetErr(e, 0); Ret(cpu, 1); return true; }
bool Fail(R& cpu, E& e, uint32_t code) { SetErr(e, code); Ret(cpu, 0); return true; }
bool FailHandle(R& cpu, E& e, uint32_t code) { SetErr(e, code); Ret(cpu, kInvalidHandle); return true; }

struct ModuleRecord {
    uint64_t base = 0;
    uint32_t size = 0;
    uint32_t module_id = 0;
    std::string name; // BaseDllName ("game.exe", "kernel32.dll")
    std::string path; // Windows full path
};

struct Snapshot {
    std::vector<ModuleRecord> modules;
    size_t next = 0;
};

struct Job {
    uint32_t info_class = 0;
    std::vector<uint8_t> info; // last SetInformationJobObject payload (recorded, never enforced)
    bool assigned = false;
};

struct State {
    X64Win32OpsOptions opt;
    std::unordered_map<uint64_t, Snapshot> snapshots; // toolhelp snapshot handle -> captured modules
    std::unordered_map<uint64_t, Job> jobs;           // job object handle -> recorded limits
    std::once_flag debugbreak_once;
};

// SizeOfImage of a loaded image: the main image's rounded size, or the PE32+ optional header field of a synthetic module.
uint32_t ModuleSize(E& e, uint64_t base) {
    if (base == e.ImageBase()) return static_cast<uint32_t>(e.ImageSize());
    uint32_t lfanew = 0;
    if (!base || !e.ReadU32(base + 0x3C, lfanew) || lfanew < 0x40 || lfanew > 0x1000) return 0;
    uint32_t size = 0;
    if (!e.ReadU32(base + lfanew + 0x50, size)) return 0; // PE32+ OptionalHeader.SizeOfImage
    return size;
}

// The modules a snapshot captures: the main image first (as EnumProcessModules does), then every loader module in load
// order. Synthetic modules are the system DLLs under System32, like GetModuleFileNameEx reports them.
std::vector<ModuleRecord> CaptureModules(E& e, const std::string& module_path) {
    std::vector<ModuleRecord> out;
    auto add = [&](uint64_t base, uint32_t size, const std::string& path) {
        ModuleRecord m;
        m.base = base;
        m.size = size;
        m.module_id = static_cast<uint32_t>(out.size() + 1);
        const size_t slash = path.find_last_of('\\');
        m.name = slash == std::string::npos ? path : path.substr(slash + 1);
        m.path = path;
        out.push_back(std::move(m));
    };
    add(e.ImageBase(), ModuleSize(e, e.ImageBase()), module_path);
    for (uint64_t b : e.LoaderModuleBases()) {
        if (b == e.ImageBase()) continue;
        const std::string dll = e.LoaderModuleName(b);
        if (dll.empty()) continue;
        add(b, ModuleSize(e, b), "C:\\Windows\\System32\\" + dll);
    }
    return out;
}

// Fills a MODULEENTRY32W (1080 bytes) or MODULEENTRY32 (568 bytes) image in `buf`.
void WriteModuleEntry(const ModuleRecord& m, bool wide, std::vector<uint8_t>& buf) {
    const uint32_t size = wide ? kModuleEntryWSize : kModuleEntryASize;
    buf.assign(size, 0);
    auto put32 = [&](size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); };
    auto put64 = [&](size_t off, uint64_t v) { std::memcpy(buf.data() + off, &v, 8); };
    const uint32_t usage = 0xFFFF; // loaded: usage counters are 0xFFFF as Toolhelp reports
    put32(0x00, size);            // dwSize
    put32(0x04, m.module_id);     // th32ModuleID
    put32(0x08, kGuestProcessId); // th32ProcessID
    put32(0x0C, usage);           // GlblcntUsage
    put32(0x10, usage);           // ProccntUsage
    put64(0x18, m.base);          // modBaseAddr
    put32(0x20, m.size);          // modBaseSize
    put64(0x28, m.base);          // hModule
    if (wide) {
        const std::u16string wn = Utf8ToUtf16(m.name), wp = Utf8ToUtf16(m.path);
        std::memcpy(buf.data() + 0x30, wn.data(), 2 * std::min<size_t>(wn.size(), 255));
        std::memcpy(buf.data() + 0x230, wp.data(), 2 * std::min<size_t>(wp.size(), 259));
    } else {
        std::memcpy(buf.data() + 0x30, m.name.data(), std::min<size_t>(m.name.size(), 255));
        std::memcpy(buf.data() + 0x130, m.path.data(), std::min<size_t>(m.path.size(), 259));
    }
}

} // namespace

void RegisterX64Win32OpsShims(X64HybridExecutor& ex, X64Win32OpsOptions options) {
    auto st = std::make_shared<State>();
    st->opt = std::move(options);
    auto reg = [&](const char* name, X64HybridExecutor::ImportHandler h) { ex.RegisterImport(name, std::move(h)); };
    auto trace = [st](const char* api, const std::string& desc) {
        if (st->opt.trace) std::fprintf(stderr, "[x64 ops] %s %s\n", api, desc.c_str());
    };

    // ---- pipes --------------------------------------------------------------------------------------------------------
    // BOOL CreatePipe(PHANDLE hReadPipe, PHANDLE hWritePipe, LPSECURITY_ATTRIBUTES sa, DWORD nSize): a real POSIX pipe.
    // Each end becomes a File handle of the executor (FILE_READ_DATA / FILE_WRITE_DATA), so ReadFile / WriteFile /
    // CloseHandle work on it like on any file handle. nSize and sa are ignored (host pipe capacity, no inheritance).
    reg("CreatePipe", [st, trace](R& cpu, E& e) {
        const uint64_t pr = e.Arg(0), pw = e.Arg(1);
        if (!pr || !pw) return Fail(cpu, e, kErrorInvalidParameter);
        int fds[2];
        if (::pipe(fds) != 0) return Fail(cpu, e, kErrorNotEnoughMemory);
#ifdef F_SETNOSIGPIPE
        if (::fcntl(fds[1], F_SETNOSIGPIPE, 1) == -1) { /* best effort: a broken write reports EPIPE below */ }
#endif
        const uint64_t hr = st->opt.register_fd ? st->opt.register_fd(fds[0], true, false, "pipe:read") : 0;
        const uint64_t hw = st->opt.register_fd ? st->opt.register_fd(fds[1], false, true, "pipe:write") : 0;
        if (!hr || !hw) {
            if (!hr) ::close(fds[0]);
            if (!hw) ::close(fds[1]);
            return Fail(cpu, e, kErrorNotEnoughMemory);
        }
        if (!e.WriteU64(pr, hr) || !e.WriteU64(pw, hw)) return Fail(cpu, e, 998); // ERROR_NOACCESS
        trace("CreatePipe", "read " + std::to_string(hr) + ", write " + std::to_string(hw));
        return Ok(cpu, e);
    });

    // ---- job objects --------------------------------------------------------------------------------------------------
    // HANDLE CreateJobObject{A,W}(LPSECURITY_ATTRIBUTES, LPCSTR/LPCWSTR): the handle is inert (CloseHandle closes it).
    auto create_job = [st, trace](const char* api) {
        return [st, trace, api](R& cpu, E& e) {
            const uint64_t h = st->opt.register_object ? st->opt.register_object("job") : 0;
            if (!h) return FailHandle(cpu, e, kErrorNotEnoughMemory);
            st->jobs.emplace(h, Job{});
            trace(api, "handle " + std::to_string(h));
            SetErr(e, 0);
            Ret(cpu, h);
            return true;
        };
    };
    reg("CreateJobObjectW", create_job("CreateJobObjectW"));
    reg("CreateJobObjectA", create_job("CreateJobObjectA"));

    // BOOL SetInformationJobObject(HANDLE, JOBOBJECTINFOCLASS, LPVOID, DWORD): validates the handle and records the
    // limits (they are never enforced: the modelled process is the only one). NULL info with a non-zero size is
    // ERROR_NOACCESS, a non-job handle is ERROR_INVALID_HANDLE.
    reg("SetInformationJobObject", [st, trace](R& cpu, E& e) {
        const uint64_t h = e.Arg(0), info = e.Arg(2);
        const uint32_t cls = static_cast<uint32_t>(e.Arg(1)), len = static_cast<uint32_t>(e.Arg(3));
        auto it = st->jobs.find(h);
        if (it == st->jobs.end() || (st->opt.is_live_handle && !st->opt.is_live_handle(h))) return Fail(cpu, e, kErrorInvalidHandle);
        std::vector<uint8_t> data(len);
        if (len && (!info || !e.ReadMem(info, data.data(), len))) return Fail(cpu, e, 998); // ERROR_NOACCESS
        it->second.info_class = cls;
        it->second.info = std::move(data);
        trace("SetInformationJobObject", "class " + std::to_string(cls) + ", " + std::to_string(len) + " bytes");
        return Ok(cpu, e);
    });

    // BOOL AssignProcessToJobObject(HANDLE hJob, HANDLE hProcess): TRUE for the current process (pseudo handle or a
    // Process handle); any other handle fails ERROR_INVALID_HANDLE.
    reg("AssignProcessToJobObject", [st, trace](R& cpu, E& e) {
        const uint64_t job = e.Arg(0), proc = e.Arg(1);
        auto it = st->jobs.find(job);
        const bool job_ok = it != st->jobs.end() && (!st->opt.is_live_handle || st->opt.is_live_handle(job));
        const bool proc_ok = proc == ~0ull || (st->opt.is_current_process && st->opt.is_current_process(proc));
        if (!job_ok || !proc_ok) return Fail(cpu, e, kErrorInvalidHandle);
        it->second.assigned = true;
        trace("AssignProcessToJobObject", "job " + std::to_string(job));
        return Ok(cpu, e);
    });

    // ---- toolhelp32 ---------------------------------------------------------------------------------------------------
    // HANDLE CreateToolhelp32Snapshot(DWORD flags, DWORD pid): only module snapshots are modelled (TH32CS_SNAPMODULE /
    // SNAPMODULE32); any other flag, or a pid other than 0 / this process, fails with ERROR_INVALID_PARAMETER. The list
    // of modules is captured here (a snapshot does not change while the guest walks it).
    reg("CreateToolhelp32Snapshot", [st, trace](R& cpu, E& e) {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(0)), pid = static_cast<uint32_t>(e.Arg(1));
        if (!(flags & (kTh32csSnapModule | kTh32csSnapModule32)) || (pid != 0 && pid != kGuestProcessId))
            return FailHandle(cpu, e, kErrorInvalidParameter);
        const uint64_t h = st->opt.register_object ? st->opt.register_object("toolhelp") : 0;
        if (!h) return FailHandle(cpu, e, kErrorNotEnoughMemory);
        Snapshot snap;
        snap.modules = CaptureModules(e, st->opt.module_path);
        trace("CreateToolhelp32Snapshot", std::to_string(snap.modules.size()) + " modules");
        st->snapshots.emplace(h, std::move(snap));
        SetErr(e, 0);
        Ret(cpu, h);
        return true;
    });

    // BOOL Module32First/Next{A,W}(HANDLE snapshot, LPMODULEENTRY32{A,W}): writes the entry (the caller's dwSize must
    // be at least the structure size) and advances. Past the last module: FALSE, ERROR_NO_MORE_FILES (18).
    auto module_entry = [st](bool wide, bool first) {
        return [st, wide, first](R& cpu, E& e) {
            const uint64_t h = e.Arg(0), out = e.Arg(1);
            auto it = st->snapshots.find(h);
            if (it == st->snapshots.end() || (st->opt.is_live_handle && !st->opt.is_live_handle(h)))
                return Fail(cpu, e, kErrorInvalidHandle);
            if (!out) return Fail(cpu, e, kErrorInvalidParameter);
            Snapshot& s = it->second;
            uint32_t dw_size = 0;
            if (!e.ReadU32(out, dw_size)) return Fail(cpu, e, 998);
            if (dw_size < (wide ? kModuleEntryWSize : kModuleEntryASize)) return Fail(cpu, e, kErrorInvalidParameter);
            if (first) s.next = 0;
            if (s.next >= s.modules.size()) return Fail(cpu, e, kErrorNoMoreFiles);
            std::vector<uint8_t> buf;
            WriteModuleEntry(s.modules[s.next], wide, buf);
            if (!e.WriteMem(out, buf.data(), buf.size())) return Fail(cpu, e, 998);
            ++s.next;
            return Ok(cpu, e);
        };
    };
    reg("Module32FirstW", module_entry(true, true));
    reg("Module32NextW", module_entry(true, false));
    reg("Module32First", module_entry(false, true));
    reg("Module32Next", module_entry(false, false));

    // ---- overlapped / cancel I/O --------------------------------------------------------------------------------------
    // BOOL GetOverlappedResult(hFile, LPOVERLAPPED, LPDWORD transferred, BOOL wait): every operation is synchronous, so
    // the result is already in the OVERLAPPED: Internal = 0, InternalHigh (+0x08) = bytes transferred. A dead handle is
    // ERROR_INVALID_HANDLE; NULL pointers are ERROR_INVALID_PARAMETER.
    reg("GetOverlappedResult", [st](R& cpu, E& e) {
        const uint64_t h = e.Arg(0), ov = e.Arg(1), out = e.Arg(2);
        if (h == 0 || (st->opt.is_live_handle && !st->opt.is_live_handle(h))) return Fail(cpu, e, kErrorInvalidHandle);
        if (!ov || !out) return Fail(cpu, e, kErrorInvalidParameter);
        uint64_t internal_high = 0;
        if (!e.ReadU64(ov + 0x08, internal_high)) return Fail(cpu, e, 998);
        if (!e.WriteU32(out, static_cast<uint32_t>(internal_high))) return Fail(cpu, e, 998);
        return Ok(cpu, e);
    });
    // BOOL CancelIo(HANDLE): nothing is ever pending (synchronous model): TRUE.
    reg("CancelIo", [](R& cpu, E& e) { return Ok(cpu, e); });
    // BOOL CancelIoEx(HANDLE, LPOVERLAPPED): the same.
    reg("CancelIoEx", [](R& cpu, E& e) { return Ok(cpu, e); });
    // BOOL CancelSynchronousIo(HANDLE hThread): nothing is pending: TRUE.
    reg("CancelSynchronousIo", [](R& cpu, E& e) { return Ok(cpu, e); });

    // ---- process ------------------------------------------------------------------------------------------------------
    // BOOL GetExitCodeProcess(HANDLE, LPDWORD): the current process is alive: STILL_ACTIVE (259). Any other handle is
    // ERROR_INVALID_HANDLE (only this process is modelled).
    reg("GetExitCodeProcess", [st](R& cpu, E& e) {
        const uint64_t h = e.Arg(0), out = e.Arg(1);
        if (!out) return Fail(cpu, e, kErrorInvalidParameter);
        const bool self = h == ~0ull || (st->opt.is_current_process && st->opt.is_current_process(h));
        if (!self) return Fail(cpu, e, kErrorInvalidHandle);
        if (!e.WriteU32(out, kStillActive)) return Fail(cpu, e, 998);
        return Ok(cpu, e);
    });

    // void DebugBreak(void): logs once and returns; a guest breakpoint must never kill the host.
    reg("DebugBreak", [st](R& cpu, E& e) {
        (void)cpu;
        (void)e;
        std::call_once(st->debugbreak_once, [] { std::fprintf(stderr, "[x64 ops] DebugBreak ignored (guest raised a breakpoint)\n"); });
        return true;
    });

    // BOOL CreateProcess{W,A}(app, cmd, procAttr, thrAttr, inherit, flags, env, curDir, startupInfo, procInfo):
    // logs the exact requested child executable / command line and fails honestly with ERROR_FILE_NOT_FOUND (2) so
    // Windows-only helpers (e.g. crash reporters) take their fallback path and never spawn unmodelled host processes.
    auto read_str = [](E& e, uint64_t va, bool wide) -> std::string {
        if (!va) return {};
        if (!wide) return e.ReadCString(va, 2048);
        std::string out;
        for (size_t i = 0; i < 2048; ++i) {
            uint16_t c = 0;
            if (!e.ReadMem(va + i * 2, &c, 2) || c == 0) break;
            out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        }
        return out;
    };
    auto create_process = [read_str](bool wide) {
        return [read_str, wide](R& cpu, E& e) {
            const std::string app = read_str(e, e.Arg(0), wide);
            const std::string cmd = read_str(e, e.Arg(1), wide);
            std::fprintf(stderr, "[x64 CreateProcess%s] app=\"%s\" cmd=\"%s\" -> ERROR_FILE_NOT_FOUND\n",
                         wide ? "W" : "A", app.c_str(), cmd.c_str());
            return Fail(cpu, e, 2); // ERROR_FILE_NOT_FOUND
        };
    };
    reg("CreateProcessW", create_process(true));
    reg("CreateProcessA", create_process(false));

    // DWORD QueueUserAPC(PAPCFUNC pfnAPC, HANDLE hThread, ULONG_PTR dwData): returns non-zero (1) as queued.
    reg("QueueUserAPC", [](R& cpu, E& e) {
        if (!e.Arg(0) || !e.Arg(1)) return Fail(cpu, e, kErrorInvalidParameter);
        return Ok(cpu, e);
    });
    // BOOL TerminateThread(HANDLE hThread, DWORD dwExitCode): succeeds cleanly without killing the host.
    reg("TerminateThread", [](R& cpu, E& e) {
        if (!e.Arg(0)) return Fail(cpu, e, kErrorInvalidHandle);
        return Ok(cpu, e);
    });
    // BOOL DisableThreadLibraryCalls(HMODULE hLibModule): disables DLL_THREAD_ATTACH/DETACH notifications.
    reg("DisableThreadLibraryCalls", [](R& cpu, E& e) {
        if (!e.Arg(0)) return Fail(cpu, e, kErrorInvalidHandle);
        return Ok(cpu, e);
    });

    // ---- Windows Credential Manager (api-ms-win-security-credentials-l1-1-0 / advapi32) ----
    // Backed by macky::win32_cred::CredentialStore. CREDENTIALW is 80 bytes on x64.
    auto cred_store = std::make_shared<win32_cred::CredentialStore>();
    auto read_u16 = [](E& e, uint64_t va) -> std::u16string {
        std::u16string out;
        if (!va) return out;
        for (size_t i = 0; i < 32768; ++i) {
            uint16_t c = 0;
            if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
            out.push_back(static_cast<char16_t>(c));
        }
        return out;
    };
    // Packs N CredentialRecords into one contiguous guest heap block (pointer table if array, then CREDENTIALW[N],
    // then UTF-16 strings and blobs) so CredFree(block) frees everything in one HeapFree call.
    auto marshal_creds = [](E& e, const std::vector<const win32_cred::CredentialRecord*>& recs, bool as_array) -> uint64_t {
        constexpr size_t kCredSize = 80;
        const size_t n = recs.size();
        const size_t ptr_table = as_array ? 8 * n : 0;
        size_t total = ptr_table + kCredSize * n;
        for (const auto* r : recs) {
            if (!r->target_name.empty()) total += 2 * (r->target_name.size() + 1);
            if (!r->comment.empty()) total += 2 * (r->comment.size() + 1);
            if (!r->target_alias.empty()) total += 2 * (r->target_alias.size() + 1);
            if (!r->user_name.empty()) total += 2 * (r->user_name.size() + 1);
            total += r->credential_blob.size();
        }
        const uint64_t blk = e.HeapAlloc(std::max<size_t>(total, 8), true);
        if (!blk) return 0;
        std::vector<uint8_t> img(total, 0);
        size_t data_off = ptr_table + kCredSize * n;
        auto put_w = [&](const std::u16string& s) -> uint64_t {
            if (s.empty()) return 0;
            const uint64_t va = blk + data_off;
            std::memcpy(&img[data_off], s.data(), 2 * s.size());
            data_off += 2 * (s.size() + 1);
            return va;
        };
        for (size_t i = 0; i < n; ++i) {
            const auto* r = recs[i];
            const size_t c_off = ptr_table + kCredSize * i;
            if (as_array) {
                const uint64_t p = blk + c_off;
                std::memcpy(&img[8 * i], &p, 8);
            }
            const uint64_t tn = put_w(r->target_name);
            const uint64_t cm = put_w(r->comment);
            const uint64_t ta = put_w(r->target_alias);
            const uint64_t un = put_w(r->user_name);
            uint64_t blob_va = 0;
            if (!r->credential_blob.empty()) {
                blob_va = blk + data_off;
                std::memcpy(&img[data_off], r->credential_blob.data(), r->credential_blob.size());
                data_off += r->credential_blob.size();
            }
            const uint32_t blob_sz = static_cast<uint32_t>(r->credential_blob.size());
            std::memcpy(&img[c_off + 0x00], &r->flags, 4);
            std::memcpy(&img[c_off + 0x04], &r->type, 4);
            std::memcpy(&img[c_off + 0x08], &tn, 8);
            std::memcpy(&img[c_off + 0x10], &cm, 8);
            std::memcpy(&img[c_off + 0x18], &r->last_written, 8);
            std::memcpy(&img[c_off + 0x20], &blob_sz, 4);
            std::memcpy(&img[c_off + 0x28], &blob_va, 8);
            std::memcpy(&img[c_off + 0x30], &r->persist, 4);
            std::memcpy(&img[c_off + 0x40], &ta, 8);
            std::memcpy(&img[c_off + 0x48], &un, 8);
        }
        if (!e.WriteMem(blk, img.data(), img.size())) { e.HeapFree(blk); return 0; }
        return blk;
    };
    reg("CredWriteW", [cred_store, read_u16](R& cpu, E& e) {
        const uint64_t ptr = e.Arg(0);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        if (!ptr) return Fail(cpu, e, kErrorInvalidParameter);
        uint8_t raw[80] = {};
        if (!e.ReadMem(ptr, raw, sizeof(raw))) return Fail(cpu, e, kErrorInvalidParameter);
        win32_cred::CredentialRecord rec;
        uint64_t tn = 0, cm = 0, blob_va = 0, ta = 0, un = 0;
        uint32_t blob_sz = 0;
        std::memcpy(&rec.flags, raw + 0x00, 4);
        std::memcpy(&rec.type, raw + 0x04, 4);
        std::memcpy(&tn, raw + 0x08, 8);
        std::memcpy(&cm, raw + 0x10, 8);
        std::memcpy(&rec.last_written, raw + 0x18, 8);
        std::memcpy(&blob_sz, raw + 0x20, 4);
        std::memcpy(&blob_va, raw + 0x28, 8);
        std::memcpy(&rec.persist, raw + 0x30, 4);
        std::memcpy(&ta, raw + 0x40, 8);
        std::memcpy(&un, raw + 0x48, 8);
        rec.target_name = read_u16(e, tn);
        rec.comment = read_u16(e, cm);
        rec.target_alias = read_u16(e, ta);
        rec.user_name = read_u16(e, un);
        if (blob_sz > 0 && blob_va) {
            if (blob_sz > win32_cred::CRED_MAX_CREDENTIAL_BLOB_SIZE) return Fail(cpu, e, kErrorInvalidParameter);
            rec.credential_blob.resize(blob_sz);
            if (!e.ReadMem(blob_va, rec.credential_blob.data(), blob_sz)) return Fail(cpu, e, kErrorInvalidParameter);
        }
        if (!cred_store->CredWriteW(rec, flags)) return Fail(cpu, e, win32_cred::LastError());
        return Ok(cpu, e);
    });
    reg("CredEnumerateW", [cred_store, read_u16, marshal_creds](R& cpu, E& e) {
        const uint64_t filter_va = e.Arg(0), count_va = e.Arg(2), creds_va = e.Arg(3);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        if (!count_va || !creds_va) return Fail(cpu, e, kErrorInvalidParameter);
        const std::u16string filter = read_u16(e, filter_va);
        uint32_t count = 0;
        win32_cred::CredentialRecord** raw_creds = nullptr;
        if (!cred_store->CredEnumerateW(filter_va ? filter.c_str() : nullptr, flags, &count, &raw_creds)) {
            return Fail(cpu, e, win32_cred::LastError());
        }
        std::vector<const win32_cred::CredentialRecord*> recs(raw_creds, raw_creds + count);
        const uint64_t blk = marshal_creds(e, recs, true);
        cred_store->CredFree(raw_creds);
        if (!blk) return Fail(cpu, e, 8); // ERROR_NOT_ENOUGH_MEMORY
        e.WriteU32(count_va, count);
        e.WriteU64(creds_va, blk);
        return Ok(cpu, e);
    });
    reg("CredReadW", [cred_store, read_u16, marshal_creds](R& cpu, E& e) {
        const uint64_t target_va = e.Arg(0), out_va = e.Arg(3);
        const uint32_t type = static_cast<uint32_t>(e.Arg(1)), flags = static_cast<uint32_t>(e.Arg(2));
        if (!target_va || !out_va) return Fail(cpu, e, kErrorInvalidParameter);
        const std::u16string target = read_u16(e, target_va);
        win32_cred::CredentialRecord* rec = nullptr;
        if (!cred_store->CredReadW(target.c_str(), type, flags, &rec)) return Fail(cpu, e, win32_cred::LastError());
        const uint64_t blk = marshal_creds(e, {rec}, false);
        cred_store->CredFree(rec);
        if (!blk) return Fail(cpu, e, 8);
        e.WriteU64(out_va, blk);
        return Ok(cpu, e);
    });
    reg("CredDeleteW", [cred_store, read_u16](R& cpu, E& e) {
        const uint64_t target_va = e.Arg(0);
        const uint32_t type = static_cast<uint32_t>(e.Arg(1)), flags = static_cast<uint32_t>(e.Arg(2));
        if (!target_va) return Fail(cpu, e, kErrorInvalidParameter);
        const std::u16string target = read_u16(e, target_va);
        if (!cred_store->CredDeleteW(target.c_str(), type, flags)) return Fail(cpu, e, win32_cred::LastError());
        return Ok(cpu, e);
    });
    reg("CredFree", [](R&, E& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0));
        return true;
    });
}

} // namespace macky
