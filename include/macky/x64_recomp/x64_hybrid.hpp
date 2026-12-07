#pragma once

#include "macky/x64_recomp/pe64_loader.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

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
};
const char* X64StopReasonName(X64StopReason reason);

// The host's cache line in bytes (sysctl hw.cachelinesize: 128 on Apple Silicon; 64 if unknown). CPUID leaf 1
// reports it as the CLFLUSH line size, so it matches what GetLogicalProcessorInformation says.
uint32_t X64HostCacheLineSize();

struct X64ImportCall {
    std::string dll;
    std::string function;    // "#<ordinal>" for imports by ordinal
    uint64_t caller_rip = 0; // the CALL/JMP that entered the trampoline
    uint64_t return_address = 0;
    uint64_t step = 0;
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
    bool Unmap(uint64_t base); // the segment that starts exactly at base
    void Clear();
    bool Read(uint64_t va, void* dst, size_t size) const;
    bool Write(uint64_t va, const void* src, size_t size);
    bool IsMapped(uint64_t va, size_t size) const;
    // Host pointer when [va, va + size) lies in one segment, nullptr otherwise.
    uint8_t* Translate(uint64_t va, size_t size = 1);
    const uint8_t* Translate(uint64_t va, size_t size = 1) const;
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

class X64HybridExecutor {
public:
    using ImportHandler = std::function<bool(X64CpuState& cpu, X64HybridExecutor& exec)>;

    // Fixed layout of the non-image segments (user-mode addresses a PE32+ never asks for).
    static constexpr uint64_t kStackLimit = 0x00000000'7F000000ull;   // lowest stack byte
    static constexpr uint64_t kTebVa = 0x00000000'7FFD0000ull;
    static constexpr uint64_t kPebVa = 0x00000000'7FFDF000ull;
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
    // Guest heap (HeapAlloc / malloc) and VirtualAlloc arena: dedicated 64-bit segments above the
    // 4 GiB line and away from the image, so a pointer truncated to 32 bits faults instead of aliasing.
    static constexpr uint64_t kHeapBase = 0x00000002'00000000ull;
    static constexpr uint64_t kHeapChunk = 0x10000000ull;            // 256 MiB per mapped chunk
    static constexpr uint64_t kHeapMaxSize = 0x00000001'00000000ull; // 4 GiB of heap VA
    static constexpr uint64_t kVirtualBase = 0x00000004'00000000ull;
    static constexpr uint64_t kVirtualSize = 0x00000001'00000000ull; // 4 GiB of VirtualAlloc VA
    // Synthetic loader images for system / imported DLLs (PEB->Ldr + export directories whose
    // functions are import trampolines): one 1 MiB slot each; the last MiB holds PEB_LDR_DATA
    // and the LDR_DATA_TABLE_ENTRY records. Placed so every trampoline is < 4 GiB above a base.
    static constexpr uint64_t kModuleBase = 0x00007FFD'F0000000ull;
    static constexpr uint64_t kModuleSlot = 0x00100000ull;
    static constexpr uint64_t kModuleRegionSize = 0x04000000ull; // 63 modules + loader data
    static constexpr uint64_t kAllocationGranularity = 0x10000;
    static constexpr uint64_t kPageSize = 0x1000;
    static constexpr uint32_t kGuestProcessId = 0x1000;
    static constexpr uint32_t kGuestThreadId = 0x1004;

    X64HybridExecutor() = default;
    X64HybridExecutor(const X64HybridExecutor&) = delete;
    X64HybridExecutor& operator=(const X64HybridExecutor&) = delete;

    // Clears everything and maps stack, TEB/PEB and the trampoline region (no image).
    bool Reset(uint64_t stack_size = 0x00100000ull);
    // Reset, then map the image at its ImageBase (headers + sections, .bss zeroed) and point each
    // regular IAT slot at its own trampoline. Delay-load slots keep their in-image helper thunks.
    // The Pe64Image must outlive the executor only for EntryPointVa(); the bytes are copied.
    bool LoadPe(const Pe64Image& pe, uint64_t stack_size = 0x00100000ull);
    const std::string& Error() const { return error_; }
    uint64_t ImageBase() const { return image_base_; }
    uint64_t EntryPoint() const { return entry_point_; }

    // "Func" matches that function in any DLL; "dll.dll!Func" only in that DLL (case-insensitive
    // DLL name). Ordinals: "dll.dll!#12". Handlers read arguments with Arg() and set cpu.gpr[RAX].
    void RegisterImport(const std::string& name, ImportHandler handler);
    // New trampoline for (dll, function) outside any PE (synthetic tests, GetProcAddress results).
    uint64_t AddImportTrampoline(const std::string& dll, const std::string& function);
    // True when the loaded image imports anything from `dll` (case-insensitive): the DLL counts as
    // loaded for GetModuleHandle.
    bool HasImportDll(const std::string& dll) const;
    // Loader view (PEB->Ldr, InLoadOrder: main image, ntdll, kernel32, kernelbase, ucrtbase, then
    // every non-api-set DLL the image imports). Each synthetic module has PE headers and an
    // export directory listing the functions known for it (its imports by the image plus
    // AddLoaderExport names); exported RVAs land on import trampolines.
    uint64_t LoaderModuleBase(const std::string& dll) const; // 0 if not loaded
    std::string LoaderModuleName(uint64_t base) const;       // "" if base is not a module
    uint64_t AddLoaderModule(const std::string& dll);        // loads (or finds) a module
    void AddLoaderExport(const std::string& dll, const std::string& function);
    void SetMainModulePath(const std::string& windows_path); // FullDllName/BaseDllName of the image
    // Trampoline VA bound to (dll, function), 0 if there is none.
    uint64_t TrampolineFor(const std::string& dll, const std::string& function) const;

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
    void StopSyscall(const std::string& why) { syscall_stop_ = why; }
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

    X64CpuState& Cpu() { return cpu_; }
    const X64CpuState& Cpu() const { return cpu_; }
    const std::vector<X64ImportCall>& ImportLog() const { return import_log_; }
    uint64_t StepsExecuted() const { return steps_; }
    // Diagnostics: keep the start address of the last n instructions executed (0 = off, the
    // default). RipHistory() returns them oldest first.
    void EnableRipHistory(size_t n) { rip_history_.assign(n, 0); rip_history_pos_ = 0; }
    std::vector<uint64_t> RipHistory() const;

    // Windows x64 argument i (0-based) of the import being dispatched: 0..3 come from
    // RCX/RDX/R8/R9, 4+ from [rsp + 8 + 32 + 8 * (i - 4)] (return address, then shadow space).
    uint64_t Arg(int index) const;
    // Virtual clock shared by the time shims and KUSER_SHARED_DATA: 100 executed steps per
    // microsecond, strictly increasing across reads (deterministic runs).
    uint64_t VirtualMicros();
    // A guest wait that times out (NtWaitFor*, NtDelayExecution): the guest's clock moves on by the
    // time it would have slept, as no other thread can run meanwhile. Keeps VirtualMicros monotonic.
    void AdvanceVirtualClock(uint64_t micros) { clock_bump_ += micros; RefreshSharedData(); }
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

    // Calls a guest x64 function from a shim with the Windows x64 ABI: RSP 16-byte aligned before
    // the CALL, 32 bytes of shadow space, args 0..3 in RCX/RDX/R8/R9 and the rest on the stack,
    // return address = a per-depth sentinel. Runs until that sentinel and returns RAX. RSP and RIP
    // are restored; other registers are left as the callee leaves them (volatile ones clobbered,
    // nonvolatile ones preserved by the callee). Steps count against the outer Run budget.
    // On any stop inside the callee it returns 0 and GuestCallFailed() is true: the shim must then
    // return false, and Run reports the callee's stop (reason, rip, import) instead of ShimFailed.
    uint64_t CallGuest(uint64_t fn_addr, std::initializer_list<uint64_t> args);
    bool GuestCallFailed() const { return guest_call_failed_; }
    int GuestCallDepth() const { return call_depth_; }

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
                              kMemImage = 0x1000000, kMemReset = 0x80000, kMemTopDown = 0x100000;
    static constexpr uint32_t kPageGuard = 0x100; // PAGE_GUARD (one-shot STATUS_GUARD_PAGE_VIOLATION)
    uint64_t VirtualAlloc(uint64_t addr, uint64_t size, uint32_t type, uint32_t protect); // 0 = failure
    bool VirtualFree(uint64_t addr, uint64_t size, uint32_t type);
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
    bool WriteMem(uint64_t va, const void* src, size_t size) { return mem_.Write(va, src, size); }
    bool ReadU32(uint64_t va, uint32_t& out) const { return mem_.Read(va, &out, 4); }
    bool WriteU32(uint64_t va, uint32_t v) { return mem_.Write(va, &v, 4); }
    bool ReadU64(uint64_t va, uint64_t& out) const { return mem_.Read(va, &out, 8); }
    bool WriteU64(uint64_t va, uint64_t v) { return mem_.Write(va, &v, 8); }
    std::string ReadCString(uint64_t va, size_t max_len = 512) const;
    bool Push64(uint64_t v);
    bool Pop64(uint64_t& out);

private:
    struct Trampoline {
        std::string dll;      // lower case
        std::string function; // "#<ordinal>" when by ordinal
        bool quiet = false;   // not added to the import log (SetQuietImport)
        // FindHandler's answer, valid while handlers_gen_ is unchanged (no string building per call).
        mutable const ImportHandler* handler = nullptr;
        mutable uint64_t handler_gen = 0;
    };
    struct Fault {
        X64StopReason reason;
        std::string message;
        X64CpuException exception{}; // code != 0: deliverable as a guest exception
        bool keep_cpu = false;       // a StopRun from a syscall: report the CPU as the handler left it
    };
    class Interp; // decoder + interpreter (x64_hybrid.cpp)
    friend class Interp;

    bool InitSystemSegments(uint64_t stack_size);
    void RefreshSharedData(); // TickCount / InterruptTime / SystemTime in KUSER_SHARED_DATA
    // Interpreter loop shared by Run and CallGuest: runs until rip == stop_rip (Returned) or
    // another stop; respects the absolute step budget step_end_ (0 = unlimited).
    void RunLoop(uint64_t stop_rip, X64RunResult& result);
    uint64_t NewTrampoline(const std::string& dll, const std::string& function);
    const ImportHandler* FindHandler(const Trampoline& t) const;
    // Dispatches the import whose trampoline is at cpu_.rip; false = stop (result filled in).
    bool DispatchImport(X64RunResult& result);
    // Runs the SYSCALL at syscall_rip (next_rip follows it); false = no handler, error filled in.
    bool DispatchSyscall(uint64_t syscall_rip, uint64_t next_rip, std::string& error);
    // Set by ResumeGuest: the dispatcher must not return to the caller nor store a status.
    bool context_replaced_ = false;
    bool ConsumeContextReplaced() { const bool r = context_replaced_; context_replaced_ = false; return r; }
    // Thrown by ResumeGuest through native frames to the CallGuest level (or Run) the new RSP lives in.
    struct GuestResume {
        uint64_t rsp;
    };
    // StopRun state, consumed by DispatchImport / the SYSCALL path.
    bool pending_stop_ = false;
    X64StopReason pending_reason_ = X64StopReason::None;
    std::string pending_error_;
    uint32_t pending_code_ = 0;
    uint64_t pending_address_ = 0;
    std::string DescribeUndecodable(uint64_t rip) const; // "unsupported instruction at ..." with the bytes
    void ResetExceptions(); // x64_exceptions.cpp: VEH lists and the rest of the per-process state
    std::shared_ptr<X64ExceptionState> exc_;
    std::set<uint64_t> guard_pages_;
    void UpdateGuardPages(uint64_t first, uint64_t last, uint32_t protect);
    std::vector<bool> quiet_syscalls_;
    std::set<std::string> quiet_imports_; // ImportKey of SetQuietImport calls (applied to new trampolines too)
    uint64_t guest_call_rsp_[kMaxGuestCallDepth]{};  // CallGuest: RSP at the calling shim's entry
    uint64_t guest_call_slot_[kMaxGuestCallDepth]{}; // CallGuest: address of the pushed sentinel
    std::unordered_map<uint32_t, SyscallHandler> syscalls_;
    std::string syscall_stop_;
    std::vector<uint64_t> rip_history_;
    size_t rip_history_pos_ = 0;

    X64GuestMemory mem_;
    X64CpuState cpu_{};
    std::string error_;
    uint64_t image_base_ = 0;
    uint64_t entry_point_ = 0;
    uint64_t stack_top_ = 0;
    std::vector<Trampoline> trampolines_;
    std::unordered_map<std::string, uint64_t> trampoline_by_key_; // "dll!func" -> VA
    std::unordered_map<std::string, ImportHandler> handlers_;     // "func" or "dll!func"
    uint64_t handlers_gen_ = 1;                                   // bumped by RegisterImport (Trampoline::handler cache)
    std::vector<X64ImportCall> import_log_;
    uint64_t steps_ = 0;
    uint64_t prev_rip_ = 0; // start of the last instruction executed
    bool exit_requested_ = false;
    uint64_t exit_code_ = 0;
    uint64_t step_end_ = 0;
    uint64_t clock_bump_ = 0;
    uint64_t filetime_origin_ = HostFileTimeNow();
    int64_t tz_bias_ = 0;
    uint32_t tz_id_ = 0;
    uint64_t last_refresh_step_ = 0;
    int call_depth_ = 0;
    bool guest_call_failed_ = false;
    X64RunResult guest_call_result_{};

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
    };
    std::map<uint64_t, VRegion> vregions_;
    bool varena_mapped_ = false;
    std::vector<Pe64Section> image_sections_;
    struct LoaderModule {
        std::string name;                 // lower case
        uint64_t base = 0;
        uint64_t entry = 0;               // LDR_DATA_TABLE_ENTRY VA
        std::vector<std::string> exports; // sorted, unique
    };
    std::vector<LoaderModule> loader_modules_;
    bool loader_dirty_ = false;
    std::string main_module_path_ = "C:\\main.exe";
    bool InitLoader();
    void WriteLoaderModule(LoaderModule& m);
    void LinkLoaderEntries();
    void FlushLoader(); // rebuilds export directories after AddLoaderExport
    uint64_t tls_block_ = 0;
    std::vector<uint64_t> tls_callbacks_;
    uint64_t image_size_ = 0;
};

} // namespace macky
