#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace macky {

// NTSTATUS codes of the exceptions the executor raises or the dispatcher reports.
constexpr uint32_t kX64StatusGuardPageViolation = 0x80000001;
constexpr uint32_t kX64StatusBreakpoint = 0x80000003;
constexpr uint32_t kX64StatusSingleStep = 0x80000004;
constexpr uint32_t kX64StatusLongjump = 0x80000026;
constexpr uint32_t kX64StatusUnwindConsolidate = 0x80000029;
constexpr uint32_t kX64StatusAccessViolation = 0xC0000005;
constexpr uint32_t kX64StatusIllegalInstruction = 0xC000001D;
constexpr uint32_t kX64StatusNoncontinuableException = 0xC0000025;
constexpr uint32_t kX64StatusInvalidDisposition = 0xC0000026;
constexpr uint32_t kX64StatusUnwind = 0xC0000027;
constexpr uint32_t kX64StatusBadStack = 0xC0000028;
constexpr uint32_t kX64StatusIntegerDivideByZero = 0xC0000094;
constexpr uint32_t kX64StatusIntegerOverflow = 0xC0000095;
constexpr uint32_t kX64StatusPrivilegedInstruction = 0xC0000096;

/**
 * Decides what bytes the interpreter could not decode are (the rule behind UnsupportedInstruction vs
 * a guest exception), from the bytes alone:
 *  - kX64StatusIllegalInstruction (#UD) for encodings no CPU we report accepts: one-byte opcodes that do
 *    not exist in 64-bit mode (06 07 0E 16 17 1E 1F 27 2F 37 3F 60 61 82 9A CE D4 D5 D6 EA; D5 is APX's
 *    REX2 only on APX parts, which CPUID does not report), EVEX (62: no AVX-512 in CPUID), VEX after
 *    66/F2/F3/F0/REX, UD0/UD1/UD2 (0F FF / 0F B9 / 0F 0B), the reserved two-byte opcodes (0F 04 0A 0C 0E
 *    0F 24-27 36 39 3B-3F 7A 7B A6 A7), LEA with a register operand, FE /2-7, FF /7, C6/C7 /1-7 (RTM is
 *    not reported), 8F /1-7 (XOP is AMD-only), 0F 00 /6-7, MONITOR/MWAIT and VMX calls at CPL 3.
 *  - kX64StatusPrivilegedInstruction (#GP that Windows reports as STATUS_PRIVILEGED_INSTRUCTION): IN/OUT/
 *    INS/OUTS (E4-E7 EC-EF 6C-6F, with REP too), HLT, CLI, STI, CLTS, INVD, WBINVD, MOV to/from CR/DR,
 *    RDMSR/WRMSR, RDPMC, SYSRET/SYSEXIT, SWAPGS, LGDT/LIDT/LMSW/INVLPG, LLDT/LTR.
 *  - 0 for anything else: valid x64 the interpreter does not implement yet. That stays an executor stop
 *    (UnsupportedInstruction), never a guest exception, so a gap in the executor is never mistaken for
 *    a fault the game expects.
 */
uint32_t X64ClassifyUndecodable(const uint8_t* bytes, size_t n);

// Guest layout (Windows x64; checked against Wine's ntdll KiUserExceptionDispatcher, see x64_exceptions.cpp).
namespace x64exc {
constexpr uint32_t kContextSize = 0x4D0;        // CONTEXT (16-byte aligned)
constexpr uint32_t kContextExOffset = 0x4D0;    // CONTEXT_EX right after it
constexpr uint32_t kRecordOffset = 0x4F0;       // EXCEPTION_RECORD (rsp + 0x4F0 in KiUserExceptionDispatcher)
constexpr uint32_t kRecordSize = 0x98;
constexpr uint32_t kMachineFrameOffset = 0x590; // error code, then RIP CS EFLAGS RSP SS
constexpr uint32_t kFrameSize = 0x5C0;
constexpr uint32_t kContextAmd64 = 0x100000, kContextControl = 0x1, kContextInteger = 0x2, kContextSegments = 0x4,
                   kContextFloatingPoint = 0x8, kContextDebugRegisters = 0x10;
// What the dispatcher hands to handlers: CONTEXT_FULL | CONTEXT_SEGMENTS (no XSTATE: YMM upper halves are not
// saved, so NtContinue leaves them as the handler left them, like a CONTEXT without CONTEXT_XSTATE on Windows).
constexpr uint32_t kDispatchContextFlags = kContextAmd64 | kContextControl | kContextInteger | kContextSegments | kContextFloatingPoint;
// EXCEPTION_RECORD.ExceptionFlags
constexpr uint32_t kNoncontinuable = 0x1, kUnwinding = 0x2, kExitUnwind = 0x4, kStackInvalid = 0x8, kNestedCall = 0x10,
                   kTargetUnwind = 0x20, kCollidedUnwind = 0x40;
// UNW_FLAG_* for RtlVirtualUnwind
constexpr uint32_t kUnwFlagEHandler = 1, kUnwFlagUHandler = 2, kUnwFlagChainInfo = 4;
} // namespace x64exc

// One line of the host-side exception log (SetX64ExceptionTrace): deduplicated per (code, rip).
struct X64ExceptionTraceEntry {
    uint32_t code = 0;
    uint64_t rip = 0;            // ExceptionAddress
    uint8_t bytes[16]{};         // read from guest memory at delivery (not from disk)
    size_t nbytes = 0;
    uint64_t count = 0;          // deliveries with this (code, rip)
    std::string handler;         // who took the first one ("Wow64PrepareForException 0x...", "VEH 0x...", ...)
    std::string outcome;         // "NtContinue -> 0x...", "unhandled", ...
};

struct X64ExceptionStats {
    uint64_t delivered = 0;               // faults entered into KiUserExceptionDispatcher (plus NtRaiseException)
    uint64_t raised = 0;                  // RtlRaiseException / RaiseException
    std::map<uint32_t, uint64_t> by_code; // delivered + raised, per NTSTATUS
    uint64_t nt_continue = 0;             // NtContinue calls
    uint64_t veh_handled = 0, seh_handled = 0, filter_handled = 0, unhandled = 0;
    uint64_t unwinds = 0;                 // RtlUnwindEx targets reached
};

/**
 * Guest exceptions with Windows x64 semantics. RegisterX64ExceptionShims enables delivery on the executor
 * (X64HybridExecutor::DeliverException) and registers:
 *  - ntdll!KiUserExceptionDispatcher's dispatch step (RtlDispatchException: VEH in list order, then frame-
 *    based SEH walking .pdata with RtlVirtualUnwind (leaf frames where there is no .pdata), then the top-
 *    level filter; on success the vectored continue handlers and NtContinue; otherwise second chance);
 *  - syscalls NtContinue and NtRaiseException (numbers appended to NtSyscallNames);
 *  - RtlAddVectoredExceptionHandler / RtlRemoveVectoredExceptionHandler / RtlAddVectoredContinueHandler /
 *    RtlRemoveVectoredContinueHandler and kernel32's Add/RemoveVectored{Exception,Continue}Handler,
 *    RtlRaiseException, RaiseException, RtlCaptureContext, RtlRestoreContext (with STATUS_UNWIND_CONSOLIDATE),
 *    RtlLookupFunctionEntry, RtlVirtualUnwind, RtlUnwindEx, RtlUnwind, RtlAddFunctionTable,
 *    RtlDeleteFunctionTable, __C_specific_handler, SetUnhandledExceptionFilter, UnhandledExceptionFilter.
 * Everything runs natively behind import trampolines; the guest-visible bytes of KiUserExceptionDispatcher
 * are the real Windows/Wine instructions and nothing else in ntdll's exception path changes.
 * RegisterX64CrtAndKernelBaseShims calls it.
 */
void RegisterX64ExceptionShims(X64HybridExecutor& ex);

// Host-side diagnostics only (nothing guest-visible): logs each delivered exception's code, rip, faulting
// bytes, the handler that took it and the outcome, once per (code, rip), at most `cap` distinct entries.
// `print`: also one stderr line per new entry when it resolves.
void SetX64ExceptionTrace(X64HybridExecutor& ex, bool on, size_t cap = 256, bool print = true);
std::vector<X64ExceptionTraceEntry> X64ExceptionTrace(const X64HybridExecutor& ex);
X64ExceptionStats X64ExceptionCounters(const X64HybridExecutor& ex);

// CONTEXT <-> CPU, for shims and tests. Read honours ContextFlags (CONTROL, INTEGER, FLOATING_POINT) over `cpu`.
bool X64WriteContext(X64HybridExecutor& ex, uint64_t ctx_va, const X64CpuState& cpu, uint32_t flags = x64exc::kDispatchContextFlags);
bool X64ReadContext(const X64HybridExecutor& ex, uint64_t ctx_va, X64CpuState& cpu);

// Debug registers a thread keeps for GetThreadContext / SetThreadContext (CONTEXT_DEBUG_REGISTERS): Dr0..Dr3, Dr6, Dr7.
// The executor never arms them (no hardware breakpoints); they only round-trip what the guest stored.
struct X64DebugRegisters { uint64_t dr[6]{}; };

// NtGetContextThread / NtSetContextThread over a guest thread, honouring the CONTEXT's ContextFlags (+0x30; a section is
// served when its whole flag mask is set: CONTROL 0x100001, INTEGER 0x100002, SEGMENTS 0x100004, FLOATING_POINT 0x100008,
// DEBUG_REGISTERS 0x100010). The 0x4D0-byte CONTEXT must be readable and writable (else STATUS_ACCESS_VIOLATION); a
// finished thread is STATUS_UNSUCCESSFUL. For the calling thread the state is the caller's (Rip = return address at
// [Rsp], Rsp past it), as RtlCaptureContext sees it; another thread's is its saved CPU. `ret_value` is the RAX a
// self-set with CONTEXT_CONTROL resumes with (the shim's own result: 0 for the syscall, 1 for SetThreadContext).
// Returns an NTSTATUS.
uint32_t X64GetThreadContext(X64HybridExecutor& ex, X64Thread& t, uint64_t ctx_va, const X64DebugRegisters& dr);
uint32_t X64SetThreadContext(X64HybridExecutor& ex, X64Thread& t, uint64_t ctx_va, X64DebugRegisters& dr, uint64_t ret_value);

// RtlLookupFunctionEntry over the main image's .pdata and RtlAddFunctionTable tables: guest VA of the
// RUNTIME_FUNCTION covering pc (0 if none, a leaf frame) and the image base it is relative to.
uint64_t X64LookupFunctionEntry(const X64HybridExecutor& ex, uint64_t pc, uint64_t* image_base);

// Synthetic export names of this family for `module` (lower case), for x64_hybrid.cpp. Null-terminated.
const char* const* X64ExceptionExports(const char* module);

} // namespace macky
