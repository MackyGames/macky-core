#pragma once

// Internal Win32 I/O, pipe, job, toolhelp32 and process ops for PE32+ guests (x64_shims_win32_ops.cpp), registered by
// bare name so every DLL that forwards to kernel32/kernelbase shares them:
//
//   pipes     CreatePipe: a real POSIX pipe(). Both ends are File handles of the executor's handle table, so ReadFile,
//             WriteFile and CloseHandle act on them directly (the read end grants FILE_READ_DATA, the write end
//             FILE_WRITE_DATA; the write end has F_SETNOSIGPIPE so a broken pipe reports ERROR_BROKEN_PIPE instead of
//             killing the host). nSize is the host's pipe capacity, sa is ignored.
//   jobs      CreateJobObject{A,W}, SetInformationJobObject, AssignProcessToJobObject. Handles are closed with
//             CloseHandle; limits are recorded and never enforced (there is one process).
//   toolhelp  CreateToolhelp32Snapshot (TH32CS_SNAPMODULE / SNAPMODULE32: the main image plus the executor's loader
//             modules captured at snapshot time), Module32First{A,W}, Module32Next{A,W}.
//   I/O       GetOverlappedResult (synchronous model: bytes transferred come from OVERLAPPED.InternalHigh at +0x08),
//             CancelIo (nothing is ever pending: TRUE), DebugBreak (logs once to stderr, never traps).
//             CancelSynchronousIo is in x64_shims_crt.cpp, next to ReadFile: it ends a read that waits on a pipe.
//   process   CreateProcess{A,W} of the programs in X64CrtShimConfig::child_programs (x64_child_process.hpp), and
//             GetExitCodeProcess of those and of this process (alive: STILL_ACTIVE 259).
//   creds     CredWriteW / CredReadW / CredEnumerateW / CredDeleteW / CredFree over win32_cred.hpp.
//
// Not here on purpose: the mutating file and directory operations (CreateDirectory, RemoveDirectory, DeleteFile,
// CopyFile, MoveFile[Ex], A/W) already live in x64_shims_crt.cpp over x64_files.hpp with the read-only safety rule
// (the install directory is never writable), so they are not repeated.

#include "macky/x64_recomp/x64_child_process.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

struct X64Win32OpsOptions {
    // Windows path of the main image (Module32First's szExePath of the main module).
    std::string module_path = "C:\\Game\\game.exe";
    // Register a host descriptor as a File handle of the executor: ReadFile / WriteFile / CloseHandle then act on it.
    // `readable` / `writable` decide which access rights the handle carries; `pipe` is shared by both ends of a pipe.
    // Returns 0 when no handle can be made.
    std::function<uint64_t(int fd, bool readable, bool writable, const std::string& name, std::shared_ptr<X64PipeState> pipe)> register_fd;
    // CreateProcess: `image` is the program's path or name as the guest gave it, `args` its arguments without argv[0], `std_handles`
    // the guest's stdin, stdout and stderr (0: none). Returns a Win32 error, 0 when it started and `child` is filled.
    struct Child { uint64_t process = 0, thread = 0; uint32_t pid = 0; };
    std::function<uint32_t(const std::string& image, const std::vector<std::string>& args, const uint64_t (&std_handles)[3], Child& child)> start_child;
    // Exit code of a child process handle (259 while it runs). False when `h` is not one.
    std::function<bool(uint64_t h, uint32_t& code)> child_exit_code;
    std::string credentials_path; // X64CrtShimConfig::credentials_path
    // Register an inert object closable with CloseHandle (job objects, toolhelp snapshots). 0 when it cannot be made.
    std::function<uint64_t(const std::string& name)> register_object;
    // True while `h` is a live handle of the executor (a closed handle is no longer valid).
    std::function<bool(uint64_t)> is_live_handle;
    // True for (HANDLE)-1 and for process handles of this process.
    std::function<bool(uint64_t)> is_current_process;
    // Prints every call to stderr (tests, diagnostics).
    bool trace = false;
};

void RegisterX64Win32OpsShims(X64HybridExecutor& ex, X64Win32OpsOptions options);

} // namespace macky
