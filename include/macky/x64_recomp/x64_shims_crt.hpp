#pragma once

#include "macky/steam_bridge/steam_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <functional>
#include <string>
#include <atomic>
#include <utility>
#include <vector>

namespace macky {

// Progress counters the startup shims update (diagnostics for the startup tests).
// The initializer counts may be read from another thread while the guest runs (loading screen).
struct X64CrtShimStats {
    std::atomic<uint64_t> initterm_e_total{0};   // non-null entries in the _initterm_e tables seen
    std::atomic<uint64_t> initterm_e_done{0};    // entries that returned
    std::atomic<uint64_t> initterm_total{0};     // non-null entries in the _initterm tables seen
    std::atomic<uint64_t> initterm_done{0};
    uint64_t current_initializer = 0; // entry being run when the last guest call started
    // Threads the guest created (CreateThread / _beginthreadex / NtCreateThreadEx), in creation order. Each one is a
    // real guest thread of the executor (X64HybridExecutor::CreateGuestThread), run under the serial token.
    struct Thread {
        uint64_t start = 0, param = 0, handle = 0;
        uint32_t id = 0;
    };
    std::vector<Thread> threads;
};

struct X64CrtShimConfig {
    // Windows path reported for the main module (GetModuleFileName*, argv[0], command line).
    std::string module_path = "C:\\Game\\game.exe";
    // Full command line; empty -> "\"<module_path>\"" (what Explorer / Steam pass with no args).
    std::string command_line;
    // Working directory (Windows path); empty -> the folder of module_path, as Steam launches.
    std::string current_directory;
    // Windows path prefix -> host directory (case-insensitive prefix match, longest first), used
    // through GuestPathMap (x64_paths.hpp) by the Win32 file shims and the NT file syscalls alike.
    // Read-only unless a prefix is also listed in writable_prefixes: nothing else is ever written to the host.
    std::vector<std::pair<std::string, std::string>> path_map;
    // Windows path prefixes (each covered by path_map; never a drive root) where the file shims may create,
    // delete, move and copy files on the host (DeleteFile, RemoveDirectory, CreateDirectory, MoveFile[Ex],
    // CopyFile; see x64_files.hpp). Empty by default: the game's install directory is never writable.
    std::vector<std::string> writable_prefixes;
    // Prints every path the file shims resolve (stderr).
    bool trace_files = false;
    // Environment block entries ("NAME=value").
    std::vector<std::string> environment;
    // Randomness (RtlGenRandom, BCryptGenRandom, CryptGenRandom, ProcessPrng, rand_s): empty -> real host
    // entropy; set -> one deterministic SplitMix64 stream seeded with it, for tests (see x64_random.hpp).
    std::optional<uint64_t> random_seed;
    // steam_api64.dll: steam_bridge settings (url_launcher, injected_library, steamclient path). Unset -> real defaults;
    // app_dir and command_line_args are always filled from the guest's install folder and command line.
    std::optional<steam_bridge::Config> steam_config;
    bool steam_isolation_invites = false; // SteamApiOptions::isolation_invites
    std::string steam_isolation_dir; // tests: SteamApiOptions::isolation_dir (empty: the real account, product behavior)
    // Programs the guest may start with CreateProcess, by lower-case file name ("testwebclient.exe"), and the host program that
    // answers for each: it gets the same arguments and standard streams. Any other is ERROR_FILE_NOT_FOUND.
    std::map<std::string, std::string> child_programs;
    // CredWrite / CredRead / CredEnumerate: file that keeps them between runs (0600, folder created 0700). Empty: memory only.
    std::string credentials_path;
    X64CrtShimStats* stats = nullptr; // optional, must outlive the executor's runs
};

/**
 * Registers PE32+ startup shims on an X64HybridExecutor:
 *  - UCRT (api-ms-win-crt-*): _initterm/_initterm_e (each pointer called with CallGuest), onexit
 *    tables, argv/environment, app type, fmode, heap (malloc family on the executor's guest heap),
 *    the string/memory primitives of VCRUNTIME140, errno, invalid-parameter / purecall handlers.
 *  - kernel32 / api-ms-win-core-*: heap, VirtualAlloc family, TLS, critical sections, SRW locks,
 *    InitOnce, SList, module handles / GetProcAddress, startup info, command line, last error,
 *    processor features, time and counters (virtual clock driven by the executed steps).
 * Handlers are registered by bare function name, so every api-set DLL that forwards to kernel32
 * shares them. Single guest thread: locks never contend.
 */
void RegisterX64CrtAndKernelBaseShims(X64HybridExecutor& ex, const X64CrtShimConfig& config = {});

// Kernel waits seen from other shim modules (ws2_32 overlapped sockets), for the executor the shims above were registered
// on. `poll` runs with the execution token held every time a WaitFor* / NtWaitFor* checks its objects, before the check:
// it may complete I/O in guest memory and signal events. Pollers live as long as the registration (a new
// RegisterX64CrtAndKernelBaseShims on the same executor drops them).
bool X64AddWaitPoller(X64HybridExecutor& ex, std::function<void(X64HybridExecutor&)> poll);
// SetEvent / ResetEvent on a kernel event handle from another shim module (token held). False if `handle` is not an event.
bool X64SetEventHandleState(X64HybridExecutor& ex, uint64_t handle, bool signaled);

} // namespace macky
