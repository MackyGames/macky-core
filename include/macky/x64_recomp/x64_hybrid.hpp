#pragma once

#include "macky/clock_policy.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_native_abi.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <exception>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace macky {

struct ImageSnapshot; // macky/image_snapshot.hpp

// RFLAGS bits modelled by the interpreter.
namespace x64flags {
constexpr uint64_t CF = 1ull << 0;
constexpr uint64_t PF = 1ull << 2;
constexpr uint64_t AF = 1ull << 4;
constexpr uint64_t ZF = 1ull << 6;
constexpr uint64_t SF = 1ull << 7;
constexpr uint64_t DF = 1ull << 10;
constexpr uint64_t OF = 1ull << 11;
constexpr uint64_t TF = 1ull << 8; // trap flag: a single-step exception after the next instruction
constexpr uint64_t kArith = CF | PF | AF | ZF | SF | OF;
} // namespace x64flags

struct X64CpuState {
    enum Reg : int { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

    uint64_t gpr[16]{};      // RAX..R15, Intel encoding order
    uint64_t rip = 0;
    uint64_t rflags = 0x202; // bit 1 is always set, IF on
    alignas(32) uint8_t ymm[16][32]{}; // xmm i = low 16 bytes of ymm i
    uint32_t mxcsr = 0x1F80;
    uint64_t gs_base = 0;    // x64 TEB (gs:[0x30] = self)
    uint64_t fs_base = 0;

    bool Flag(uint64_t bit) const { return (rflags & bit) != 0; }
    void SetFlag(uint64_t bit, bool on) { rflags = on ? (rflags | bit) : (rflags & ~bit); }
};

enum class X64StopReason {
    None,
    Returned,               // RET reached the return sentinel pushed by Run
    UnsupportedImport,      // a trampoline with no registered shim
    UnsupportedInstruction, // the decoder does not know the opcode (valid x64 the executor lacks)
    MemoryFault,            // access outside every mapped segment
    Breakpoint,             // INT3 / UD2
    DivideError,
    // The fault codes above stop the run only when no guest exception can be delivered (no ntdll,
    // RegisterX64ExceptionShims not called, or no stack). Otherwise CPU faults become Windows
    // exceptions (x64_exceptions.hpp) and this one reports an exception no handler took (second
    // chance): X64RunResult::exception_code / exception_address say which.
    UnhandledException,
    ShimFailed,             // a shim returned false
    ExitRequested,          // a shim called RequestExit (ExitProcess and friends)
    Syscall,                // SYSCALL with a service number that has no registered handler
    StepLimit,
    Deadlock,               // every live guest thread waits forever (MACKY_THREADS=serial sees it at once)
    HostStop,               // the host called RequestStop (close flow, test script): a clean stop
};
const char* X64StopReasonName(X64StopReason reason);

// The host's cache line in bytes (sysctl hw.cachelinesize: 128 on Apple Silicon; 64 if unknown). CPUID leaf 1
// reports it as the CLFLUSH line size, so it matches what GetLogicalProcessorInformation says.
uint32_t X64HostCacheLineSize();

// How guest threads share the host (MACKY_THREADS, read when the executor is built):
//  - Serial (default, "serial"): every guest thread has its own host pthread, but one execution token lets a single
//    one interpret at a time. The token changes hands only at safe points: a blocking wait, Sleep / NtDelayExecution /
//    NtYieldExecution, a thread's end, and every kThreadQuantum steps, in round robin by creation order. The clock
//    stays virtual (global steps), so the same inputs give the same run, step by step.
//  - Concurrent ("concurrent"): reserved for step 8 of docs/hilos-invitados-estudio.md (no token, real clock). Not
//    implemented: asking for it runs Serial and says so once on stderr.
enum class X64ThreadMode { Serial, Concurrent };
X64ThreadMode X64ThreadModeFromEnv();

struct X64Thread; // one guest thread (defined after X64HybridExecutor)

struct X64ImportCall {
    std::string dll;
    std::string function;    // "#<ordinal>" for imports by ordinal
    uint64_t caller_rip = 0; // the CALL/JMP that entered the trampoline
    uint64_t return_address = 0;
    uint64_t step = 0;
    uint32_t thread_id = 0;  // guest thread that made the call
};

struct X64RunResult {
    X64StopReason reason = X64StopReason::None;
    uint64_t steps = 0;      // instructions executed plus imports dispatched
    uint64_t rip = 0;        // where execution stopped
    std::string error;
    // UnsupportedImport / ShimFailed: the import involved.
    std::string import_dll;
    std::string import_function;
    uint64_t import_caller_rip = 0;
    uint64_t import_return_address = 0;
    uint64_t exit_code = 0;  // ExitRequested
    // UnhandledException (and a fault that could not be delivered): the NTSTATUS and the address.
    uint32_t exception_code = 0;
    uint64_t exception_address = 0;
    uint32_t thread_id = 0;  // guest thread where the run stopped (another thread's stop ends the whole run)
    X64CpuState final_cpu{};
};

/**
 * 64-bit guest address space as a short list of segments (image, stack, TEB/PEB, trampolines,
 * test regions). Unlike the 32-bit GuestMemory there is no flat reservation: a 64-bit VA cannot
 * be mapped 1:1, and the startup path only needs a handful of regions. Segments are zero-filled
 * lazily (calloc) and never overlap.
 */
class X64GuestMemory {
public:
    bool Map(uint64_t base, uint64_t size, const std::string& name);
    // The segment that starts exactly at base. windows_dropped: the caller has dropped the windows over it, so Epoch stays.
    bool Unmap(uint64_t base, bool windows_dropped = false);
    void Clear();
    bool Read(uint64_t va, void* dst, size_t size) const;
    bool Write(uint64_t va, const void* src, size_t size);
    bool IsMapped(uint64_t va, size_t size) const;
    // Host pointer when [va, va + size) lies in one segment, nullptr otherwise.
    uint8_t* Translate(uint64_t va, size_t size = 1);
    // The segment holding va: its base, size and host bytes (native modules cache it as a window).
    bool SegmentOf(uint64_t va, uint64_t& base, uint64_t& size, uint8_t*& host);
    const uint8_t* Translate(uint64_t va, size_t size = 1) const;
    // Grows when a segment goes away: a host pointer or window taken before is no longer good. (A new one does not
    // move the others.)
    uint64_t Epoch() const { return epoch_; }
    // Name of the segment holding va ("" when unmapped): diagnostics.
    std::string SegmentName(uint64_t va) const;

private:
    struct FreeDeleter {
        void operator()(uint8_t* p) const { std::free(p); }
    };
    struct Segment {
        uint64_t base = 0;
        uint64_t size = 0;
        std::string name;
        std::unique_ptr<uint8_t, FreeDeleter> bytes;
    };
    const Segment* Find(uint64_t va, size_t size) const;

    std::vector<Segment> segs_;
    mutable size_t last_ = 0;
    uint64_t epoch_ = 0;
};

/**
 * Hybrid x86-64 executor over a Pe64Image, the base for running PE32+ startup code (CRT init,
 * unpackers) in native ARM64 C++ before static recompilation. Counterpart of X86HybridExecutor
 * for PE32. Imports go through one trampoline per IAT slot; shims follow the Windows x64 ABI
 * (RCX, RDX, R8, R9, then stack arguments above the 32-byte shadow space; result in RAX).
 * An import without a shim stops the run with StopReason::UnsupportedImport.
 */
struct X64ExceptionState; // x64_exceptions.cpp

// A CPU fault the interpreter turns into a Windows exception (x64_exceptions.hpp).
struct X64CpuException {
    uint32_t code = 0;         // NTSTATUS (0xC000001D, 0xC0000005, 0x80000003, ...)
    uint64_t address = 0;      // ExceptionAddress
    uint64_t context_rip = 0;  // CONTEXT.Rip the handlers see
    uint32_t nparams = 0;
    uint64_t params[2]{};      // ExceptionInformation[0..1]
};

// A call of translated code to an import that runs without the executor lock (MACKY_THREADS=concurrent, x64_shims_inline.cpp).
// Guest memory goes through At, under the rules of translated code itself (NativeTranslate): null means the access is not a
// plain one, and the function must return false.
class X64HybridExecutor;
struct X64InlineCall {
    X64HybridExecutor& ex;
    macky_x64::X64State& s;
    uint32_t tid;
    uint64_t freed = 0;
    uint64_t Arg(int i) const; // 0..3: RCX RDX R8 R9
    void Ret(uint64_t v);
    uint8_t* At(uint64_t va, uint64_t size, bool write);
    bool Waited(uint64_t lock) const;     // a thread waits for this lock (BlockCurrentThread's key)
    void Freed(uint64_t lock) { freed = lock; } // after the release
};

// A shim body run as an inline import: what bodies use of X64HybridExecutor (Arg, ReadMem, WriteMem...), over X64InlineCall. An
// access that translated code cannot make leaves the body with X64InlineMiss, and the shim makes the whole call: a body must
// have no effect before its last access.
struct X64InlineMiss {};
struct X64InlineArgs {
    static constexpr bool kInline = true;
    X64InlineCall& c;
    uint64_t Arg(int i) const;
    bool ReadMem(uint64_t va, void* out, uint64_t n) const;
    bool WriteMem(uint64_t va, const void* in, uint64_t n) const;
    bool ReadU32(uint64_t va, uint32_t& v) const { return ReadMem(va, &v, 4); }
    bool ReadU64(uint64_t va, uint64_t& v) const { return ReadMem(va, &v, 8); }
    bool WriteU32(uint64_t va, uint32_t v) const { return WriteMem(va, &v, 4); }
    bool WriteU64(uint64_t va, uint64_t v) const { return WriteMem(va, &v, 8); }
    std::string ReadCString(uint64_t va, size_t max) const;
};

class X64HybridExecutor {
public:
    using ImportHandler = std::function<bool(X64CpuState& cpu, X64HybridExecutor& exec)>;

    // Fixed layout of the non-image segments (user-mode addresses a PE32+ never asks for).
    static constexpr uint64_t kStackLimit = 0x00000000'7F000000ull;   // lowest stack byte
    static constexpr uint64_t kTebVa = 0x00000000'7FFD0000ull;
    static constexpr uint64_t kPebVa = 0x00000000'7FFDF000ull;
    // Process heap (PEB.ProcessHeap == GetProcessHeap()) and the headers of RtlCreateHeap/HeapCreate heaps:
    // one mapped region of 16 slots of 0x1000 bytes holding a Windows 10 x64 _HEAP header each.
    static constexpr uint64_t kHeapHeaderVa = 0x00000000'7FD00000ull; // below the 256 thread-TEB slots (down to 0x7FDD0000)
    static constexpr uint64_t kHeapHeaderSlot = 0x1000;
    static constexpr int kHeapHeaderSlots = 16;
    // PEB.ProcessParameters (RTL_USER_PROCESS_PARAMETERS) and its strings. Every static CRT reads its Flags when a thread or the
    // process ends (AppPolicy), so it is never NULL. Environment is left NULL: GetEnvironmentStrings is the way in.
    static constexpr uint64_t kProcessParamsVa = 0x00000000'7FD20000ull;
    static constexpr uint64_t kProcessParamsSize = 0x10000;
    static constexpr uint64_t kUserSharedData = 0x00000000'7FFE0000ull; // KUSER_SHARED_DATA (fixed by Windows)
    static constexpr uint64_t kTrampolineBase = 0x00007FFE'00000000ull;
    static constexpr uint64_t kTrampolineStride = 16;
    static constexpr uint64_t kTrampolineRegionSize = 0x00100000ull; // 64 Ki slots
    // Return address Run pushes before the first instruction: RET to it ends the run.
    static constexpr uint64_t kReturnSentinel = kTrampolineBase + kTrampolineRegionSize - kTrampolineStride;
    // Return addresses CallGuest pushes, one per nesting level (top of the trampoline region,
    // just below kReturnSentinel; never handed out as import trampolines).
    static constexpr int kMaxGuestCallDepth = 64;
    static constexpr uint64_t kGuestCallSentinelBase = kReturnSentinel - kTrampolineStride * kMaxGuestCallDepth;
    // Return address of a guest thread's start routine: RET to it ends the thread (exit code = EAX), as
    // RtlUserThreadStart does with RtlExitUserThread. Just below the CallGuest sentinels.
    static constexpr uint64_t kThreadExitSentinel = kGuestCallSentinelBase - kTrampolineStride;
    // Guest heap (HeapAlloc / malloc) and VirtualAlloc arena: dedicated 64-bit segments above the
    // 4 GiB line and away from the image, so a pointer truncated to 32 bits faults instead of aliasing.
    static constexpr uint64_t kHeapBase = 0x00000002'00000000ull;
    static constexpr uint64_t kHeapChunk = 0x10000000ull;            // 256 MiB per mapped chunk
    static constexpr uint64_t kHeapMaxSize = 0x00000001'00000000ull; // 4 GiB of heap VA
    static constexpr uint64_t kVirtualBase = 0x00000004'00000000ull;
    // 64 GiB of VirtualAlloc VA (lazily backed: untouched pages cost no RAM). Windows x64 hands out reservations from a 128 TiB
    // space; AoMRT_s.exe's allocator reserves ~4 GiB of big blocks it never frees and treats a NULL as fatal.
    static constexpr uint64_t kVirtualSize = 0x00000010'00000000ull;
    // Synthetic loader images for system / imported DLLs (PEB->Ldr + export directories whose
    // functions are import trampolines): one 1 MiB slot each; the last MiB holds PEB_LDR_DATA
    // and the LDR_DATA_TABLE_ENTRY records. Placed so every trampoline is < 4 GiB above a base.
    static constexpr uint64_t kModuleBase = 0x00007FFD'F0000000ull;
    static constexpr uint64_t kModuleSlot = 0x00100000ull;
    static constexpr uint64_t kModuleRegionSize = 0x04000000ull; // 63 modules + loader data
    static constexpr uint64_t kAllocationGranularity = 0x10000;
    static constexpr uint64_t kPageSize = 0x1000;
    static constexpr uint32_t kGuestProcessId = 0x1000;
    static constexpr uint32_t kGuestThreadId = 0x1004; // the main thread; thread n gets kGuestThreadId + 4 * n
    // TEBs of the other threads: one 0x2000 slot each, downward from kTebVa (thread n at kTebVa - n * kTebStride).
    static constexpr uint64_t kTebStride = 0x2000;
    static constexpr size_t kMaxThreads = 256;
    // Serial mode: steps a thread runs before the token moves on (1 ms of virtual time).
    static constexpr uint64_t kThreadQuantum = 100000;
    // Threads at THREAD_PRIORITY_TIME_CRITICAL (SetThreadPriority: audio mixers) take the token before any other runnable
    // thread and keep it at the end of a quantum, as Windows schedules them. After this many quanta in a row the others get
    // one: unlike a PC there is a single virtual CPU, and a critical thread that spins must not stop the one it waits for.
    static constexpr int kPriorityTimeCritical = 15;
    static constexpr uint64_t kMaxCriticalQuanta = 50;
    // BoostCurrentThread: the instructions a thread may run with every second turn after its I/O completed (1 s of virtual
    // time; an interpreted TLS 1.2 handshake with its chain check is about 50 million).
    static constexpr uint64_t kIoBoostSteps = 1000 * kThreadQuantum;

    X64HybridExecutor();
    // What PEB.ProcessParameters holds: Windows paths and the command line, at most 32 KiB in all (the rest is cut).
    // The directory is the one the process starts in: SetCurrentDirectory does not write it back.
    void SetProcessParameters(std::u16string image_path, std::u16string command_line, std::u16string current_directory);
    ~X64HybridExecutor();
    X64HybridExecutor(const X64HybridExecutor&) = delete;
    X64HybridExecutor& operator=(const X64HybridExecutor&) = delete;

    // Clears everything and maps stack, TEB/PEB and the trampoline region (no image).
    bool Reset(uint64_t stack_size = 0x00100000ull);
    // Reset, then map the image at its ImageBase (headers + sections, .bss zeroed) and point each
    // regular IAT slot at its own trampoline. Delay-load slots keep their in-image helper thunks.
    // The Pe64Image must outlive the executor only for EntryPointVa(); the bytes are copied.
    bool LoadPe(const Pe64Image& pe, uint64_t stack_size = 0x00100000ull);

    // Static imports of the loaded PE without a handler (they fail only when called). Run() prints it once as an
    // "[imports]" line, like the x86 executor. Delay-load imports are not counted: they bind when first used.
    struct ImportCoverage {
        size_t total = 0, dlls = 0;
        std::vector<std::string> missing; // "dll!function", in import order
    };
    ImportCoverage CheckImportCoverage() const;
    const std::string& Error() const { return error_; }
    uint64_t ImageBase() const { return image_base_; }
    uint64_t ImageSize() const { return image_size_; } // SizeOfImage rounded to a page
    uint64_t EntryPoint() const { return entry_point_; }

    // "Func" matches that function in any DLL; "dll.dll!Func" only in that DLL (case-insensitive
    // DLL name). Ordinals: "dll.dll!#12". Handlers read arguments with Arg() and set cpu.gpr[RAX].
    void RegisterImport(const std::string& name, ImportHandler handler);
    // A second implementation of an import registered under exactly this name, for concurrent threads (X64InlineCall). False: the
    // handler makes the call. A later RegisterImport of the name removes it.
    using InlineImport = std::function<bool(X64InlineCall&)>;
    void SetInlineImport(const std::string& name, InlineImport fn);
    // New trampoline for (dll, function) outside any PE (synthetic tests, GetProcAddress results).
    uint64_t AddImportTrampoline(const std::string& dll, const std::string& function);
    // Data imports (an `__imp_` slot the image reads as the ADDRESS of an object, e.g. std::locale::id): rewrites every IAT
    // slot of the loaded PE that imports `function` (any DLL) to `value`. Returns how many slots were patched (0 when the
    // image does not import it). Call after LoadPe; the import must not also be called as a function.
    size_t PatchImportSlots(const std::string& function, uint64_t value);
    // True when the loaded image imports anything from `dll` (case-insensitive): the DLL counts as
    // loaded for GetModuleHandle.
    bool HasImportDll(const std::string& dll) const;
    // Loader view (PEB->Ldr, InLoadOrder: main image, ntdll, kernel32, kernelbase, ucrtbase, then
    // every non-api-set DLL the image imports). Each synthetic module has PE headers and an
    // export directory listing the functions known for it (its imports by the image plus
    // AddLoaderExport names); exported RVAs land on import trampolines.
    uint64_t LoaderModuleBase(const std::string& dll) const; // 0 if not loaded
    std::string LoaderModuleName(uint64_t base) const;       // "" if base is not a module
    std::vector<uint64_t> LoaderModuleBases() const;         // bases in load order (main image first once the loader exists)
    uint64_t AddLoaderModule(const std::string& dll);        // loads (or finds) a module
    void AddLoaderExport(const std::string& dll, const std::string& function);
    void SetMainModulePath(const std::string& windows_path); // FullDllName/BaseDllName of the image
    // Trampoline VA bound to (dll, function), 0 if there is none.
    uint64_t TrampolineFor(const std::string& dll, const std::string& function) const;

    // ---- Real PE32+ guest DLLs (x64_guest_modules.cpp) ----
    // Directory on the host where the game's own PE32+ DLLs live (e.g. PlayFab*.dll). When set, an
    // unshimmed import from a non-system DLL found there is loaded lazily on first call.
    void SetGuestDllDirectory(const std::string& host_dir);
    // Where `macky_recomp <dll> --dll-cache <dir>` left the native modules of guest DLLs (x64_guest_dll_cache.hpp). A DLL
    // that has one there is mapped at the base it was built for and runs natively. Default: MACKY_X64_DLL_MODULES, or none.
    void SetGuestDllModuleDirectory(const std::string& host_dir) { guest_dll_module_dir_ = host_dir; }
    // Maps a PE32+ DLL from disk, relocates it if its preferred ImageBase is taken, recursively loads
    // dependent game DLLs, binds its IAT (forwarding data imports and shims), runs TLS callbacks and
    // DllMain(DLL_PROCESS_ATTACH), and patches matching main-image IAT slots. Returns base or 0.
    uint64_t LoadGuestDll(const std::string& host_path, std::string* error = nullptr, bool run_init = true);
    // The same for a DLL the guest must not see: no entry in PEB->Ldr, and neither GetModuleHandle nor an import finds it by
    // name. For code of a system DLL whose name belongs to host shims (LoadX64GuestMath).
    uint64_t LoadPrivateGuestDll(const std::string& host_path, std::string* error = nullptr);
    uint64_t GuestDllExportAt(uint64_t base, const std::string& function) const;
    uint64_t FindGuestDllBase(const std::string& dll) const;
    uint64_t FindGuestDllExport(const std::string& dll, const std::string& function) const;
    // LoadLibrary search for a game DLL: an already loaded guest DLL, else the file of that name in the
    // guest DLL directory (the application directory, first in Windows' search order), loaded and
    // initialized. Returns 0 for system / host-shimmed DLLs and when the file is not there.
    uint64_t LoadGuestDllFromDirectory(const std::string& dll, std::string* error = nullptr);
    // Original file name (as on disk) of a loaded guest DLL by base, empty if `base` is not one.
    std::string GuestDllFileName(uint64_t base) const;

    // ---- Direct NT system calls ----
    // Guest code may skip ntdll and issue SYSCALL itself (anti-tamper stubs, SysWhispers-style
    // resolvers that rank ntdll's Nt*/Zw* exports by address or read the `mov eax, imm32` of each
    // stub). The synthetic ntdll therefore exports Nt<X> and Zw<X> for every service in
    // NtSyscallNames(), both pointing at one Windows x64 stub inside the ntdll image:
    //   mov r10, rcx; mov eax, <n>; test byte [7FFE0308h], 1; jne +3; syscall; ret; int 2Eh; ret
    // laid out every 0x20 bytes in service-number order, as in the real ntdll. The numbers are
    // macky's own (index in NtSyscallNames(), append-only), not a Windows build's: a resolver
    // that ranks by address or parses the stub gets exactly them.
    // A SYSCALL runs the handler registered for eax with the NT x64 syscall ABI (SyscallArg) and
    // puts its NTSTATUS in RAX; RCX = next RIP and R11 = RFLAGS, as the CPU leaves them. A number
    // with no handler stops the run with X64StopReason::Syscall naming the service.
    using SyscallHandler = std::function<uint32_t(X64HybridExecutor& exec)>; // returns NTSTATUS
    static const std::vector<std::string>& NtSyscallNames(); // "Nt..." names, index = number
    static int SyscallNumber(const std::string& name);       // "NtX" or "ZwX"; -1 if not a service
    // Also binds "ntdll.dll!NtX" / "ntdll.dll!ZwX" imports (IAT, GetProcAddress) to the handler.
    void RegisterSyscall(const std::string& nt_name, SyscallHandler handler);
    // Syscall argument i: 0..3 from R10/RDX/R8/R9, 4+ from [rsp + 0x28 + 8 * (i - 4)] (the stub was
    // CALLed: return address, then the caller's 32-byte shadow space).
    uint64_t SyscallArg(int index) const;
    // From a syscall handler: a case the emulation does not model (an information class, a flag).
    // The run stops with X64StopReason::Syscall and this text instead of returning a made-up status.
    void StopSyscall(const std::string& why);
    // VA of the ntdll stub for "NtX"/"ZwX", 0 if it is not a service or ntdll is not mapped.
    uint64_t SyscallStub(const std::string& name) const;
    static constexpr uint32_t kSyscallStubRva = 0x80000; // stubs: ntdll base + this + 0x20 * n
    static constexpr uint32_t kSyscallStubStride = 0x20;
    // ntdll!KiUserExceptionDispatcher starts as on Windows 10/11 x64 with
    //   cld; mov rax, [rip + Wow64PrepareForException]
    // and the slot is a real (unexported) ntdll variable at kWow64PrepareForExceptionRva. Code that
    // hooks exception dispatch reads that instruction to find the slot and writes its handler there
    // (AoMRT_s.exe: 0x14376a0c6..0x14376a1d5). The rest of the body jumps to the import trampoline
    // "ntdll.dll!KiUserExceptionDispatcher": guest exceptions are not delivered yet, so running it
    // stops the run there.
    static constexpr uint32_t kKiUserExceptionDispatcherRva = 0x70000;
    static constexpr uint32_t kWow64PrepareForExceptionRva = 0x78000;
    // Guest VA of ntdll's Wow64PrepareForException pointer (0 when ntdll is not mapped).
    uint64_t Wow64PrepareForExceptionSlot() const {
        const uint64_t b = LoaderModuleBase("ntdll.dll");
        return b ? b + kWow64PrepareForExceptionRva : 0;
    }

    // ---- Guest exceptions (x64_exceptions.cpp / .hpp) ----
    // Delivers a fault to the guest as Windows x64 does: CONTEXT + EXCEPTION_RECORD + machine
    // frame on the guest stack, then ntdll!KiUserExceptionDispatcher. false when it cannot be
    // delivered (exceptions not installed, no ntdll, stack exhausted): the run then stops.
    bool DeliverException(const X64CpuException& e);
    // From a shim or syscall handler that replaced the whole CPU state (NtContinue, RtlRestoreContext):
    // resumes the guest at `state` instead of returning to the caller. Inside nested CallGuest calls
    // whose frames the new RSP abandons (an unwind past them), those calls are unwound too.
    void ResumeGuest(const X64CpuState& state);
    // From a shim: end the run after this import with `reason` (cpu as the shim left it).
    void StopRun(X64StopReason reason, const std::string& why, uint32_t exception_code = 0, uint64_t exception_address = 0);
    X64ExceptionState* ExceptionState() const { return exc_.get(); }
    void InstallExceptionState(std::shared_ptr<X64ExceptionState> state) { exc_ = std::move(state); }
    // Stack slot (RSP at the shim's entry, i.e. the address of its return address into the guest)
    // of the shim that made the CallGuest at nesting level `depth` (0-based); 0 if out of range.
    uint64_t GuestCallerRsp(int depth) const;
    // Pages with PAGE_GUARD (VirtualAlloc'd memory): the first access raises STATUS_GUARD_PAGE_VIOLATION
    // and clears the guard, as on Windows.
    bool IsGuardPage(uint64_t va) const { return !guard_pages_.empty() && guard_pages_.count(va & ~(kPageSize - 1)) != 0; }
    // Diagnostics: do not add this call (import or syscall) to ImportLog(). For per-trap traffic
    // (NtContinue, the exception dispatcher) so millions of traps do not grow the log.
    void SetQuietImport(const std::string& dll, const std::string& function);
    void SetQuietSyscall(const std::string& nt_name);

    // Runs from rip until a stop. max_steps == 0: unlimited.
    X64RunResult Run(uint64_t start_rip, uint64_t max_steps = 1000000);
    X64RunResult RunFromEntry(uint64_t max_steps = 1000000) { return Run(entry_point_, max_steps); }
    // Static TLS (IMAGE_TLS_DIRECTORY), set up by LoadPe as the Windows loader does: the template
    // [StartAddressOfRawData, EndAddressOfRawData) + SizeOfZeroFill is copied to a guest-heap
    // block, *AddressOfIndex = 0 and TEB.ThreadLocalStoragePointer[0] = block.
    uint64_t TlsBlock() const { return tls_block_; }
    const std::vector<uint64_t>& TlsCallbacks() const { return tls_callbacks_; }
    // Calls every TLS callback as callback(ImageBase, reason, nullptr), in directory order, before
    // the entry point (reason 1 = DLL_PROCESS_ATTACH). Stops at the first callback that does not
    // return; the returned result is that callback's (Returned with steps summed otherwise).
    X64RunResult RunTlsCallbacks(uint32_t reason = 1, uint64_t max_steps = 1000000);

    // CPU of the current guest thread (the one this host thread runs; the main thread outside guest threads).
    X64CpuState& Cpu();
    const X64CpuState& Cpu() const;
    const std::vector<X64ImportCall>& ImportLog() const { return import_log_; }
    // Recording every import/syscall call allocates two strings per dispatch (tens of millions of entries
    // on long game runs). Enabled by default for unit tests; disable for real game execution.
    void SetImportLogging(bool enabled) { import_logging_ = enabled; }
    bool ImportLogging() const { return import_logging_; }
    uint64_t ImportsDispatched() const { return imports_dispatched_; }
    // Steps of every guest thread together (instructions plus imports). Safe to read from any host thread (a
    // relaxed atomic, e.g. the dev console's probe); only the thread holding the token writes it.
    uint64_t StepsExecuted() const { return steps_.load(std::memory_order_relaxed); }
    uint64_t TotalSteps() const { return StepsExecuted(); }
    // Start address of the instruction the last running guest thread executed, and that thread's id. Readable from
    // any host thread; published every 4096 steps, at each token handoff and when a run stops (approximate in between).
    uint64_t LastRip() const { return last_rip_.load(std::memory_order_relaxed); }
    uint32_t LastThreadId() const { return last_tid_.load(std::memory_order_relaxed); }
    // One read for a probe on another host thread (dev console): relaxed atomics, no lock, never blocks the run.
    struct ProbeSnapshot {
        uint64_t total_steps = 0;    // StepsExecuted(): every guest thread together
        uint64_t last_rip = 0;       // LastRip()
        uint32_t last_thread_id = 0; // LastThreadId()
        uint32_t live_threads = 0;   // guest threads not yet ended (main included)
    };
    ProbeSnapshot ProbeLive() const {
        return {StepsExecuted(), LastRip(), LastThreadId(), live_threads_.load(std::memory_order_relaxed)};
    }
    // Diagnostics: keep the start address of the last n instructions executed (0 = off, the
    // default). RipHistory() returns them oldest first.
    void EnableRipHistory(size_t n) { rip_history_.assign(n, 0); rip_history_pos_ = 0; }
    std::vector<uint64_t> RipHistory() const;

    // ---- Guest threads (docs/hilos-invitados-estudio.md, steps 1-3) ----
    // Thread 0 is the main thread (id kGuestThreadId, TEB kTebVa, the Reset stack); it runs on whichever host thread
    // calls Run. CreateGuestThread gives a new thread its own TEB (Self, stack bounds, ClientId, the static TLS
    // block and inline TLS slots), a stack with a guard page, and a host pthread that waits for the token. It starts
    // at `start` with RCX = param and returns into kThreadExitSentinel. Unless skip_attach, the TLS callbacks run
    // first with DLL_THREAD_ATTACH (2) on that thread, and with DLL_THREAD_DETACH (3) when it ends.
    struct ThreadOptions {
        uint64_t stack_size = 0;  // 0: the image's SizeOfStackReserve (1 MiB without an image)
        bool suspended = false;   // CREATE_SUSPENDED: runs after ResumeGuestThread
        bool skip_attach = false; // THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH
    };
    X64Thread* CreateGuestThread(uint64_t start, uint64_t param, const ThreadOptions& options);
    X64Thread& CurrentThread();
    const X64Thread& CurrentThread() const;
    X64Thread* FindThread(uint32_t id) const;           // nullptr if no such thread (finished ones stay listed)
    std::vector<X64Thread*> Threads() const;            // creation order, main first
    uint32_t CurrentThreadId() const;                   // = TEB.ClientId.UniqueThread (gs:[0x48])
    uint64_t Teb() const;                               // TEB of the current thread (gs base)
    X64ThreadMode ThreadMode() const { return thread_mode_; }
    // Overrides MACKY_THREADS. Only before any guest thread or Run (tests).
    void SetThreadMode(X64ThreadMode mode);
    // Concurrent mode, since construction: how the executor lock behaved (docs/hilos-invitados-estudio.md, section 12).
    struct LockStats {
        uint64_t acquires = 0, contended = 0, wait_ns = 0; // times a guest thread took it, found it taken, and waited for it
        uint64_t starved = 0, longest_wait_ns = 0;         // times one had to be put before all the others; the longest wait
        uint64_t native_ns = 0;                            // time in translated code, all threads together
        uint64_t shootdowns = 0, shootdown_ns = 0;         // times the others were made to leave translated code
        uint64_t late_wakes = 0; // waits a thread found satisfied by looking again on its own: nobody woke it (a missing wake)
    };
    LockStats GetLockStats() const { return lock_stats_; }
    // MACKY_X64_WAKE_TRACE=1 (off by default: it reads the clock at every lock): what the executor lock is held for, in the
    // [perf] x64 wake scan line of MACKY_PERF_LOG. Everything here changes with the lock held. socket_polls and socket_calls
    // count always.
    struct WakeStats {
        uint64_t held_ns = 0;                                    // the lock, by guest threads, whatever for
        uint64_t scans = 0, asked = 0, scan_ns = 0;              // WakeReady: calls, waits it evaluated, time
        uint64_t socket_polls = 0, socket_calls = 0, socket_ns = 0; // pending overlapped receives: passes over them, recvmsg calls, time
    };
    static bool WakeTrace();
    void NoteSocketPoll(uint64_t calls, uint64_t ns) {
        ++wake_stats_.socket_polls;
        wake_stats_.socket_calls += calls;
        wake_stats_.socket_ns += ns;
    }
    WakeStats GetWakeStats() const { return wake_stats_; }
    // Waits of the current guest thread. `ready` is called with the token held, only when the scheduler considers
    // this thread (deterministic order): it must check the condition and, when true, consume it (take the mutex,
    // reset the auto-reset event...) in one go. Ready: it returned true; Timeout: `micros` of virtual time passed
    // (infinite = false); Deadlock: no thread could ever satisfy it (the caller stops as it did single-threaded).
    // micros == 0 with !infinite polls once without giving up the token.
    enum class WaitResult { Ready, Timeout, Deadlock };
    // `key`: the address of the guest lock (critical section, SRW lock, mutex) that `ready` tries to take, and depends on nothing
    // else. Whoever frees that lock calls WakeKey(key), and no other call has to look at this wait. 0: any import may end it.
    WaitResult BlockCurrentThread(const std::function<bool()>& ready, bool infinite, uint64_t micros, const std::string& what, uint64_t key = 0);
    void WakeKey(uint64_t key);
    // Waits a host thread can end (an audio device's callback): `wakeable(tid)` says whether guest thread `tid` is waiting for
    // one now. When nobody can run and the nearest deadline (or an infinite wait) is such a thread's, the host sleeps in short
    // slices and re-checks the waits, up to the wait's real duration, instead of jumping the clock or reporting a deadlock.
    // Token held; set at registration time.
    void AddHostWakeSource(std::function<bool(uint32_t tid)> wakeable) { host_wake_.push_back(std::move(wakeable)); }
    // Concurrent mode: a host thread saw something that a wait poller (X64AddWaitPoller) will turn into the end of a wait. Makes one
    // blocked guest thread look at all the waits, for nobody else may be running. From any thread but a guest's; gives up when
    // `quit` is set, because the host may hold the executor lock while it stops that thread.
    void HostEvent(const std::atomic<bool>& quit);
    // How many things HostEvent may still be called for: while there are any, guest threads that all wait are not a deadlock. Lock held.
    // Each source counts its own.
    void SetHostEventsPending(const void* who, size_t n) {
        if (n) host_events_pending_[who] = n;
        else host_events_pending_.erase(who);
    }
    // Long host work that touches no guest-visible state (a network exchange, generating a key): `work` runs on a host thread
    // while the current guest thread waits without the execution token, so the others, the audio mixer among them, keep running.
    // It must own what it uses (shared_ptr captures): when the thread is killed meanwhile, it is left to finish alone. Guest
    // memory, CallGuest and shim state belong before or after it. True: done, with the I/O boost. False: the run is stopping.
    bool RunOnHost(std::function<void()> work, const std::string& what);
    // Waits without the token for something the host does (`ready` runs with the token); then the I/O boost. False: the run
    // is stopping.
    bool WaitOnHost(const std::function<bool()>& ready, const std::string& what);
    // Host work that is nearly always immediate but may stall (a disk): it runs here and, past kSlowWorkNs, the token goes to
    // the other threads until it ends. Same limits on `work` as RunOnHost, but it may use the caller's locals.
    static constexpr uint64_t kSlowWorkNs = 3000000;
    void RunMaybeSlow(const std::function<void()>& work, const std::string& what);
    // Token accounting of the calling guest thread: instructions it ran and host time it spent waiting for its turn.
    uint64_t CurrentThreadSteps() const;
    uint64_t CurrentThreadTokenWaitNs() const;
    // The current thread's I/O wait just completed (a socket is ready): until it has run kIoBoostSteps more it gets every
    // second turn, however many threads are busy. Windows raises such a thread's priority (IO_NETWORK_INCREMENT) and has other
    // CPUs for the rest; with one virtual CPU, round robin among ten busy threads made it miss the peer's timeout.
    void BoostCurrentThread();
    // Sleep(0) / NtYieldExecution / SwitchToThread: gives the token to the next ready thread; false if none, or if one was
    // woken less than kWakeLatencySteps ago and the caller is not spinning (it yielded kSpinYieldSteps or more before).
    static constexpr uint64_t kWakeLatencySteps = 10000, kSpinYieldSteps = 256;
    bool YieldCurrentThread();
    // ExitThread / RtlExitUserThread / NtTerminateThread on itself, from a shim: never returns on a secondary thread
    // (unwinds to its host entry). On the main thread it ends the process (RequestExit), a documented deviation.
    void ExitCurrentThread(uint32_t code);
    // TerminateThread / NtTerminateThread on any thread: on itself delegates to ExitCurrentThread; on a secondary thread
    // marks it Finished immediately without running DLL_THREAD_DETACH and invokes the exit hook so waiters wake up.
    void TerminateGuestThread(X64Thread& t, uint32_t code);
    // NtSuspendThread / NtResumeThread on a thread (previous count). Suspending the current thread parks it here.
    uint32_t SuspendGuestThread(X64Thread& t);
    uint32_t ResumeGuestThread(X64Thread& t);
    // Called on the ending thread, with the token, after DLL_THREAD_DETACH: shims signal the thread object and
    // abandon the mutexes it owned.
    void SetThreadExitHook(std::function<void(X64Thread&)> hook) { thread_exit_hook_ = std::move(hook); }

    // Windows x64 argument i (0-based) of the import being dispatched: 0..3 come from
    // RCX/RDX/R8/R9, 4+ from [rsp + 8 + 32 + 8 * (i - 4)] (return address, then shadow space).
    uint64_t Arg(int index) const;
    // Virtual clock shared by every time shim (QueryPerformanceCounter, GetTickCount*, timeGetTime,
    // GetSystemTime*, NtQuerySystemTime, NtQueryPerformanceCounter) and KUSER_SHARED_DATA: 100 executed
    // steps per microsecond plus an offset, strictly increasing across reads. Under
    // ClockPolicy::kWallSync a query first syncs the clock with the host's (rules (1) and (3)).
    uint64_t VirtualMicros();
    // How the virtual clock relates to the host's: the same policy, names and caps as the x86
    // executor (macky/clock_policy.hpp). kDeterministic (default): never reads the host clock.
    // kWallSync (opt-in, live play): catches up to the wall at every query, wait and thread switch,
    // holds a busy lead back past 1 ms, and an idle jump waits on the host until the wall reaches it.
    // MACKY_CLOCK=det|wall overrides the policy asked for. Kept across Reset().
    using ClockPolicy = ::macky::ClockPolicy;
    using ClockSyncStats = ::macky::ClockSyncStats;
    void SetClockPolicy(ClockPolicy policy);
    ClockPolicy GetClockPolicy() const { return clock_policy_; }
    // Virtual CPU speed in guest steps per microsecond (default 100 = 100 MHz for deterministic tests;
    // set to e.g. 3000 = 3.0 GHz for modern multi-threaded x64 games so real-time watchdogs don't expire
    // while heavy startup work burns billions of instructions). Preserved across Reset().
    void SetStepsPerMicrosecond(uint64_t steps_per_us) {
        const uint64_t next = steps_per_us == 0 ? 1 : steps_per_us;
        if (next == steps_per_us_) return;
        if (concurrent_) { steps_per_us_ = next; return; }
        const uint64_t now = VirtualNow();
        steps_per_us_ = next;
        const uint64_t base = StepsExecuted() / steps_per_us_;
        clock_bump_ = now >= base ? (now - base) : 0;
        last_clock_us_ = std::max(last_clock_us_, now);
    }
    uint64_t StepsPerMicrosecond() const { return steps_per_us_; }
    const ClockSyncStats& GetClockSyncStats() const { return clock_sync_stats_; }
    // Adds `micros` to the clock offset at once (the x86 AdvanceVirtualClock: work the host ran in no
    // time). Under kWallSync a lead past the wall is held back right away (rule 3), so a guest that
    // waits must use IdleUntil or BlockCurrentThread instead, which wait on the host.
    void AdvanceVirtualClock(uint64_t micros) {
        if (concurrent_) __atomic_fetch_add(&clock_bump_, micros, __ATOMIC_RELAXED); // RealNanos() reads it without the lock
        else clock_bump_ += micros;
        if (WallSync()) HoldLeadToWall(WallVirtualMicros());
        RefreshSharedData();
    }
    // A guest thread with nothing to do until virtual time `deadline_us` (a GetMessage wait on a timer).
    // kDeterministic: the clock jumps to the deadline. kWallSync: one bounded host sleep (at most
    // clock_sync::kIdleChunkUs) and the clock moves to min(deadline, wall); the caller loops and
    // re-checks its wake condition (input may arrive meanwhile). Returns VirtualNow().
    uint64_t IdleUntil(uint64_t deadline_us);
    // The virtual clock without advancing it (what wait deadlines are measured against). Concurrent guest threads: real time
    // (plus AdvanceVirtualClock), which every CPU of a machine shares; steps of parallel threads add up to no clock.
    uint64_t VirtualNow() const {
        if (concurrent_) return std::max(RealNanos() / 1000, last_clock_us_);
        return std::max(StepsExecuted() / steps_per_us_ + clock_bump_, last_clock_us_);
    }
    // RDTSC: an invariant 3.0 GHz counter on that clock, `ran` instructions after the last one StepsExecuted() counts.
    uint64_t Tsc(uint64_t ran) const {
        if (concurrent_) return RealNanos() * 3;
        const uint64_t steps = StepsExecuted() + ran;
        return std::max(steps / steps_per_us_ + clock_bump_, last_clock_us_) * 3000 + (steps % steps_per_us_) * 3000 / steps_per_us_;
    }
    uint64_t RealNanos() const { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - real_anchor_ns_ + __atomic_load_n(&clock_bump_, __ATOMIC_RELAXED) * 1000; }
    // QueryPerformanceCounter and its relatives: 10 MHz on the same clock. Concurrent guest threads read it without the lock, so
    // it never goes back, but two reads within 100 ns may agree, as on Windows. Otherwise it is VirtualMicros(), which moves on.
    uint64_t ClockTicks() { return concurrent_ ? RealNanos() / 100 : VirtualMicros() * 10; }
    // Wall clock of the guest: FILETIME (UTC) = FileTimeOrigin() + VirtualMicros() * 10. The origin
    // is the host's wall clock when the executor was constructed (a plausible present, so file
    // times on disk are in the guest's past, as on a real machine) and survives Reset(); the clock
    // then advances only with executed steps. SetFileTimeOrigin pins it for deterministic tests.
    uint64_t FileTimeOrigin() const { return filetime_origin_; }
    void SetFileTimeOrigin(uint64_t filetime) { filetime_origin_ = filetime; RefreshSharedData(); }
    // The same instant as GetSystemTimeAsFileTime: advances the clock (strictly increasing).
    uint64_t SystemFileTime() { return filetime_origin_ + VirtualMicros() * 10; }
    // Host wall clock as a FILETIME (100 ns since 1601-01-01 UTC).
    static uint64_t HostFileTimeNow();
    // KUSER_SHARED_DATA TimeZoneBias (100 ns units, UTC = local + bias, current including DST) and
    // TimeZoneId (0 unknown, 1 standard, 2 daylight); kept across Reset().
    void SetSharedTimeZone(int64_t bias_100ns, uint32_t zone_id) { tz_bias_ = bias_100ns; tz_id_ = zone_id; RefreshSharedData(); }

    // From a shim: end the run after this import with ExitRequested.
    void RequestExit(uint64_t code) { exit_requested_ = true; exit_code_ = code; }

    // From any host thread (close flow, test script): the run ends with HostStop at the next check,
    // every 4096 interpreted steps and in a GetMessage wait. Translated code that never returns to
    // the interpreter does not see it; the host's exit deadline covers that case. Cleared by Reset().
    void RequestStop() { stop_requested_.store(true, std::memory_order_relaxed); }
    bool StopRequested() const { return stop_requested_.load(std::memory_order_relaxed); }

    // Calls a guest x64 function from a shim with the Windows x64 ABI: RSP 16-byte aligned before
    // the CALL, 32 bytes of shadow space, args 0..3 in RCX/RDX/R8/R9 and the rest on the stack,
    // return address = a per-depth sentinel. Runs until that sentinel and returns RAX. RSP and RIP
    // are restored; other registers are left as the callee leaves them (volatile ones clobbered,
    // nonvolatile ones preserved by the callee). Steps count against the outer Run budget.
    // On any stop inside the callee it returns 0 and GuestCallFailed() is true: the shim must then
    // return false, and Run reports the callee's stop (reason, rip, import) instead of ShimFailed.
    uint64_t CallGuest(uint64_t fn_addr, std::initializer_list<uint64_t> args);
    bool GuestCallFailed() const;
    int GuestCallDepth() const;

    // Guest heap: 16-byte aligned blocks with a 16-byte header holding the requested size, exact
    // size-class free lists (multiples of 16) and a bump pointer over 256 MiB chunks. 0 = out of
    // memory. Fresh memory is zero; reused blocks are zeroed only when `zero` is set.
    uint64_t HeapAlloc(uint64_t size, bool zero);
    bool HeapFree(uint64_t va);                    // false for an address that is not a live block
    uint64_t HeapReAlloc(uint64_t va, uint64_t size, bool zero); // va == 0 -> HeapAlloc
    uint64_t HeapSize(uint64_t va) const;          // ~0 for an address that is not a live block
    uint64_t HeapLiveBlocks() const { return heap_live_.size(); }

    // VirtualAlloc family (Win32 semantics; the protection is recorded and reported, not
    // enforced). Values follow winnt.h (MEM_*, PAGE_*). Allocations without an address come from
    // the arena at kVirtualBase; a reservation at an explicit address outside it gets its own
    // segment when that range is free (not mapped, below the user-mode limit, outside the heap
    // window), as Windows grants any free range: code that probes for memory next to the image
    // (AoMRT_s.exe 0x147147000, step 0x1001000) gets it there.
    static constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemDecommit = 0x4000,
                              kMemRelease = 0x8000, kMemFree = 0x10000, kMemPrivate = 0x20000,
                              kMemImage = 0x1000000, kMemReset = 0x80000, kMemTopDown = 0x100000,
                              kMemWriteWatch = 0x00200000;
    static constexpr uint32_t kPageGuard = 0x100; // PAGE_GUARD (one-shot STATUS_GUARD_PAGE_VIOLATION)
    uint64_t VirtualAlloc(uint64_t addr, uint64_t size, uint32_t type, uint32_t protect); // 0 = failure
    bool VirtualFree(uint64_t addr, uint64_t size, uint32_t type);
    // MEM_WRITE_WATCH: a reservation made with the flag records the 4 KiB pages guest code writes. Zero cost
    // while no such region exists (has_write_watch_ is the only thing the write paths test).
    // IsWriteWatchRange: [addr, addr+size) lies inside one write-watch reservation.
    bool IsWriteWatchRange(uint64_t addr, uint64_t size) const;
    void ResetWriteWatch(uint64_t addr, uint64_t size); // clears dirty pages in the range
    // Sorted dirty page bases in the range, at most max_entries; reset = clear the ones returned.
    std::vector<uint64_t> GetWriteWatch(uint64_t addr, uint64_t size, size_t max_entries, bool reset);
    bool HasWriteWatch() const { return has_write_watch_; }
    bool VirtualProtect(uint64_t addr, uint64_t size, uint32_t protect, uint32_t* old_protect);
    // Fills a MEMORY_BASIC_INFORMATION (48 bytes) for addr; false when addr is outside every
    // known region (image, stack, TEB/PEB, heap, arena).
    struct MemoryInfo {
        uint64_t base = 0, allocation_base = 0, region_size = 0;
        uint32_t allocation_protect = 0, state = 0, protect = 0, type = 0;
    };
    bool VirtualQuery(uint64_t addr, MemoryInfo& info) const;

    // Guest memory.
    X64GuestMemory& Memory() { return mem_; }
    bool MapRegion(uint64_t base, uint64_t size, const std::string& name) { return mem_.Map(base, size, name); }
    bool ReadMem(uint64_t va, void* dst, size_t size) const { return mem_.Read(va, dst, size); }
    bool WriteMem(uint64_t va, const void* src, size_t size) {
        if (has_write_watch_) MarkWriteWatch(va, size);
        return mem_.Write(va, src, size);
    }
    void NoteGuestWrite(uint64_t va, size_t size) { if (has_write_watch_) MarkWriteWatch(va, size); } // before one through a host pointer
    bool ReadU32(uint64_t va, uint32_t& out) const { return mem_.Read(va, &out, 4); }
    bool WriteU32(uint64_t va, uint32_t v) { return WriteMem(va, &v, 4); }
    bool ReadU64(uint64_t va, uint64_t& out) const { return mem_.Read(va, &out, 8); }
    bool WriteU64(uint64_t va, uint64_t v) { return WriteMem(va, &v, 8); }
    // Writes a Windows 10 x64 _HEAP header (HEAP_GROWABLE, no debug flags) at `va` (mapped, >= 0x100 bytes).
    bool WriteHeapHeader(uint64_t va);
    std::string ReadCString(uint64_t va, size_t max_len = 512) const;
    bool Push64(uint64_t v);
    bool Pop64(uint64_t& out);

    // ---- Native modules (macky_recomp on a PE32+, docs/x64-aot.md) ----
    // dlopens a module built by X64Lifter and switches it on: from then on, when execution reaches one of
    // its entries the translated code runs. Call after LoadPe and before Run: the module must match this
    // ABI, the image base and the exe's code as loaded. Functions whose bytes change at run time (code a
    // protection decrypts) are checked on entry and stay interpreted.
    bool LoadNativeModule(const std::string& dylib_path, std::string& error_out);
    bool HasNativeModule() const { return native_ != nullptr; }
    struct NativeStats {
        uint64_t functions = 0, entries = 0;     // in the module
        uint64_t verified = 0, disabled = 0;     // functions checked on entry: same bytes / changed bytes
        uint64_t enters = 0;                     // the executor entered translated code
        uint64_t native_steps = 0;               // instructions counted by translated code (step hooks included)
        uint64_t step_hooks = 0;                 // single instructions run by the interpreter for translated code
        uint64_t inline_imports = 0;             // of them, imports made without the executor lock
        uint64_t call_hooks = 0;                 // calls / tail jumps translated code made through the executor
        uint64_t direct_calls = 0;               // ... that went straight into verified translated code
        uint64_t abandoned = 0;                  // ... whose frame the guest left without returning
        uint64_t interp_steps = 0;               // instructions the interpreter ran outside translated code
        uint64_t writable_enters = 0;            // entries into functions on writable image pages (hash checked each time)
        uint64_t own_writes = 0;                 // writes into a running function's bytes, left to the interpreter
        uint64_t stale_exits = 0;                // hooks after which native frames were left (their code changed)
        uint64_t writable_mismatches = 0;        // entries into writable-page functions whose bytes did not match (not disabled)
        uint64_t rehashes = 0;                   // byte checks of a running writable-page function after a hook
        uint64_t translates = 0;                 // accesses the thread's table of windows did not have (translate hook)
        uint64_t window_walks = 0;               // ... that were not on a cached single page either: region, guard and page walks
        uint64_t uncached_watch = 0;             // ... to a page of a write-watch region not written yet
        uint64_t uncached_image = 0;             // ... to a writable image page
        uint64_t window_flushes = 0;             // times every window was dropped (a memory change that restricts access)
    };
    NativeStats GetNativeStats() const;
    // MACKY_X64_NATIVE_PROFILE=1 (read at LoadNativeModule): counts step-hook and interpreted rips; prints the
    // top `n` of each with their bytes.
    void PrintNativeProfile(std::FILE* out, size_t n) const;
    // Functions of the module disabled by the entry check (their live bytes differ from the lifted ones and their
    // pages are not writable; making a page writable checks them again), as
    // [begin, end) in address order. Diagnostics: MACKY_X64_NATIVE_DISABLED in test_x64_hybrid aom.
    std::vector<std::pair<uint64_t, uint64_t>> NativeDisabledFunctions() const;
    // Code in [first, last) may have changed (NtFlushInstructionCache, or a host-side write into the image): its
    // translated functions are checked again on their next entry, and native frames under the current hook are
    // left. No-op without a native module.
    void InvalidateNativeCode(uint64_t first, uint64_t last);

    // Decrypted-code snapshot for `macky_recomp --image-snapshot` (macky/image_snapshot.hpp): the runs of the
    // image's executable sections whose live bytes differ from `file` (the exe this executor loaded), runs
    // closer than `merge_gap` bytes joined. Works with or without a native module. False if `file` is not the
    // loaded exe. The snapshot belongs on the user's Mac only (never a repo, bundle or upload).
    bool ChangedCodeSnapshot(const Pe64Image& file, ImageSnapshot& out, std::string& error, uint32_t merge_gap = 64) const;
    // How many bytes of code differ from `file` now. Any thread, while the game runs (x64_code_capture.hpp).
    uint64_t ChangedCodeBytes(const Pe64Image& file) const;

private:
    struct Trampoline {
        std::string dll;      // lower case
        std::string function; // "#<ordinal>" when by ordinal
        bool quiet = false;   // not added to the import log (SetQuietImport)
        // FindHandler's answer, valid while handlers_gen_ is unchanged (no string building per call).
        mutable const ImportHandler* handler = nullptr;
        mutable uint64_t handler_gen = 0;
        bool never_wakes = false; // cannot satisfy another thread's wait (NeverWakes in x64_concurrent.cpp)
    };
    struct Fault {
        X64StopReason reason;
        std::string message;
        X64CpuException exception{}; // code != 0: deliverable as a guest exception
        bool keep_cpu = false;       // a StopRun from a syscall: report the CPU as the handler left it
    };
    class Interp; // decoder + interpreter (x64_hybrid.cpp)
    friend class Interp;
    struct NativeModule;  // x64_native.cpp: one image's
    struct NativeModules; // ... and all of them
    friend struct NativeHooks;
    std::shared_ptr<NativeModules> native_;
    std::shared_ptr<NativeModule> OpenNativeModule(const std::string& path, std::string& error_out) const; // checks the ABI
    static uint64_t NativeModuleBase(const NativeModule& m);
    // Checks the base and the code as loaded, and takes the module.
    bool AttachNativeModule(std::shared_ptr<NativeModule> m, uint64_t image_base, uint64_t image_size,
                            const std::vector<Pe64Section>& sections, std::string& error_out);
    uint64_t interp_steps_ = 0;
    macky_x64::X64State& NativeState(X64Thread& t);
    bool NativeEntryBit(uint64_t rip) const;
    int EnterNative(X64Thread& t);        // -1: no runnable translated code at cpu.rip
    int NativeStep(uint64_t next_rip, uint64_t epoch); // the step hook; epoch: NativeCodeEpoch() when translated code called it
    int NativeCall(uint64_t target, uint64_t return_rip, uint64_t frame_rsp); // the call hook
    // After a hook: true if a native frame below may be stale (a verified function lost its verification, or
    // a function running on a writable page no longer matches its lifted bytes).
    bool NativeFramesStale(uint64_t epoch_before) const;
    uint64_t NativeCodeEpoch() const;
    void NoteStaleNativeExit();
    uint8_t* NativeTranslate(macky_x64::X64State& s, uint64_t va, uint64_t size, bool write);
    void NativeFlush(macky_x64::X64State& s);
    void NoteNativeStep(uint64_t rip);
    void NoteInterpStep(uint64_t rip);
    void NativeResume(X64Thread& t); // t.cpu -> its X64State, fresh budget; drops the windows if memory changed
    void DropThreadWindows(X64Thread& t, uint64_t epoch); // empties its tables (creates them the first time)
    // A window of translated code (and the cache behind it, x64_native.cpp) stays good across hooks and thread
    // switches until this value changes: a segment unmapped, a new guard page or write-watch region, watched pages
    // made clean again, an image page made writable, a new module.
    uint64_t WindowEpoch() const { return mem_.Epoch() + window_epoch_; }
    uint64_t window_epoch_ = 1;
    void DropWindows(); // every change of window_epoch_: no thread is in translated code when it returns
    // The same for the windows over [first, last) alone. Dropping all of them costs a busy game hundreds of lookups under the
    // executor lock per thread, each time.
    void DropWindows(uint64_t first, uint64_t last);
    void UnmapSegment(uint64_t base);
    void NativeProtectChanged(uint64_t first, uint64_t last, uint32_t protect);

    void WriteProcessParameters();
    std::u16string params_image_, params_command_line_, params_directory_;
    bool InitSystemSegments(uint64_t stack_size);
    void RefreshSharedData(); // TickCount / InterruptTime / SystemTime in KUSER_SHARED_DATA
    // MACKY_PERF_LOG=<seconds>: one [perf] line per window on stderr (steps, virtual/wall rate, share run by
    // translated code, clock policy and its catch-up / idle-wait / held time), like the x86 executor's.
    void MaybeReportPerf();
    void MaybeReportWaits();
    // Interpreter loop shared by Run and CallGuest: runs until rip == stop_rip (Returned) or
    // another stop; respects the absolute step budget step_end_ (0 = unlimited).
    void RunLoop(uint64_t stop_rip, X64RunResult& result, uint64_t stop_rsp = ~0ull);
    uint64_t NewTrampoline(const std::string& dll, const std::string& function);
    const ImportHandler* FindHandler(const Trampoline& t) const;
    // Dispatches the import whose trampoline is at cpu_.rip; false = stop (result filled in).
    bool DispatchImport(X64RunResult& result);
    // Runs the SYSCALL at syscall_rip (next_rip follows it); false = no handler, error filled in.
    bool DispatchSyscall(uint64_t syscall_rip, uint64_t next_rip, std::string& error);
    // Set by ResumeGuest (X64Thread::context_replaced): the dispatcher must not return to the caller nor store a status.
    bool ConsumeContextReplaced();
    // Thrown by ResumeGuest through native frames to the CallGuest level (or Run) the new RSP lives in.
    struct GuestResume {
        uint64_t rsp;
    };
    // The guest thread of this host thread (thread_local, checked against this executor), else the main thread.
    X64Thread& T() const;
    // Unwinds native frames of a guest thread: Exit (ExitThread on a secondary thread, to its host entry), Abort (the
    // main thread, woken because the run stopped in another thread, to Run), Kill (Reset / destruction).
    struct ThreadUnwind {
        enum Kind { Exit, Abort, Kill } kind;
        uint32_t code;
    };
    void ThreadHost(X64Thread* t);                   // body of a secondary thread's pthread
    void RunThreadBody(X64Thread& t);
    void FinishThread(X64Thread& t);
    bool Eligible(X64Thread& t, uint64_t now = 0); // token holder only: can t run now (may satisfy its wait); now: VirtualNow, if the caller has it
    X64Thread* PickNext(X64Thread& cur, bool cur_runnable);
    X64Thread* PickNextThread(X64Thread& cur, bool cur_runnable);
    void SwitchTo(X64Thread& cur, X64Thread& next);  // hands the token over, returns when cur has it again
    void WaitForToken(X64Thread& t);
    void ReportThreadStop(X64Thread& t, const X64RunResult& r, bool fatal); // a secondary thread's stop ends the run
    void QuantumYield(X64Thread& cur);
    bool HostWakeable(const X64Thread& t) const;
    std::vector<std::function<bool(uint32_t)>> host_wake_;
    int host_calls_ = 0; // threads in WaitOnHost or handed over by RunMaybeSlow
    void WatchSlowWork();
    std::atomic<X64Thread*> slow_{nullptr}; // the token holder is in RunMaybeSlow; whoever clears it owns the token
    std::atomic<uint64_t> slow_since_{0};
    std::atomic<bool> slow_quit_{false};
    std::thread slow_watch_;
    uint64_t critical_quanta_ = 0; // turns in a row that THREAD_PRIORITY_TIME_CRITICAL threads took from the others
    size_t interrupted_ = 0;       // the thread whose turn they took: round robin goes on after it
    bool boost_turn_ = false;      // the last turn went to a boosted thread (BoostCurrentThread): the next one is round robin's
    size_t boost_interrupted_ = 0; // where round robin was before it
    void StopThreads();                              // Kill every secondary thread and join it
    // MACKY_X64_TOKEN_TRACE=<us>: a [token] line for every stretch at least that long in which the token holder reached no
    // scheduling point (nobody else could run), with its longest import. Same clock as the [audio] underrun lines.
    void TokenPoint(X64Thread& t);
    uint64_t token_trace_ns_ = 0, token_point_ns_ = 0, token_point_steps_ = 0, token_import_ns_ = 0, token_point_cpu_ = 0;
    long token_point_pageins_ = 0;
    void MarkTokenPoint();
    size_t token_import_ = ~size_t{0}; // in trampolines_
    uint64_t token_import_ret_ = 0;
    bool Scheduling(const X64Thread& t) const;       // more than one thread and t may hand the token over
    void UpdateQuantum();
    void PublishProgress(const X64Thread& t, uint64_t rip) {
        last_rip_.store(rip, std::memory_order_relaxed);
        last_tid_.store(last_tid_cache_ = ThreadIdOf(t), std::memory_order_relaxed);
    }
    static uint32_t ThreadIdOf(const X64Thread& t);
    void BumpStep(X64Thread& t); // one more executed step, of thread t
    X64ThreadMode thread_mode_ = X64ThreadMode::Serial;
    // ---- MACKY_THREADS=concurrent (x64_concurrent.cpp, docs/hilos-invitados-estudio.md section 12) ----
    // The executor lock: held by whoever runs anything but translated code (interpreter, shims, scheduler), and by the host
    // while no Run is in progress. X64Thread::in_native is only set with it held, so the holder that waits for every other
    // thread to clear it (StopNative) is alone with the guest's memory.
    bool concurrent_ = false;
    struct LockWaiter;
    std::atomic<uint32_t> exec_lock_{0};
    std::atomic<bool> exec_queue_{false};
    LockWaiter *exec_first_ = nullptr, *exec_last_ = nullptr;
    std::atomic<uint32_t> exec_waiters_{0}; // awake or asleep
    static X64Thread* CurrentHostThread(); // the guest thread this host thread runs; null outside its thread body
    std::atomic<uint32_t> exec_critical_{0}; // those of them that are time-critical
    X64Thread* kill_turn_ = nullptr;     // StopThreads: the one thread that may unwind now
    uint64_t run_serial_ = 0;            // Run calls so far: a thread that stopped a run goes on in the next one
    uint64_t real_anchor_ns_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t last_refresh_ns_ = 0;
    LockStats lock_stats_;
    WakeStats wake_stats_;
    uint64_t held_since_ns_ = 0; // WakeTrace(): when its holder took the lock
    void LockExec();
    bool TryLockExec();
    void QueueLock();
    void QueueUnlock();
    void UnlockExec();
    void AcquireExec(X64Thread& t);      // takes the lock once t may run (not suspended, run in progress, its turn to die)
    void CheckUnwind(X64Thread& t);      // lock held: throws Kill or Abort when t must unwind
    void Reacquire(X64Thread& t) { AcquireExec(t); CheckUnwind(t); }
    void Unpark(X64Thread& t);
    void ParkOn(X64Thread& t, uint32_t seen, uint64_t max_ns);
    void StopNative(X64Thread* only = nullptr); // lock held: they leave translated code and stay out until it is released
    void EnterGuestCode(X64Thread& t);   // lock held -> released, t in translated code
    void LeaveGuestCode(X64Thread& t);   // t.cpu complete -> safe point, lock held
    bool LockInHook(X64Thread& t);       // from translated code without leaving it; false: t must leave it first
    void WakeReady(X64Thread& cur);      // evaluates the waits something may have satisfied (not those with a key)
    // Threads that wait with a key, by its hash. A waiter counts itself before its last look at the lock, and who frees a lock looks
    // here after freeing it, both sequentially consistent: one of the two sees the other.
    static constexpr size_t kKeySlots = 256;
    static size_t KeySlot(uint64_t key) { return (key >> 3 ^ key >> 11 ^ key >> 19) & (kKeySlots - 1); }
    std::atomic<uint32_t> key_waiters_[kKeySlots] = {};
    // Trampoline index -> its inline implementation; a table of its own because translated code reads it without the lock.
    static constexpr size_t kInlineSlots = 16384;
    std::unique_ptr<std::atomic<const InlineImport*>[]> inline_table_;
    std::deque<InlineImport> inline_fns_; // never shrinks: a thread may be inside one that was replaced
    mutable bool inline_table_used_ = false; // something in it (exec_lock_)
    void DropInlineTable();
    std::unordered_map<std::string, const InlineImport*> inline_by_name_;
    bool RunInlineImport(X64Thread& t, uint64_t target, uint64_t return_rip, uint64_t frame_rsp, uint64_t epoch, int& code);
    friend struct X64InlineCall;
    bool OnlyWaitersLeft();
    bool Deadlocked(X64Thread& t);       // the same once every wait has been looked at again, t's own too: it may end it
    bool host_event_ = false;        // HostEvent: whoever leaves its wait next looks at the others too
    std::map<const void*, size_t> host_events_pending_;
    void NoteImportHold(const Trampoline& t, uint64_t ns); // MACKY_X64_LOCK_TRACE=<s>: imports by calls and by time
    std::map<const Trampoline*, std::pair<uint64_t, uint64_t>> import_holds_;
    void ReportDeadlock(X64Thread& t);
    void ConcurrentTick(X64Thread& t);   // shared data, perf line, every kTickNs
    void GiveWay(X64Thread& t);          // a long stretch in the interpreter: lets a waiting thread have the lock
    WaitResult BlockConcurrent(X64Thread& t, const std::function<bool()>& ready, bool infinite, uint64_t micros, const std::string& what, uint64_t key);
    std::vector<std::unique_ptr<X64Thread>> threads_; // [0] = main
    X64Thread* main_ = nullptr;                       // threads_[0]: readable while another thread is being added
    std::mutex sched_mu_;
    X64Thread* running_ = nullptr;                    // token holder (sched_mu_)
    bool shutdown_ = false;                           // sched_mu_
    bool in_run_ = false;                             // the main thread is inside Run (it may hand the token over)
    bool run_stop_pending_ = false;                   // a secondary thread stopped the run (token holder only)
    X64RunResult run_stop_{};
    uint64_t quantum_end_ = ~0ull;                    // next QuantumYield, global steps
    std::function<void(X64Thread&)> thread_exit_hook_;
    std::atomic<bool> stop_requested_{false}; // RequestStop (host thread)
    std::atomic<uint64_t> last_rip_{0};
    std::atomic<uint32_t> last_tid_{0};
    std::atomic<uint32_t> live_threads_{1};
    uint32_t last_tid_cache_ = 0;
    uint64_t default_stack_reserve_ = 0x100000;
    std::vector<uint8_t> tls_template_;               // static TLS template bytes (+ zero fill)
    uint64_t tls_index_va_ = 0;
    bool InitThreadTeb(X64Thread& t, uint64_t teb, uint64_t stack_low, uint64_t stack_top);
    std::string DescribeUndecodable(uint64_t rip) const; // "unsupported instruction at ..." with the bytes
    void ResetExceptions(); // x64_exceptions.cpp: VEH lists and the rest of the per-process state
    std::shared_ptr<X64ExceptionState> exc_;
    std::set<uint64_t> guard_pages_;
    void UpdateGuardPages(uint64_t first, uint64_t last, uint32_t protect);
    std::vector<bool> quiet_syscalls_;
    std::set<std::string> quiet_imports_; // ImportKey of SetQuietImport calls (applied to new trampolines too)
    std::unordered_map<uint32_t, SyscallHandler> syscalls_;
    std::vector<uint64_t> rip_history_;
    size_t rip_history_pos_ = 0;

    X64GuestMemory mem_;
    std::string error_;
    uint64_t image_base_ = 0;
    uint64_t entry_point_ = 0;
    uint64_t stack_top_ = 0;
    std::deque<Trampoline> trampolines_; // stable elements: a shim runs with a reference to its own while others are added
    std::unordered_map<std::string, uint64_t> trampoline_by_key_; // "dll!func" -> VA
    std::unordered_map<std::string, ImportHandler> handlers_;     // "func" or "dll!func"
    size_t pe_import_first_ = 0, pe_import_end_ = 0; // trampolines_ range bound by LoadPe
    std::vector<std::pair<uint64_t, uint64_t>> pe_iat_slots_; // (IAT slot VA, trampoline VA) of every PE import
    std::unordered_map<std::string, uint64_t> data_import_patches_; // data-import symbol -> VA (forwarded to guest DLLs)
    struct GuestDll {
        std::string name; // lowercase filename, e.g. "playfabcore.win32.dll"
        std::string host_path;
        uint64_t base = 0;
        uint64_t size = 0;
        uint64_t entry_point = 0;
        bool initialized = false;
        std::vector<Pe64Section> sections;
        std::unordered_map<std::string, uint64_t> exports_by_name;
        std::unordered_map<uint32_t, uint64_t> exports_by_ordinal;
    };
    std::string guest_dll_dir_;
    std::optional<std::string> guest_dll_module_dir_; // unset: the environment
    std::vector<GuestDll> guest_dlls_;
    bool loading_private_dll_ = false;
    // Static TLS of the guest DLLs: `index` (never 0, the main image's) selects the slot of
    // TEB.ThreadLocalStoragePointer; every thread, present or future, has its own copy of `bytes`.
    struct GuestDllTls { uint32_t index = 0; std::vector<uint8_t> bytes; };
    static constexpr uint32_t kMaxStaticTls = 64;
    std::vector<GuestDllTls> guest_dll_tls_;
    bool SetUpGuestDllTls(const Pe64Tls& tls, int64_t delta);
    bool AddThreadTlsBlock(uint64_t teb, const GuestDllTls& tls);
    uint64_t next_guest_dll_base_ = 0x180000000ull;
    uint64_t ResolveGuestDllExport(const std::string& dll, const std::string& function);
    void TraceGuestDllCall(const std::string& function, uint64_t export_va); // MACKY_X64_DLL_TRACE
    bool imports_reported_ = false;
    uint64_t handlers_gen_ = 1;                                   // bumped by RegisterImport (Trampoline::handler cache)
    std::vector<X64ImportCall> import_log_;
    bool import_logging_ = true;
    uint64_t imports_dispatched_ = 0;
    std::atomic<uint64_t> steps_{0}; // every thread's (written only by the token holder: plain load + store)
    bool exit_requested_ = false;
    uint64_t exit_code_ = 0;
    uint64_t step_end_ = 0;
    uint64_t clock_bump_ = 0;                 // clock offset: waits, +1 us per deterministic read, wall sync
    uint64_t last_clock_us_ = 0;              // highest value read or published: the clock never goes below it
    ClockPolicy clock_policy_ = clock_sync::PolicyFromEnv(ClockPolicy::kDeterministic);
    int64_t wall_anchor_us_ = clock_sync::HostMicros(); // host us at virtual time 0 (moves when a cap forgives)
    int64_t last_query_host_us_ = 0;          // host us of the last VirtualMicros() under kWallSync
    ClockSyncStats clock_sync_stats_;
    uint64_t steps_per_us_ = 100;             // guest steps per virtual microsecond (100 = 100 MHz default)
    bool WallSync() const { return clock_policy_ == ClockPolicy::kWallSync; }
    uint64_t RawMicros() const { return StepsExecuted() / steps_per_us_ + clock_bump_; }
    int64_t WallVirtualMicros() const { return clock_sync::HostMicros() - wall_anchor_us_; }
    void SyncToWall();                                                        // kWallSync rules (1) and (3)
    void HoldLeadToWall(int64_t wall);                                        // kWallSync rule (3)
    uint64_t PaceIdleToWall(uint64_t now, uint64_t target, bool all_asleep); // kWallSync rule (2)
    uint64_t filetime_origin_ = HostFileTimeNow();
    int64_t tz_bias_ = 0;
    uint32_t tz_id_ = 0;
    uint64_t last_refresh_step_ = 0;

    // Heap state.
    uint64_t heap_next_ = kHeapBase;   // bump pointer
    uint64_t heap_mapped_end_ = kHeapBase;
    std::unordered_map<uint64_t, uint64_t> heap_live_;          // block VA -> requested size
    std::unordered_map<uint64_t, std::vector<uint64_t>> heap_free_; // rounded size -> blocks
    std::unordered_map<uint64_t, uint64_t> heap_class_;         // block VA -> rounded capacity

    // VirtualAlloc state: reservations keyed by base; each page carries state + protection.
    struct VRegion {
        uint64_t size = 0;
        uint32_t allocation_protect = 0;
        std::vector<uint32_t> page_state;   // kMemCommit or kMemReserve per page
        std::vector<uint32_t> page_protect;
        bool write_watch = false;           // MEM_WRITE_WATCH reservation
    };
    std::map<uint64_t, VRegion> vregions_;
    bool has_write_watch_ = false;          // any live write-watch region (the writers' fast path)
    uint64_t ww_low_ = ~0ull, ww_high_ = 0; // span of the live write-watch regions (a write outside needs no lookup)
    std::set<uint64_t> ww_dirty_;           // dirty 4 KiB page bases of write-watch regions
    void MarkWriteWatch(uint64_t va, size_t size); // records the pages of a guest write inside a watched region
    bool varena_mapped_ = false;
    std::vector<Pe64Section> image_sections_;
    struct LoaderModule {
        std::string name;                 // lower case
        uint64_t base = 0;
        uint64_t entry = 0;               // LDR_DATA_TABLE_ENTRY VA
        std::vector<std::string> exports; // sorted, unique
        bool is_guest_dll = false;
        uint32_t guest_size = 0;
        uint64_t guest_entry = 0;
        std::string full_path;
    };
    std::vector<LoaderModule> loader_modules_;
    bool loader_dirty_ = false;
    std::string main_module_path_ = "C:\\main.exe";
    bool InitLoader();
    void WriteLoaderModule(LoaderModule& m);
    void LinkLoaderEntries();
    void FlushLoader(); // rebuilds export directories after AddLoaderExport
    void RegisterGuestDllInLdr(const std::string& dll, uint64_t base, uint32_t size, uint64_t entry);
    uint64_t tls_block_ = 0;
    std::vector<uint64_t> tls_callbacks_;
    uint64_t image_size_ = 0;
};

/**
 * One guest thread: what Windows keeps per thread and the executor used to keep once (CPU, CallGuest nesting, the
 * import / syscall in flight), plus its TEB, stack, TLS and scheduling state. Owned by the executor; finished threads
 * stay until Reset (their handles may still be waited on).
 */
// A counter one thread writes and any thread may read.
struct X64RelaxedCount {
    std::atomic<uint64_t> v{0};
    void operator+=(uint64_t n) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    void operator++() { *this += 1; }
    operator uint64_t() const { return v.load(std::memory_order_relaxed); }
};

struct X64Thread {
    X64HybridExecutor* owner = nullptr;
    uint32_t id = 0;
    size_t index = 0;                 // creation order (0 = main): round robin
    uint64_t start = 0, param = 0;
    uint64_t teb = 0;
    uint64_t stack_alloc = 0;         // VirtualAlloc base of the stack (guard page at the bottom), 0 for the main thread
    uint64_t stack_top = 0, stack_limit = 0;
    uint64_t tls_block = 0;           // static TLS copy (TEB.ThreadLocalStoragePointer[0])
    bool skip_attach = false;
    X64CpuState cpu{};
    uint64_t steps = 0;               // steps this thread ran (accounted at every token handoff)
    uint64_t steps_in = 0;            // global steps when it last got the token
    uint64_t token_wait_ns = 0;       // host time spent runnable without the token (approximate: from the wake-up to the token)
    uint64_t runnable_since_ns = 0;   // host time when it last became runnable without the token

    // CallGuest nesting.
    int call_depth = 0;
    uint64_t guest_call_rsp[X64HybridExecutor::kMaxGuestCallDepth]{};  // RSP at the calling shim's entry
    uint64_t guest_call_slot[X64HybridExecutor::kMaxGuestCallDepth]{}; // address of the pushed sentinel
    bool guest_call_failed = false;
    X64RunResult guest_call_result{};
    // The import / syscall in flight.
    bool context_replaced = false;
    bool pending_stop = false;        // StopRun
    X64StopReason pending_reason = X64StopReason::None;
    std::string pending_error;
    uint32_t pending_code = 0;
    uint64_t pending_address = 0;
    std::string syscall_stop;
    uint64_t prev_rip = 0;            // start of the last instruction executed

    // Scheduling (token holder only, except `cv` / `host`).
    enum class State { Created, Runnable, Blocked, Finished, Halted } state = State::Created;
    uint32_t suspend_count = 0;
    int priority = 0;                 // SetThreadPriority; only TIME_CRITICAL changes the schedule
    bool host_call = false;           // in WaitOnHost, or handed over by RunMaybeSlow
    std::atomic<bool> slow_done{false}; // RunMaybeSlow: the work of a thread that lost the token has ended
    std::string slow_what;
    uint64_t woken_steps = 0;         // StepsExecuted() when its last wait ended
    uint64_t last_yield = 0;          // its own step count at its last YieldCurrentThread
    uint64_t boost_end = 0;           // BoostCurrentThread: the value of its own step count where the boost ends
    uint32_t exit_code = 0x103;       // STILL_ACTIVE until it ends
    std::function<bool()> wait_ready; // Blocked: the condition (consumes it when true)
    bool wait_infinite = true;
    uint64_t wait_deadline = 0;       // VirtualNow() units
    X64HybridExecutor::WaitResult wait_result = X64HybridExecutor::WaitResult::Ready;
    std::string wait_what;
    std::condition_variable cv;
    std::thread host;
    std::unique_ptr<macky_x64::X64State> native; // translated code's state on this thread (x64_native.cpp)
    pthread_t native_host = nullptr;             // the host thread its host_stack_guard belongs to
    // Functions its native frames run that were entered while their pages were writable: their bytes are compared again
    // after every hook. Per thread: one parked in such a function costs the others nothing, and each checks its own
    // when it resumes.
    std::vector<const macky_x64::X64ModuleFunction*> native_running;
    uint64_t native_window_epoch = 0;            // WindowEpoch() its windows were taken under
    bool windows_cut = false;                    // DropWindows(first, last) took one: code that holds windows must leave
    // A C++ exception thrown under a hook of this thread, until EnterNative rethrows it (x64_native.cpp).
    std::exception_ptr native_pending;
    X64RunResult native_stop{};      // a stop inside a hook, reported by the RunLoop that entered native code
    bool nested_abandoned = false;   // RunLoop with stop_rsp: the guest left that frame without returning
    struct NativeCounters {          // its share of X64HybridExecutor::NativeStats
        X64RelaxedCount enters, native_steps, step_hooks, call_hooks, direct_calls, abandoned, writable_enters, own_writes, stale_exits,
            writable_mismatches, rehashes, translates, window_walks, uncached_watch, uncached_image, window_flushes, inline_imports;
    } counts;

    // Concurrent mode (X64HybridExecutor::exec_lock_).
    std::atomic<bool> in_native{false}; // running translated code or a lock-free hook: touches guest memory without the lock
    std::atomic<bool> poke{false};      // the lock holder waits for it to leave translated code
    std::atomic<uint32_t> park{0};      // what it sleeps on; bumped by Unpark
    uint64_t wait_key = 0;              // BlockCurrentThread's key
    bool host_wait = false;             // blocked on something the host ends: it polls
    uint64_t held_run = 0;              // it stopped the run with this serial: waits for the next one
    uint64_t native_since_ns = 0;
    std::unique_ptr<macky_x64::X64Window[]> windows; // X64State::win, and the cached single pages after it
};

inline void X64HybridExecutor::BumpStep(X64Thread& t) {
    steps_.store(steps_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (concurrent_) ++t.steps; // serial: accounted at every token handoff
}

} // namespace macky
