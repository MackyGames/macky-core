// Guest exceptions for X64HybridExecutor with Windows x64 semantics (see x64_exceptions.hpp).
//
// Delivery (X64HybridExecutor::DeliverException) does what the Windows kernel does before user mode
// sees an exception: it writes, below the faulting RSP (16-byte aligned),
//
//   rsp + 0x000  CONTEXT          (0x4D0, CONTEXT_FULL | CONTEXT_SEGMENTS)
//   rsp + 0x4D0  CONTEXT_EX       (0x20, no XSTATE)
//   rsp + 0x4F0  EXCEPTION_RECORD (0x98)
//   rsp + 0x590  error code, then the machine frame (RIP, CS, EFLAGS, RSP, SS)  -> 0x5C0 in all
//
// and enters ntdll!KiUserExceptionDispatcher with RSP pointing at the CONTEXT. Sources for the layout:
// Wine's x86_64 ntdll (CrossOver 27, lib/wine/x86_64-windows/ntdll.dll on this Mac): its
// KiUserExceptionDispatcher is `cld; mov rax,[rip+Wow64PrepareForException]; test rax,rax; je; mov rdx,rsp;
// lea rcx,[rsp+0x4f0]; call rax; mov rdx,rsp; lea rcx,[rsp+0x4f0]; call dispatch_exception` and its .pdata
// unwind info for that function is UOP_AllocLarge 0x590 (178 * 8) + UOP_PushMachFrame with error code, i.e.
// the record at +0x4F0 and the machine frame after an error-code slot at +0x590. CONTEXT field offsets are
// winnt.h's (Wine include/winnt.h, the same as the Windows SDK): ContextFlags 0x30, MxCsr 0x34, segments
// 0x38..0x42, EFlags 0x44, Dr0-Dr7 0x48..0x70, Rax..R15 0x78..0xF0, Rip 0xF8, FltSave (FXSAVE) 0x100 with
// XMM0..15 at 0x1A0, VectorRegister 0x300, size 0x4D0.
//
// What AoMRT_s.exe expects (disassembled from executor memory at the 272,915,949-step stop):
//   - 0x14376a0c6 checks KiUserExceptionDispatcher's `48 8B` at +1/+2, follows the rip-relative operand
//     and writes its hook 0x143896b99 into Wow64PrepareForException (only those 8 bytes are read).
//   - Hook 0x143896b99: if [0x1453ddbf0] != 0 it jumps into garbage (anti-debug); otherwise it saves every
//     register, stores (rcx = ExceptionRecord, rdx = Context) at [rsp+8]/[rsp+0x10] and calls 0x14377972c
//     with NOT(&pair). 0x14377972c reads ExceptionCode (XOR-obfuscated compares) and Context:
//       * 0x80000003 / 0x80000004 (breakpoint / single step) or Context.Dr7 != 0: debug-register path
//         (0x143779805, rebases Dr0-Dr3 at +0x48..+0x60).
//       * 0xC0000096 with `F3 6C` (rep insb) at Context.Rip: port I/O emulation keyed by DX (map at
//         [0x1453da278], handler(port, Rdi, Ecx)), then Rip += 2.
//       * 0xC000001D with `0F 0B` (ud2) at Rip: Rip += 2. Any other #UD: Rip is looked up in the map at
//         [0x1453da238] and the function there is decrypted in place (0x1438975a8 ...).
//     Then, with the mode byte [[0x1453da1d8]] == 0 (Wow64 hook mode), it resumes with NtContinue(Context,
//     FALSE) through its own SYSCALL wrapper 0x1438b79f1 (0x14389cf18; the service is found by hash
//     0xea7d07e4bae3f1cc in its Nt* table). In mode 1 (the same function used as a VEH) it returns
//     EXCEPTION_CONTINUE_EXECUTION (-1) instead. Unknown codes return through 0x14377b212.
//   So the fault must be a real #UD (0xC000001D) with ExceptionAddress == Context.Rip == the instruction,
//   Dr0-Dr7 zero (no debugger) and NtContinue must restore the CONTEXT it edited.
//
// Dispatch (the native part behind the "ntdll.dll!KiUserExceptionDispatcher" trampoline) follows Windows'
// RtlDispatchException (ReactOS / Wine / the documented x64 SEH): vectored handlers in list order (first =
// TRUE inserts at the head); then frame-based handlers found walking the stack from the CONTEXT with
// RtlLookupFunctionEntry / RtlVirtualUnwind (UNW_FLAG_EHANDLER; frames without .pdata are leaf frames:
// rip = [rsp], rsp += 8; shim frames that called the guest through CallGuest are crossed to the guest code
// that called the shim); then the top-level filter (SetUnhandledExceptionFilter, which Windows runs from the
// thread's outermost __except). Handled -> vectored continue handlers, then NtContinue(Context). Not handled
// -> second chance: the run stops with X64StopReason::UnhandledException and the faulting CPU state.
//
// Left out on purpose: page protections other than PAGE_GUARD are not enforced (an access violation is
// raised for unmapped memory only); nested exceptions inside handlers and collided unwinds are treated as
// "continue search"; no CONTEXT_XSTATE. C++ EH: _CxxThrowException and the __CxxFrameHandler3 personality
// (FH4 of vcruntime140_1 is not implemented: an import without a shim stops the run with its name). A catch
// block left by a new exception (not `throw;`) does not destroy the object it was handling (leaks it).

#include "macky/x64_recomp/x64_exceptions.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace macky {

using R = X64CpuState;

// ---------------------------------------------------------------------------------------------
// Classification of undecodable bytes

uint32_t X64ClassifyUndecodable(const uint8_t* b, size_t n) {
    constexpr uint32_t UD = kX64StatusIllegalInstruction, PRIV = kX64StatusPrivilegedInstruction;
    size_t i = 0;
    bool simd_prefix = false, lock = false;
    for (; i < n && i < 14; ++i) {
        const uint8_t p = b[i];
        if (p == 0x66 || p == 0xF2 || p == 0xF3) { simd_prefix = true; continue; }
        if (p == 0xF0) { lock = true; continue; }
        if (p == 0x67 || p == 0x2E || p == 0x36 || p == 0x3E || p == 0x26 || p == 0x64 || p == 0x65) continue;
        break;
    }
    if (i >= n) return 0;
    bool rex = false;
    if ((b[i] & 0xF0) == 0x40) {
        rex = true;
        if (++i >= n) return 0;
    }
    const uint8_t op = b[i];
    auto modrm_reg = [&](size_t at) -> int { return at < n ? (b[at] >> 3) & 7 : -1; };
    auto modrm_mod = [&](size_t at) -> int { return at < n ? b[at] >> 6 : -1; };
    switch (op) {
        // Invalid in 64-bit mode (Intel SDM vol. 2, opcode map, "i64").
        case 0x06: case 0x07: case 0x0E: case 0x16: case 0x17: case 0x1E: case 0x1F: case 0x27: case 0x2F:
        case 0x37: case 0x3F: case 0x60: case 0x61: case 0x82: case 0x9A: case 0xCE: case 0xD4: case 0xD5:
        case 0xD6: case 0xEA:
            return UD;
        case 0x62: return UD; // EVEX: AVX-512 is not in the CPUID we report
        case 0xC4: case 0xC5: return (simd_prefix || lock || rex) ? UD : 0; // VEX after a legacy SIMD prefix / REX
        // IN / OUT / INS / OUTS at CPL 3 with IOPL 0: #GP, reported as STATUS_PRIVILEGED_INSTRUCTION.
        case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xEC: case 0xED: case 0xEE: case 0xEF:
        case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        case 0xF4: case 0xFA: case 0xFB: // HLT, CLI, STI
            return PRIV;
        case 0x8D: return modrm_mod(i + 1) == 3 ? UD : 0;       // LEA reg, reg
        case 0xFE: { const int r = modrm_reg(i + 1); return r >= 2 ? UD : 0; }
        case 0xFF: return modrm_reg(i + 1) == 7 ? UD : 0;
        case 0xC6: case 0xC7: { const int r = modrm_reg(i + 1); return r >= 1 ? UD : 0; }
        case 0x8F: { const int r = modrm_reg(i + 1); return r >= 1 ? UD : 0; }
        case 0x0F: {
            if (i + 1 >= n) return 0;
            const uint8_t op2 = b[i + 1];
            switch (op2) {
                case 0x0B: case 0xB9: case 0xFF: return UD; // UD2, UD1, UD0
                case 0x04: case 0x0A: case 0x0C: case 0x0E: case 0x0F: case 0x24: case 0x25: case 0x26: case 0x27:
                case 0x36: case 0x39: case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x7A: case 0x7B:
                case 0xA6: case 0xA7:
                    return UD;
                case 0x06: case 0x07: case 0x08: case 0x09: case 0x20: case 0x21: case 0x22: case 0x23:
                case 0x30: case 0x32: case 0x33: case 0x35:
                    return PRIV; // CLTS SYSRET INVD WBINVD MOV CR/DR WRMSR RDMSR RDPMC SYSEXIT
                case 0x00: {
                    const int r = modrm_reg(i + 2);
                    if (r == 2 || r == 3) return PRIV; // LLDT, LTR
                    return r >= 6 ? UD : 0;
                }
                case 0x01: {
                    if (i + 2 >= n) return 0;
                    const uint8_t m = b[i + 2];
                    if (m == 0xF8) return PRIV;                                // SWAPGS
                    if (m == 0xC8 || m == 0xC9 || (m >= 0xC1 && m <= 0xC4)) return UD; // MONITOR/MWAIT, VMX at CPL 3
                    const int r = (m >> 3) & 7;
                    if ((m >> 6) != 3 && (r == 2 || r == 3 || r == 7)) return PRIV; // LGDT, LIDT, INVLPG
                    if (r == 6) return PRIV;                                   // LMSW
                    return 0;
                }
                default: return 0;
            }
        }
        default: return 0;
    }
}

// ---------------------------------------------------------------------------------------------
// State

struct X64ExceptionState {
    struct Vectored {
        uint64_t entry = 0;   // the PVOID handle (a guest heap block)
        uint64_t handler = 0;
    };
    struct FunctionTable {
        uint64_t table = 0, base = 0;
        uint32_t count = 0;
    };
    struct Dispatch {           // native dispatch in progress (handlers run at handler_depth)
        int handler_depth = 0;
        uint64_t ctx_va = 0, rec_va = 0;
    };
    struct Active {             // delivery not yet resolved (diagnostics)
        uint32_t code = 0;
        uint64_t rip = 0;
        int trace = -1;
        std::string handler;
    };
    bool installed = false;
    int access_reports = 0;     // access violations written to stderr
    uint64_t ki_va = 0;         // cached ntdll!KiUserExceptionDispatcher
    std::vector<Vectored> veh, vch;
    uint64_t top_filter = 0;    // SetUnhandledExceptionFilter
    std::vector<FunctionTable> tables;
    uint64_t pdata_image = 0, pdata_va = 0;
    uint32_t pdata_count = 0;
    // Deliveries in progress belong to the thread that faulted (two guest threads may each be inside a handler):
    // keyed by guest thread id, read through Local().
    struct CxxCatch {           // C++ catch block running (vcruntime's current exception)
        uint64_t rec_va = 0, ctx_va = 0, object = 0;
    };
    struct PerThread {
        std::vector<Dispatch> dispatches;
        std::vector<Active> active;
        std::vector<CxxCatch> catches;
        uint64_t current_cell = 0;  // {EXCEPTION_RECORD*, CONTEXT*} for __current_exception(_context)
    };
    uint64_t cxx_catch_block = 0;   // trampoline of the consolidation callback (vcruntime!__CxxCallCatchBlock)
    std::unordered_map<uint32_t, PerThread> per_thread;
    const X64HybridExecutor* owner = nullptr;
    PerThread& Local() { return per_thread[owner ? owner->CurrentThreadId() : 0]; }
    const PerThread& Local() const { return const_cast<X64ExceptionState*>(this)->Local(); }
    X64ExceptionStats stats;
    // trace
    bool trace_on = false, trace_print = true;
    size_t trace_cap = 256;
    uint64_t trace_dropped = 0;
    std::vector<X64ExceptionTraceEntry> trace;
    std::unordered_map<uint64_t, int> trace_index; // hash(code, rip) -> entry
    std::array<uint8_t, x64exc::kFrameSize> frame{};
};

namespace {

using namespace x64exc;

uint64_t TraceKey(uint32_t code, uint64_t rip) { return rip * 0x9E3779B97F4A7C15ull ^ code; }

void Put16(uint8_t* p, uint32_t off, uint16_t v) { std::memcpy(p + off, &v, 2); }
void Put32(uint8_t* p, uint32_t off, uint32_t v) { std::memcpy(p + off, &v, 4); }
void Put64(uint8_t* p, uint32_t off, uint64_t v) { std::memcpy(p + off, &v, 8); }
uint32_t Get32(const uint8_t* p, uint32_t off) { uint32_t v; std::memcpy(&v, p + off, 4); return v; }
uint64_t Get64(const uint8_t* p, uint32_t off) { uint64_t v; std::memcpy(&v, p + off, 8); return v; }

// Windows 10 x64 user-mode selectors.
constexpr uint16_t kCs = 0x33, kDs = 0x2B, kFs = 0x53, kSs = 0x2B;

void BuildContext(const X64CpuState& c, uint32_t flags, uint8_t* out) {
    std::memset(out, 0, kContextSize);
    Put32(out, 0x30, flags);
    Put32(out, 0x34, c.mxcsr);
    Put16(out, 0x38, kCs);
    Put16(out, 0x3A, kDs);
    Put16(out, 0x3C, kDs);
    Put16(out, 0x3E, kFs);
    Put16(out, 0x40, kDs);
    Put16(out, 0x42, kSs);
    Put32(out, 0x44, static_cast<uint32_t>(c.rflags));
    for (int r = 0; r < 16; ++r) Put64(out, 0x78 + 8 * r, c.gpr[r]); // Rax..R15, Intel order
    Put64(out, 0xF8, c.rip);
    // FltSave (XMM_SAVE_AREA32, the FXSAVE image): x87 at its reset state, MXCSR, XMM0-15.
    Put16(out, 0x100, 0x027F);
    Put32(out, 0x118, c.mxcsr);
    Put32(out, 0x11C, 0xFFFF);
    for (int x = 0; x < 16; ++x) std::memcpy(out + 0x1A0 + 16 * x, c.ymm[x], 16);
}

void ApplyContext(const uint8_t* in, X64CpuState& c) {
    const uint32_t flags = Get32(in, 0x30);
    if (flags & kContextInteger) {
        for (int r = 0; r < 16; ++r) {
            if (r != R::RSP) c.gpr[r] = Get64(in, 0x78 + 8 * r);
        }
    }
    if (flags & kContextControl) {
        c.gpr[R::RSP] = Get64(in, 0x98);
        c.rip = Get64(in, 0xF8);
        c.rflags = (Get32(in, 0x44) & 0x00244FD5u) | 0x202u; // user-modifiable flags, IF on (as NtContinue sanitizes)
    }
    if (flags & kContextFloatingPoint) {
        c.mxcsr = Get32(in, 0x34);
        for (int x = 0; x < 16; ++x) std::memcpy(c.ymm[x], in + 0x1A0 + 16 * x, 16);
    }
}

struct Record {
    uint32_t code = 0, flags = 0, nparams = 0;
    uint64_t nested = 0, address = 0;
    uint64_t info[15]{};
};

void BuildRecord(const Record& r, uint8_t* out) {
    std::memset(out, 0, kRecordSize);
    Put32(out, 0x00, r.code);
    Put32(out, 0x04, r.flags);
    Put64(out, 0x08, r.nested);
    Put64(out, 0x10, r.address);
    Put32(out, 0x18, std::min<uint32_t>(r.nparams, 15));
    for (uint32_t k = 0; k < std::min<uint32_t>(r.nparams, 15); ++k) Put64(out, 0x20 + 8 * k, r.info[k]);
}

bool ReadRecord(const X64HybridExecutor& ex, uint64_t va, Record& r) {
    uint8_t b[kRecordSize];
    if (!ex.ReadMem(va, b, sizeof(b))) return false;
    r.code = Get32(b, 0x00);
    r.flags = Get32(b, 0x04);
    r.nested = Get64(b, 0x08);
    r.address = Get64(b, 0x10);
    r.nparams = std::min<uint32_t>(Get32(b, 0x18), 15);
    for (uint32_t k = 0; k < 15; ++k) r.info[k] = Get64(b, 0x20 + 8 * k);
    return true;
}

X64ExceptionState* State(X64HybridExecutor& ex) { return ex.ExceptionState(); }

bool StackLimits(const X64HybridExecutor& ex, uint64_t& low, uint64_t& high) {
    const uint64_t teb = ex.Cpu().gs_base;
    return ex.ReadU64(teb + 0x08, high) && ex.ReadU64(teb + 0x10, low) && high > low;
}

bool InTrampolines(uint64_t va) {
    return va >= X64HybridExecutor::kTrampolineBase && va < X64HybridExecutor::kTrampolineBase + X64HybridExecutor::kTrampolineRegionSize;
}

// CallGuest nesting level whose sentinel is `va`, or -1.
int GuestCallSentinelDepth(uint64_t va) {
    if (va < X64HybridExecutor::kGuestCallSentinelBase || va >= X64HybridExecutor::kReturnSentinel) return -1;
    const uint64_t off = va - X64HybridExecutor::kGuestCallSentinelBase;
    if (off % X64HybridExecutor::kTrampolineStride) return -1;
    return static_cast<int>(off / X64HybridExecutor::kTrampolineStride);
}

std::string Hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

// ---- diagnostics ----

// `hook`: the Wow64PrepareForException pointer at delivery (0 = none), the first handler to run.
void TraceDeliver(X64HybridExecutor& ex, X64ExceptionState& st, uint32_t code, uint64_t rip, uint64_t hook) {
    X64ExceptionState::Active a;
    a.code = code;
    a.rip = rip;
    if (st.trace_on) {
        const uint64_t key = TraceKey(code, rip);
        auto it = st.trace_index.find(key);
        if (it != st.trace_index.end()) {
            ++st.trace[static_cast<size_t>(it->second)].count;
        } else if (st.trace.size() < st.trace_cap) {
            X64ExceptionTraceEntry e;
            e.code = code;
            e.rip = rip;
            while (e.nbytes < sizeof(e.bytes) && ex.ReadMem(rip + e.nbytes, &e.bytes[e.nbytes], 1)) ++e.nbytes;
            e.count = 1;
            st.trace.push_back(e);
            a.trace = static_cast<int>(st.trace.size() - 1);
            if (hook) a.handler = "Wow64PrepareForException " + Hex(hook); // strings only for new entries
            st.trace_index.emplace(key, a.trace);
        } else {
            ++st.trace_dropped;
        }
    }
    if (st.Local().active.size() < 64) st.Local().active.push_back(std::move(a));
}

// Whether the innermost delivery opened a new log entry: only then are handler / outcome strings built,
// so repeated traps at the same (code, rip) allocate nothing.
bool TraceWants(const X64ExceptionState& st) { return st.trace_on && !st.Local().active.empty() && st.Local().active.back().trace >= 0; }

void TraceHandler(X64ExceptionState& st, const std::string& handler) {
    if (TraceWants(st)) st.Local().active.back().handler = handler;
}

void TraceResolve(X64ExceptionState& st, const char* outcome, uint64_t rip) {
    if (st.Local().active.empty()) return;
    X64ExceptionState::Active a = std::move(st.Local().active.back());
    st.Local().active.pop_back();
    if (a.trace < 0) return;
    X64ExceptionTraceEntry& e = st.trace[static_cast<size_t>(a.trace)];
    e.handler = a.handler.empty() ? "none" : a.handler;
    e.outcome = std::string(outcome) + (rip ? " -> " + Hex(rip) : std::string());
    if (st.trace_print) {
        char bytes[64];
        int n = 0;
        for (size_t i = 0; i < e.nbytes && i < 12; ++i) n += std::snprintf(bytes + n, sizeof(bytes) - n, "%s%02x", i ? " " : "", e.bytes[i]);
        std::fprintf(stderr, "[x64 exception] 0x%08x at 0x%llx [%s] handler: %s, %s\n", e.code, static_cast<unsigned long long>(e.rip),
                     bytes, e.handler.c_str(), e.outcome.c_str());
    }
}

// ---- entering the dispatcher ----

uint64_t KiDispatcher(X64HybridExecutor& ex, X64ExceptionState& st) {
    if (st.ki_va == 0) {
        const uint64_t nt = ex.LoaderModuleBase("ntdll.dll");
        if (nt != 0) st.ki_va = nt + X64HybridExecutor::kKiUserExceptionDispatcherRva;
    }
    return st.ki_va;
}

// Builds the exception frame below ctx.rsp and returns the CPU state that enters KiUserExceptionDispatcher.
bool BuildDispatchFrame(X64HybridExecutor& ex, X64ExceptionState& st, const Record& rec, const X64CpuState& ctx, X64CpuState& out) {
    if (st.trace_print && rec.code != 0xC000001Du) {
        uint8_t cb[64]{};
        size_t nb = 0;
        uint64_t ret_va = 0;
        ex.ReadU64(ctx.gpr[R::RSP], ret_va);
        const uint64_t probe_va = ctx.rip ? ctx.rip : ret_va;
        const uint64_t base_va = probe_va >= 48 ? probe_va - 48 : 0;
        while (nb < sizeof(cb) && ex.ReadMem(base_va + nb, &cb[nb], 1)) ++nb;
        char hx[256]{};
        int hn = 0;
        for (size_t i = 0; i < nb; ++i) hn += std::snprintf(hx + hn, sizeof(hx) - hn, "%s%02x", i ? " " : "", cb[i]);
        std::fprintf(stderr,
            "[x64 fault] code=0x%08x rip=0x%llx ret=0x%llx (bytes from 0x%llx: [%s]) rw=%llu addr=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx rsp=0x%llx r8=0x%llx r9=0x%llx\n",
            rec.code, static_cast<unsigned long long>(ctx.rip), static_cast<unsigned long long>(ret_va),
            static_cast<unsigned long long>(base_va), hx,
            static_cast<unsigned long long>(rec.nparams > 0 ? rec.info[0] : 0),
            static_cast<unsigned long long>(rec.nparams > 1 ? rec.info[1] : 0),
            static_cast<unsigned long long>(ctx.gpr[R::RAX]), static_cast<unsigned long long>(ctx.gpr[R::RCX]),
            static_cast<unsigned long long>(ctx.gpr[R::RDX]), static_cast<unsigned long long>(ctx.gpr[R::RBX]),
            static_cast<unsigned long long>(ctx.gpr[R::RSI]), static_cast<unsigned long long>(ctx.gpr[R::RDI]),
            static_cast<unsigned long long>(ctx.gpr[R::RSP]), static_cast<unsigned long long>(ctx.gpr[R::R8]),
            static_cast<unsigned long long>(ctx.gpr[R::R9]));
    }
    const uint64_t ki = KiDispatcher(ex, st);
    if (ki == 0) return false;
    const uint64_t top = ctx.gpr[R::RSP] & ~0xFull;
    const uint64_t f = top - kFrameSize;
    uint64_t low = 0, high = 0;
    if (StackLimits(ex, low, high) && (f < low || top > high)) return false; // stack exhausted (or not this stack)
    uint8_t* b = st.frame.data();
    BuildContext(ctx, kDispatchContextFlags, b);
    std::memset(b + kContextSize, 0, kFrameSize - kContextSize);
    // CONTEXT_EX: All = CONTEXT + CONTEXT_EX, Legacy = CONTEXT, no XState (offsets relative to CONTEXT_EX).
    Put32(b, kContextExOffset + 0x00, static_cast<uint32_t>(-static_cast<int32_t>(kContextSize)));
    Put32(b, kContextExOffset + 0x04, kContextSize + 0x20);
    Put32(b, kContextExOffset + 0x08, static_cast<uint32_t>(-static_cast<int32_t>(kContextSize)));
    Put32(b, kContextExOffset + 0x0C, kContextSize);
    Put32(b, kContextExOffset + 0x10, 0x20);
    Put32(b, kContextExOffset + 0x14, 0);
    BuildRecord(rec, b + kRecordOffset);
    Put64(b, kMachineFrameOffset + 0x08, ctx.rip);
    Put64(b, kMachineFrameOffset + 0x10, kCs);
    Put64(b, kMachineFrameOffset + 0x18, ctx.rflags);
    Put64(b, kMachineFrameOffset + 0x20, ctx.gpr[R::RSP]);
    Put64(b, kMachineFrameOffset + 0x28, kSs);
    if (!ex.WriteMem(f, b, kFrameSize)) return false;
    out = ctx;
    out.gpr[R::RSP] = f;
    out.rip = ki;
    out.rflags &= ~(x64flags::TF | x64flags::DF);
    return true;
}

void CountException(X64ExceptionState& st, uint32_t code) { ++st.stats.by_code[code]; }

// ---- unwinding ----

struct UnwindOut {
    uint64_t handler = 0, handler_data = 0, frame = 0;
};

bool ReadRuntimeFunction(const X64HybridExecutor& ex, uint64_t base, uint64_t& fn_va, uint32_t& begin, uint32_t& end, uint32_t& unwind) {
    for (int hop = 0; hop < 8; ++hop) {
        if (!ex.ReadU32(fn_va, begin) || !ex.ReadU32(fn_va + 4, end) || !ex.ReadU32(fn_va + 8, unwind)) return false;
        if (!(unwind & 1)) return true;
        fn_va = base + (unwind & ~1u); // indirect entry: UnwindData points at another RUNTIME_FUNCTION
    }
    return false;
}

// Wine's is_inside_epilog (dlls/ntdll/signal_x86_64.c): does the code at pc only tear the frame down?
bool InsideEpilog(const X64HybridExecutor& ex, uint64_t pc, uint64_t base, uint32_t begin, uint32_t end) {
    uint8_t c[16];
    auto fetch = [&](uint64_t at) { std::memset(c, 0, sizeof(c)); size_t k = 0; while (k < sizeof(c) && ex.ReadMem(at + k, &c[k], 1)) ++k; return k > 0; };
    if (!fetch(pc)) return false;
    if ((c[0] & 0xF8) == 0x48) {
        switch (c[1]) {
            case 0x81: if (c[0] == 0x48 && c[2] == 0xC4) { pc += 7; break; } return false;
            case 0x83: if (c[0] == 0x48 && c[2] == 0xC4) { pc += 4; break; } return false;
            case 0x8D:
                if (c[0] & 0x06) return false;
                if (((c[2] >> 3) & 7) != 4) return false;
                if ((c[2] & 7) == 4) return false;
                if ((c[2] >> 6) == 1) { pc += 4; break; }
                if ((c[2] >> 6) == 2) { pc += 7; break; }
                return false;
            default: break;
        }
    }
    for (int guard = 0; guard < 64; ++guard) {
        if (!fetch(pc)) return false;
        size_t k = 0;
        if ((c[0] & 0xF0) == 0x40) k = 1;
        const uint8_t op = c[k];
        if (op >= 0x58 && op <= 0x5F) { pc += k + 1; continue; }
        if (op == 0xC2 || op == 0xC3) return true;
        if (op == 0xF3) return c[k + 1] == 0xC3;
        if (op == 0xE9 || op == 0xEB) {
            int64_t rel = 0;
            if (op == 0xE9) { int32_t r32; std::memcpy(&r32, &c[k + 1], 4); rel = r32; pc += k + 5; }
            else { rel = static_cast<int8_t>(c[k + 1]); pc += k + 2; }
            pc += static_cast<uint64_t>(rel);
            if (pc - base >= begin && pc - base < end) continue;
            return false;
        }
        return false;
    }
    return false;
}

void InterpretEpilog(const X64HybridExecutor& ex, uint64_t pc, X64CpuState& ctx, uint64_t* int_ptrs) {
    uint8_t c[16];
    auto fetch = [&](uint64_t at) { std::memset(c, 0, sizeof(c)); size_t k = 0; while (k < sizeof(c) && ex.ReadMem(at + k, &c[k], 1)) ++k; };
    fetch(pc);
    if ((c[0] & 0xF8) == 0x48) {
        int32_t i32;
        switch (c[1]) {
            case 0x81: std::memcpy(&i32, &c[3], 4); ctx.gpr[R::RSP] += static_cast<uint64_t>(static_cast<int64_t>(i32)); pc += 7; break;
            case 0x83: ctx.gpr[R::RSP] += static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(c[3]))); pc += 4; break;
            case 0x8D: {
                const int reg = (c[2] & 7) + (c[0] & 1) * 8;
                if ((c[2] >> 6) == 1) { ctx.gpr[R::RSP] = ctx.gpr[reg] + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(c[3]))); pc += 4; }
                else { std::memcpy(&i32, &c[3], 4); ctx.gpr[R::RSP] = ctx.gpr[reg] + static_cast<uint64_t>(static_cast<int64_t>(i32)); pc += 7; }
                break;
            }
            default: break;
        }
    }
    for (int guard = 0; guard < 64; ++guard) {
        fetch(pc);
        size_t k = 0;
        uint8_t prefix = 0;
        if ((c[0] & 0xF0) == 0x40) { prefix = c[0] & 0x0F; k = 1; }
        const uint8_t op = c[k];
        if (op >= 0x58 && op <= 0x5F) {
            const int reg = op - 0x58 + (prefix & 1) * 8;
            uint64_t v = 0;
            ex.ReadU64(ctx.gpr[R::RSP], v);
            if (int_ptrs) int_ptrs[reg] = ctx.gpr[R::RSP];
            ctx.gpr[reg] = v;
            ctx.gpr[R::RSP] += 8;
            pc += k + 1;
            continue;
        }
        if (op == 0xC2 || op == 0xC3 || op == 0xF3) {
            uint64_t ret = 0;
            ex.ReadU64(ctx.gpr[R::RSP], ret);
            ctx.rip = ret;
            uint16_t extra = 0;
            if (op == 0xC2) std::memcpy(&extra, &c[k + 1], 2);
            ctx.gpr[R::RSP] += 8 + extra;
            return;
        }
        if (op == 0xE9) { int32_t r32; std::memcpy(&r32, &c[k + 1], 4); pc += k + 5 + static_cast<uint64_t>(static_cast<int64_t>(r32)); continue; }
        if (op == 0xEB) { pc += k + 2 + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(c[k + 1]))); continue; }
        return;
    }
}

// RtlVirtualUnwind (x64 unwind codes, chained info, prolog and epilog), on a host copy of the context.
// int_ptrs / xmm_ptrs (16 each, optional): KNONVOLATILE_CONTEXT_POINTERS, the stack slots registers came from.
bool VirtualUnwind(const X64HybridExecutor& ex, uint32_t type, uint64_t base, uint64_t pc, uint64_t fn_va, X64CpuState& ctx,
                   UnwindOut& out, uint64_t* int_ptrs = nullptr, uint64_t* xmm_ptrs = nullptr) {
    uint32_t begin = 0, end = 0, unwind = 0;
    if (!ReadRuntimeFunction(ex, base, fn_va, begin, end, unwind)) return false;
    uint64_t frame = ctx.gpr[R::RSP];
    bool mach_frame = false;
    uint32_t prolog_offset = ~0u;
    uint8_t flags = 0;
    uint64_t info_va = 0;
    uint32_t count = 0;
    for (int chain = 0; chain < 32; ++chain) {
        info_va = base + unwind;
        uint8_t h[4];
        if (!ex.ReadMem(info_va, h, 4)) return false;
        const uint8_t version = h[0] & 7;
        flags = h[0] >> 3;
        const uint8_t prolog = h[1];
        count = h[2];
        const int freg = h[3] & 0xF, foff = h[3] >> 4;
        if (version != 1 && version != 2) return false;
        uint8_t codes[512];
        if (count && !ex.ReadMem(info_va + 4, codes, 2u * count)) return false;
        if (freg) frame = ctx.gpr[freg] - static_cast<uint64_t>(foff) * 16;
        const uint64_t off = pc - (base + begin);
        if (pc >= base + begin && off < prolog) {
            prolog_offset = static_cast<uint32_t>(off);
        } else {
            prolog_offset = ~0u;
            if (chain == 0 && InsideEpilog(ex, pc, base, begin, end)) {
                InterpretEpilog(ex, pc, ctx, int_ptrs);
                out = UnwindOut{0, 0, frame};
                return true;
            }
        }
        for (uint32_t i = 0; i < count;) {
            const uint8_t code_off = codes[2 * i], op = codes[2 * i + 1] & 0xF, info = codes[2 * i + 1] >> 4;
            auto slot16 = [&](uint32_t k) -> uint32_t { return k < count ? static_cast<uint32_t>(codes[2 * k] | (codes[2 * k + 1] << 8)) : 0; };
            uint32_t size = 1;
            switch (op) {
                case 1: size = info ? 3 : 2; break;
                case 4: case 6: case 8: size = 2; break;
                case 5: case 7: case 9: size = 3; break;
                default: size = 1; break;
            }
            if (prolog_offset < code_off) { i += size; continue; } // not executed yet
            auto restore = [&](int reg, uint64_t at) {
                uint64_t v = 0;
                ex.ReadU64(at, v);
                if (int_ptrs) int_ptrs[reg] = at;
                ctx.gpr[reg] = v;
            };
            switch (op) {
                case 0: restore(info, ctx.gpr[R::RSP]); ctx.gpr[R::RSP] += 8; break;                          // PUSH_NONVOL
                case 1: ctx.gpr[R::RSP] += info ? (slot16(i + 1) | (slot16(i + 2) << 16)) : 8ull * slot16(i + 1); break; // ALLOC_LARGE
                case 2: ctx.gpr[R::RSP] += 8ull * (info + 1); break;                                           // ALLOC_SMALL
                case 3: ctx.gpr[R::RSP] = frame; break;                                                        // SET_FPREG
                case 4: restore(info, frame + 8ull * slot16(i + 1)); break;                                     // SAVE_NONVOL
                case 5: restore(info, frame + (slot16(i + 1) | (slot16(i + 2) << 16))); break;                  // SAVE_NONVOL_FAR
                case 8: case 9: {                                                                             // SAVE_XMM128(_FAR)
                    const uint64_t at = frame + (op == 8 ? 16ull * slot16(i + 1) : (slot16(i + 1) | (slot16(i + 2) << 16)));
                    ex.ReadMem(at, ctx.ymm[info], 16);
                    if (xmm_ptrs) xmm_ptrs[info] = at;
                    break;
                }
                case 10: {                                                                                    // PUSH_MACHFRAME
                    if (info) ctx.gpr[R::RSP] += 8; // error code
                    uint64_t rip = 0, rsp = 0;
                    ex.ReadU64(ctx.gpr[R::RSP], rip);
                    ex.ReadU64(ctx.gpr[R::RSP] + 24, rsp);
                    ctx.rip = rip;
                    ctx.gpr[R::RSP] = rsp;
                    mach_frame = true;
                    break;
                }
                default: break; // EPILOG (v2) and spare codes carry no unwind action
            }
            i += size;
        }
        if (!(flags & kUnwFlagChainInfo)) break;
        fn_va = info_va + 4 + 2ull * ((count + 1) & ~1u);
        if (!ReadRuntimeFunction(ex, base, fn_va, begin, end, unwind)) return false;
    }
    if (!mach_frame) {
        uint64_t ret = 0;
        ex.ReadU64(ctx.gpr[R::RSP], ret);
        ctx.rip = ret;
        ctx.gpr[R::RSP] += 8;
    }
    out = UnwindOut{0, 0, frame};
    if ((flags & type) && prolog_offset == ~0u) {
        const uint64_t at = info_va + 4 + 2ull * ((count + 1) & ~1u);
        uint32_t rva = 0;
        ex.ReadU32(at, rva);
        out.handler = base + rva;
        out.handler_data = at + 4;
    }
    return true;
}

// The caller frame of a guest call made by a shim (CallGuest sentinel at `depth`): the shim's own caller,
// or, for the handlers of an exception being dispatched, the faulting context itself.
bool CrossGuestCall(X64HybridExecutor& ex, X64ExceptionState& st, int depth, X64CpuState& ctx) {
    for (auto it = st.Local().dispatches.rbegin(); it != st.Local().dispatches.rend(); ++it) {
        if (it->handler_depth == depth) return X64ReadContext(ex, it->ctx_va, ctx);
    }
    const uint64_t rsp = ex.GuestCallerRsp(depth);
    if (rsp == 0) return false;
    uint64_t ret = 0;
    if (!ex.ReadU64(rsp, ret)) return false;
    ctx.rip = ret;
    ctx.gpr[R::RSP] = rsp + 8;
    return true;
}

// ---- calling the guest from the dispatcher ----

// Reserves `bytes` on the guest stack below RSP; returns the old RSP.
uint64_t Reserve(X64HybridExecutor& ex, uint64_t bytes, uint64_t& base) {
    X64CpuState& c = ex.Cpu();
    const uint64_t old = c.gpr[R::RSP];
    base = (old - bytes) & ~0xFull;
    c.gpr[R::RSP] = base;
    return old;
}

struct DispatchScope {
    X64ExceptionState& st;
    DispatchScope(X64ExceptionState& s, int depth, uint64_t ctx, uint64_t rec) : st(s) { st.Local().dispatches.push_back({depth, ctx, rec}); }
    ~DispatchScope() { st.Local().dispatches.pop_back(); }
};

enum class Outcome { Handled, Unhandled, Stopped, Exited };

// Calls every vectored handler of `list` with EXCEPTION_POINTERS; true when one returns
// EXCEPTION_CONTINUE_EXECUTION (-1). For continue handlers the result only stops the walk.
bool CallVectored(X64HybridExecutor& ex, X64ExceptionState& st, const std::vector<X64ExceptionState::Vectored>& live, uint64_t ptrs,
                  bool& stopped, uint64_t* taken) {
    // A snapshot, so a handler may add or remove handlers while the list is walked; on the native stack
    // (no allocation per exception) unless the list is unusually long.
    constexpr size_t kInline = 32;
    X64ExceptionState::Vectored inline_copy[kInline];
    std::vector<X64ExceptionState::Vectored> heap_copy;
    const X64ExceptionState::Vectored* list = inline_copy;
    const size_t n = live.size();
    if (n <= kInline) std::copy(live.begin(), live.end(), inline_copy);
    else list = (heap_copy = live).data();
    for (size_t i = 0; i < n; ++i) {
        const int32_t r = static_cast<int32_t>(ex.CallGuest(list[i].handler, {ptrs}));
        if (ex.GuestCallFailed()) { stopped = true; return false; }
        if (r == -1) {
            if (taken) *taken = list[i].handler;
            return true;
        }
    }
    (void)st;
    return false;
}

// RtlDispatchException(rec, ctx) natively; handlers are guest code (CallGuest).
Outcome DispatchNative(X64HybridExecutor& ex, X64ExceptionState& st, uint64_t rec_va, uint64_t ctx_va) {
    uint64_t scratch = 0;
    const uint64_t old_rsp = Reserve(ex, 0x600, scratch);
    // scratch: +0x00 EXCEPTION_POINTERS, +0x10 DISPATCHER_CONTEXT (0x50), +0x80 CONTEXT (unwound copy)
    const uint64_t ptrs = scratch, dc = scratch + 0x10, uctx = scratch + 0x80;
    ex.WriteU64(ptrs, rec_va);
    ex.WriteU64(ptrs + 8, ctx_va);
    DispatchScope scope(st, ex.GuestCallDepth(), ctx_va, rec_va);
    bool stopped = false;
    auto finish = [&](Outcome o) {
        if (o == Outcome::Handled) {
            bool s2 = false;
            CallVectored(ex, st, st.vch, ptrs, s2, nullptr);
            if (s2) o = Outcome::Stopped;
        }
        if (o != Outcome::Stopped) ex.Cpu().gpr[R::RSP] = old_rsp;
        return o;
    };
    // 1. Vectored exception handlers.
    uint64_t taken = 0;
    if (CallVectored(ex, st, st.veh, ptrs, stopped, &taken)) {
        ++st.stats.veh_handled;
        if (TraceWants(st)) TraceHandler(st, "VEH " + Hex(taken));
        return finish(Outcome::Handled);
    }
    if (stopped) return Outcome::Stopped;
    // 2. Frame-based handlers.
    Record rec;
    if (!ReadRecord(ex, rec_va, rec)) return finish(Outcome::Unhandled);
    X64CpuState c = ex.Cpu();
    if (!X64ReadContext(ex, ctx_va, c)) return finish(Outcome::Unhandled);
    uint64_t low = 0, high = 0;
    StackLimits(ex, low, high);
    for (int frames = 0; frames < 4096 && c.gpr[R::RSP] < high; ++frames) {
        const uint64_t pc = c.rip;
        if (pc == 0) break;
        if (InTrampolines(pc)) {
            const int depth = GuestCallSentinelDepth(pc);
            if (depth < 0 || depth >= ex.GuestCallDepth() || !CrossGuestCall(ex, st, depth, c)) break;
            continue;
        }
        uint64_t image = 0;
        const uint64_t fn = X64LookupFunctionEntry(ex, pc, &image);
        if (fn == 0) { // leaf frame
            uint64_t ret = 0;
            if (!ex.ReadU64(c.gpr[R::RSP], ret)) break;
            c.rip = ret;
            c.gpr[R::RSP] += 8;
            continue;
        }
        UnwindOut u;
        if (!VirtualUnwind(ex, kUnwFlagEHandler, image, pc, fn, c, u)) break;
        if (u.frame < low || u.frame > high || (u.frame & 7)) {
            rec.flags |= kStackInvalid;
            ex.WriteU32(rec_va + 4, rec.flags);
            break;
        }
        if (u.handler == 0) continue;
        X64WriteContext(ex, uctx, c);
        uint8_t d[0x50]{};
        Put64(d, 0x00, pc);
        Put64(d, 0x08, image);
        Put64(d, 0x10, fn);
        Put64(d, 0x18, u.frame);
        Put64(d, 0x20, 0);
        Put64(d, 0x28, uctx);
        Put64(d, 0x30, u.handler);
        Put64(d, 0x38, u.handler_data);
        ex.WriteMem(dc, d, sizeof(d));
        const uint32_t disposition = static_cast<uint32_t>(ex.CallGuest(u.handler, {rec_va, u.frame, ctx_va, dc}));
        if (ex.GuestCallFailed()) return Outcome::Stopped;
        if (disposition == 0) { // ExceptionContinueExecution
            uint32_t flags = 0;
            ex.ReadU32(rec_va + 4, flags);
            if (flags & kNoncontinuable) {
                ex.StopRun(X64StopReason::UnhandledException, "handler " + Hex(u.handler) + " continued a noncontinuable exception (STATUS_NONCONTINUABLE_EXCEPTION)",
                           kX64StatusNoncontinuableException, rec.address);
                return Outcome::Stopped;
            }
            ++st.stats.seh_handled;
            if (TraceWants(st)) TraceHandler(st, "SEH handler " + Hex(u.handler) + " frame " + Hex(u.frame));
            return finish(Outcome::Handled);
        }
        // ContinueSearch; NestedException / CollidedUnwind are treated as ContinueSearch (see the header).
        if (disposition > 3) {
            ex.StopRun(X64StopReason::UnhandledException, "handler " + Hex(u.handler) + " returned disposition " + std::to_string(disposition) +
                                                              " (STATUS_INVALID_DISPOSITION)", kX64StatusInvalidDisposition, rec.address);
            return Outcome::Stopped;
        }
    }
    // 3. Top-level filter (the thread's outermost __except(UnhandledExceptionFilter(...)) on Windows).
    if (st.top_filter != 0) {
        const int32_t r = static_cast<int32_t>(ex.CallGuest(st.top_filter, {ptrs}));
        if (ex.GuestCallFailed()) return Outcome::Stopped;
        if (r == -1) {
            ++st.stats.filter_handled;
            if (TraceWants(st)) TraceHandler(st, "top-level filter " + Hex(st.top_filter));
            return finish(Outcome::Handled);
        }
        if (r == 1) { // EXCEPTION_EXECUTE_HANDLER: the process ends with the exception code
            if (TraceWants(st)) TraceHandler(st, "top-level filter " + Hex(st.top_filter));
            ex.RequestExit(rec.code);
            return Outcome::Exited;
        }
    }
    return finish(Outcome::Unhandled);
}

// Second chance: the run stops with the faulting context in the CPU.
void SecondChance(X64HybridExecutor& ex, X64ExceptionState& st, uint64_t rec_va, uint64_t ctx_va) {
    Record rec;
    ReadRecord(ex, rec_va, rec);
    X64CpuState c = ex.Cpu();
    X64ReadContext(ex, ctx_va, c);
    ex.Cpu() = c;
    ++st.stats.unhandled;
    TraceResolve(st, "unhandled", 0);
    char text[200];
    std::snprintf(text, sizeof(text), "unhandled exception 0x%08x at 0x%llx (second chance: no vectored, frame or top-level handler took it)",
                  rec.code, static_cast<unsigned long long>(rec.address));
    ex.StopRun(X64StopReason::UnhandledException, text, rec.code, rec.address);
}

void Resume(X64HybridExecutor& ex, X64ExceptionState& st, uint64_t ctx_va, const char* how) {
    X64CpuState c = ex.Cpu();
    X64ReadContext(ex, ctx_va, c);
    TraceResolve(st, how, c.rip);
    ex.ResumeGuest(c);
}

// RtlRestoreContext(ctx, rec): STATUS_UNWIND_CONSOLIDATE runs the callback in ExceptionInformation[0]
// (on the current stack, as RcConsolidateFrames does) and continues at the address it returns.
bool RestoreContext(X64HybridExecutor& ex, X64ExceptionState& st, uint64_t ctx_va, uint64_t rec_va) {
    X64CpuState c = ex.Cpu();
    if (!X64ReadContext(ex, ctx_va, c)) return false;
    if (rec_va) {
        Record rec;
        if (ReadRecord(ex, rec_va, rec) && rec.code == kX64StatusUnwindConsolidate && rec.nparams >= 1) {
            const uint64_t target = ex.CallGuest(rec.info[0], {rec_va});
            if (ex.GuestCallFailed()) return false;
            c.rip = target;
        }
    }
    TraceResolve(st, "RtlRestoreContext", c.rip);
    ex.ResumeGuest(c);
    return true;
}

// RtlUnwindEx: calls the termination handlers (UNW_FLAG_UHANDLER) of every frame from `start` up to
// target_frame, then resumes at target_ip in that frame with RAX = return_value. Never returns normally
// (false: a guest call stopped, or the stack is bad: the run is stopped).
bool UnwindTo(X64HybridExecutor& ex, X64ExceptionState& st, uint64_t target_frame, uint64_t target_ip, uint64_t rec_va,
              uint64_t return_value, X64CpuState start, uint64_t original_ctx_va) {
    uint64_t scratch = 0;
    Reserve(ex, 0x700, scratch);
    const uint64_t dc = scratch, cur_va = scratch + 0x80, own_rec = scratch + 0x80 + kContextSize;
    if (rec_va == 0) { // a STATUS_UNWIND record of its own
        Record r;
        r.code = kX64StatusUnwind;
        r.address = start.rip;
        uint8_t b[kRecordSize];
        BuildRecord(r, b);
        ex.WriteMem(own_rec, b, sizeof(b));
        rec_va = own_rec;
    }
    uint32_t flags = 0;
    ex.ReadU32(rec_va + 4, flags);
    flags |= kUnwinding;
    if (target_frame == 0) flags |= kExitUnwind;
    uint64_t low = 0, high = 0;
    StackLimits(ex, low, high);
    X64CpuState cur = start;
    uint64_t frame = 0;
    for (int frames = 0; frames < 4096; ++frames) {
        const uint64_t pc = cur.rip;
        if (InTrampolines(pc)) {
            const int depth = GuestCallSentinelDepth(pc);
            if (depth < 0 || depth >= ex.GuestCallDepth() || !CrossGuestCall(ex, st, depth, cur)) {
                ex.StopRun(X64StopReason::UnhandledException, "RtlUnwindEx: target frame " + Hex(target_frame) + " not found (reached " + Hex(pc) + ")",
                           kX64StatusBadStack, pc);
                return false;
            }
            continue;
        }
        uint64_t image = 0;
        const uint64_t fn = pc ? X64LookupFunctionEntry(ex, pc, &image) : 0;
        if (fn == 0) {
            if (pc == 0) break;
            uint64_t ret = 0;
            ex.ReadU64(cur.gpr[R::RSP], ret);
            cur.rip = ret;
            cur.gpr[R::RSP] += 8;
        } else {
            X64CpuState prev = cur;
            UnwindOut u;
            if (!VirtualUnwind(ex, kUnwFlagUHandler, image, pc, fn, prev, u)) break;
            frame = u.frame;
            if (frame < low || frame > high || (target_frame && frame > target_frame) || (frame & 7)) {
                ex.StopRun(X64StopReason::UnhandledException, "RtlUnwindEx: bad stack (frame " + Hex(frame) + ", target " + Hex(target_frame) + ")",
                           kX64StatusBadStack, pc);
                return false;
            }
            if (u.handler) {
                uint32_t f = flags;
                if (frame == target_frame) f |= kTargetUnwind;
                ex.WriteU32(rec_va + 4, f);
                cur.gpr[R::RAX] = return_value;
                X64WriteContext(ex, cur_va, cur);
                uint8_t d[0x50]{};
                Put64(d, 0x00, pc);
                Put64(d, 0x08, image);
                Put64(d, 0x10, fn);
                Put64(d, 0x18, frame);
                Put64(d, 0x20, target_ip);
                Put64(d, 0x28, cur_va);
                Put64(d, 0x30, u.handler);
                Put64(d, 0x38, u.handler_data);
                ex.WriteMem(dc, d, sizeof(d));
                const uint32_t disposition = static_cast<uint32_t>(ex.CallGuest(u.handler, {rec_va, frame, cur_va, dc}));
                if (ex.GuestCallFailed()) return false;
                if (disposition != 1 && disposition != 3) {
                    ex.StopRun(X64StopReason::UnhandledException, "unwind handler " + Hex(u.handler) + " returned disposition " + std::to_string(disposition),
                               kX64StatusInvalidDisposition, pc);
                    return false;
                }
                X64ReadContext(ex, cur_va, cur); // a termination handler may not change it, but read what Windows would use
            }
            if (frame != target_frame) cur = prev;
        }
        if (frame == target_frame && target_frame != 0) break;
        if (cur.gpr[R::RSP] >= high) break;
    }
    ex.WriteU32(rec_va + 4, flags);
    cur.gpr[R::RAX] = return_value;
    Record rec;
    ReadRecord(ex, rec_va, rec);
    if (rec.code != kX64StatusUnwindConsolidate) cur.rip = target_ip;
    ++st.stats.unwinds;
    const uint64_t ctx_out = original_ctx_va ? original_ctx_va : cur_va;
    X64WriteContext(ex, ctx_out, cur);
    if (TraceWants(st)) TraceHandler(st, "unwind to frame " + Hex(target_frame) + " ip " + Hex(target_ip));
    return RestoreContext(ex, st, ctx_out, rec_va);
}

// Context of the guest code that called the current shim (rip = return address, rsp past it).
X64CpuState CallerContext(X64HybridExecutor& ex) {
    X64CpuState c = ex.Cpu();
    uint64_t ret = 0;
    ex.ReadU64(c.gpr[R::RSP], ret);
    c.rip = ret;
    c.gpr[R::RSP] += 8;
    return c;
}

// RtlRaiseException / RaiseException: dispatch from the caller's context (no KiUserExceptionDispatcher,
// so no Wow64PrepareForException, as on Windows without a debugger).
bool RaiseFromShim(X64HybridExecutor& ex, X64ExceptionState& st, Record rec, uint64_t rec_va) {
    const X64CpuState caller = CallerContext(ex);
    uint64_t area = 0;
    Reserve(ex, kContextSize + kRecordSize + 0x40, area);
    const uint64_t ctx_va = area;
    if (rec_va == 0) {
        rec_va = area + kContextSize;
        uint8_t b[kRecordSize];
        BuildRecord(rec, b);
        ex.WriteMem(rec_va, b, sizeof(b));
    }
    X64WriteContext(ex, ctx_va, caller, kDispatchContextFlags);
    ++st.stats.raised;
    CountException(st, rec.code);
    TraceDeliver(ex, st, rec.code, rec.address, 0);
    ex.Cpu().gpr[R::RSP] = area - 8;
    const Outcome o = DispatchNative(ex, st, rec_va, ctx_va);
    if (o == Outcome::Stopped) return false;
    if (o == Outcome::Exited) return true;
    if (o == Outcome::Handled) {
        Resume(ex, st, ctx_va, "continue");
        return true;
    }
    SecondChance(ex, st, rec_va, ctx_va);
    return true;
}


// ---- C++ exceptions (vcruntime140 __CxxFrameHandler3 / _CxxThrowException) ----
// Model: the x64 MSVC EH tables (FuncInfo magic 0x19930520..22, RVAs from the image base) as Wine's msvcrt
// cxx_frame_handler reads them (dlls/msvcrt/except.c, cppexcept.h): the try level comes from the IP-to-state map
// unless the frame's UnwindHelp slot says otherwise (int[0] state, -2 = "use the IP"; int[1] highest level
// searched); a ControlPc inside a catch funclet works on the parent frame (*(frame + catchblock.frame)); a catch
// is entered by RtlUnwindEx(frame, ControlPc) with a STATUS_UNWIND_CONSOLIDATE record whose callback runs the
// funclet and returns the continuation address. Funclets get (RCX = funclet, RDX = establisher frame).

constexpr uint32_t kCxxException = 0xE06D7363, kCxxMagic6 = 0x19930520, kCxxMagic8 = 0x19930522;
constexpr uint32_t kStatusLongjump = 0x80000026;

struct CxxFunc {
    uint64_t va = 0;
    uint32_t magic = 0, unwind_count = 0, unwind_table = 0, try_count = 0, try_table = 0, ip_count = 0, ip_map = 0;
    int32_t unwind_help = 0;
    uint32_t flags = 0;
};
struct CxxTry {
    int32_t start = 0, end = 0, catch_level = 0;
    uint32_t count = 0, blocks = 0;
};
struct CxxCatchBlock {
    uint32_t flags = 0, type = 0;
    int32_t offset = 0;
    uint32_t handler = 0, frame = 0;
};

uint32_t U32(const X64HybridExecutor& ex, uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
int32_t I32(const X64HybridExecutor& ex, uint64_t va) { return static_cast<int32_t>(U32(ex, va)); }

bool ReadCxxFunc(const X64HybridExecutor& ex, uint64_t va, CxxFunc& f) {
    uint32_t w[10]{}; // FuncInfo: magic|bbt, maxState, pUnwindMap, nTryBlocks, pTryBlockMap, nIPMapEntries, pIPtoStateMap,
                      // dispUnwindHelp, pESTypeList (>= 0x19930521), EHFlags (>= 0x19930522)
    if (!ex.ReadMem(va, w, sizeof(w))) return false;
    f.va = va;
    f.magic = w[0] & 0x1FFFFFFFu;
    f.unwind_count = w[1]; f.unwind_table = w[2]; f.try_count = w[3]; f.try_table = w[4];
    f.ip_count = w[5]; f.ip_map = w[6]; f.unwind_help = static_cast<int32_t>(w[7]);
    f.flags = f.magic >= kCxxMagic8 ? w[9] : 0;
    return f.magic >= kCxxMagic6 && f.magic <= kCxxMagic8;
}
CxxTry ReadTry(const X64HybridExecutor& ex, uint64_t image, const CxxFunc& f, uint32_t i) {
    const uint64_t p = image + f.try_table + 20ull * i;
    return {I32(ex, p), I32(ex, p + 4), I32(ex, p + 8), U32(ex, p + 12), U32(ex, p + 16)};
}
CxxCatchBlock ReadCatch(const X64HybridExecutor& ex, uint64_t image, const CxxTry& t, uint32_t i) {
    const uint64_t p = image + t.blocks + 20ull * i;
    return {U32(ex, p), U32(ex, p + 4), I32(ex, p + 8), U32(ex, p + 12), U32(ex, p + 16)};
}
int CxxIpToState(const X64HybridExecutor& ex, uint64_t image, const CxxFunc& f, uint64_t pc) {
    uint32_t i = 0;
    for (; i < f.ip_count; ++i) if (image + U32(ex, image + f.ip_map + 8ull * i) > pc) break;
    return i ? I32(ex, image + f.ip_map + 8ull * (i - 1) + 4) : -1;
}

// Runs the unwind funclets from the frame's current level down to last_level (exclusive); stores the result in UnwindHelp.
bool CxxLocalUnwind(X64HybridExecutor& ex, uint64_t frame, uint64_t image, uint64_t pc, const CxxFunc& f, int last_level) {
    const uint64_t help = frame + static_cast<int64_t>(f.unwind_help);
    int level = I32(ex, help);
    if (level == -2) level = CxxIpToState(ex, image, f, pc);
    while (level > last_level) {
        if (level < 0 || static_cast<uint32_t>(level) >= f.unwind_count) {
            ex.StopRun(X64StopReason::UnhandledException, "C++ EH: invalid unwind level " + std::to_string(level) + " (std::terminate)", kCxxException, pc);
            return false;
        }
        const uint64_t entry = image + f.unwind_table + 8ull * static_cast<uint32_t>(level);
        if (const uint32_t h = U32(ex, entry + 4)) {
            ex.CallGuest(image + h, {image + h, frame});
            if (ex.GuestCallFailed()) return false;
        }
        level = I32(ex, entry);
    }
    ex.WriteU32(help, static_cast<uint32_t>(level));
    return true;
}

// this-pointer of a base class (PMD {mdisp, pdisp, vdisp}).
uint64_t CxxThisPointer(const X64HybridExecutor& ex, uint64_t type, uint64_t object) {
    if (!object) return 0;
    const int32_t mdisp = I32(ex, type + 8), pdisp = I32(ex, type + 12), vdisp = I32(ex, type + 16);
    if (pdisp >= 0) {
        object += static_cast<int64_t>(pdisp);
        uint64_t vbtable = 0;
        ex.ReadU64(object, vbtable);
        object += static_cast<int64_t>(I32(ex, vbtable + static_cast<int64_t>(vdisp)));
    }
    return object + static_cast<int64_t>(mdisp);
}

// CatchableType matching the catch block's type (ThrowInfo {attributes, pmfnUnwind, pForwardCompat,
// pCatchableTypeArray}; CatchableType {properties, pType, PMD, size, copyFunction}); 0 if none.
uint64_t CxxCaughtType(const X64HybridExecutor& ex, uint64_t throw_info, uint64_t exc_base, uint64_t catch_ti, uint32_t catch_flags) {
    const uint64_t table = exc_base + U32(ex, throw_info + 12);
    const uint32_t count = U32(ex, table);
    const uint32_t attributes = U32(ex, throw_info);
    const std::string want = catch_ti ? ex.ReadCString(catch_ti + 16, 1024) : std::string();
    for (uint32_t i = 0; i < count && i < 256; ++i) {
        const uint64_t type = exc_base + U32(ex, table + 4 + 4ull * i);
        if (!catch_ti) return type; // catch(...)
        const uint64_t ti = exc_base + U32(ex, type + 4);
        if (ti != catch_ti && ex.ReadCString(ti + 16, 1024) != want) continue;
        if ((attributes & 1) && !(catch_flags & 1)) continue; // const
        if ((attributes & 2) && !(catch_flags & 2)) continue; // volatile
        return type;
    }
    return 0;
}

// Copies the thrown object into the catch variable (reference, simple type or copy constructor).
bool CxxCopyException(X64HybridExecutor& ex, uint64_t object, uint64_t dest, uint32_t catch_flags, uint64_t type, uint64_t exc_base) {
    const uint32_t props = U32(ex, type), size = U32(ex, type + 20), copy = U32(ex, type + 24);
    if (catch_flags & 8) return ex.WriteU64(dest, CxxThisPointer(ex, type, object)); // by reference
    std::vector<uint8_t> buf(size);
    if (props & 1) { // simple type: a bit copy; a pointer is adjusted to the base
        if (!ex.ReadMem(object, buf.data(), size) || !ex.WriteMem(dest, buf.data(), size)) return false;
        if (size == 8) {
            uint64_t p = 0;
            ex.ReadU64(dest, p);
            ex.WriteU64(dest, CxxThisPointer(ex, type, p));
        }
        return true;
    }
    const uint64_t src = CxxThisPointer(ex, type, object);
    if (copy) {
        if (props & 4) ex.CallGuest(exc_base + copy, {dest, src, 1});
        else ex.CallGuest(exc_base + copy, {dest, src});
        return !ex.GuestCallFailed();
    }
    return ex.ReadMem(src, buf.data(), size) && ex.WriteMem(dest, buf.data(), size);
}

uint64_t ImageContaining(const X64HybridExecutor& ex, uint64_t va) {
    std::vector<uint64_t> bases = ex.LoaderModuleBases();
    bases.insert(bases.begin(), ex.ImageBase());
    for (uint64_t b : bases) {
        uint32_t lfanew = 0, size = 0;
        if (!b || va < b || !ex.ReadU32(b + 0x3C, lfanew) || !ex.ReadU32(b + lfanew + 0x18 + 56, size)) continue;
        if (va - b < size) return b;
    }
    return 0;
}

void CxxSetCurrent(X64HybridExecutor& ex, X64ExceptionState& st) {
    auto& t = st.Local();
    if (!t.current_cell) t.current_cell = ex.HeapAlloc(16, true);
    if (!t.current_cell) return;
    ex.WriteU64(t.current_cell, t.catches.empty() ? 0 : t.catches.back().rec_va);
    ex.WriteU64(t.current_cell + 8, t.catches.empty() ? 0 : t.catches.back().ctx_va);
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Public helpers

bool X64WriteContext(X64HybridExecutor& ex, uint64_t ctx_va, const X64CpuState& cpu, uint32_t flags) {
    uint8_t b[kContextSize];
    BuildContext(cpu, flags, b);
    return ex.WriteMem(ctx_va, b, sizeof(b));
}

bool X64ReadContext(const X64HybridExecutor& ex, uint64_t ctx_va, X64CpuState& cpu) {
    uint8_t b[kContextSize];
    if (!ex.ReadMem(ctx_va, b, sizeof(b))) return false;
    ApplyContext(b, cpu);
    return true;
}

uint32_t X64GetThreadContext(X64HybridExecutor& ex, X64Thread& t, uint64_t ctx_va, const X64DebugRegisters& dr) {
    constexpr uint32_t kAvStatus = 0xC0000005, kUnsuccessful = 0xC0000001;
    uint8_t b[kContextSize];
    if (!ex.ReadMem(ctx_va, b, sizeof(b))) return kAvStatus;
    if (t.state == X64Thread::State::Finished) return kUnsuccessful;
    const bool self = &t == &ex.CurrentThread();
    X64CpuState c = self ? CallerContext(ex) : t.cpu;
    uint8_t full[kContextSize];
    BuildContext(c, 0, full);
    const uint32_t flags = Get32(b, 0x30);
    auto has = [flags](uint32_t mask) { return (flags & (kContextAmd64 | mask)) == (kContextAmd64 | mask); };
    auto copy = [&](uint32_t off, uint32_t n) { std::memcpy(b + off, full + off, n); };
    if (has(kContextControl)) {
        copy(0x34, 4);                 // MxCsr
        copy(0x38, 2);                 // SegCs
        copy(0x42, 2);                 // SegSs
        copy(0x44, 4);                 // EFlags
        copy(0x98, 8);                 // Rsp
        copy(0xF8, 8);                 // Rip
    }
    if (has(kContextInteger)) {
        copy(0x78, 0x20);              // Rax Rcx Rdx Rbx
        copy(0xA0, 0x58);              // Rbp .. R15 (Rsp, at 0x98, belongs to CONTROL)
    }
    if (has(kContextSegments)) copy(0x3A, 8); // SegDs SegEs SegFs SegGs
    if (has(kContextFloatingPoint)) {
        copy(0x34, 4);                 // MxCsr
        copy(0x100, 0x20);             // FltSave header (FCW, MXCSR, MXCSR_MASK)
        copy(0x1A0, 0x100);            // Xmm0..Xmm15
    }
    if (has(kContextDebugRegisters)) {
        for (int i = 0; i < 4; ++i) Put64(b, 0x48 + 8 * i, dr.dr[i]);
        Put64(b, 0x68, dr.dr[4]);
        Put64(b, 0x70, dr.dr[5]);
    }
    return ex.WriteMem(ctx_va, b, sizeof(b)) ? 0 : kAvStatus;
}

uint32_t X64SetThreadContext(X64HybridExecutor& ex, X64Thread& t, uint64_t ctx_va, X64DebugRegisters& dr, uint64_t ret_value) {
    constexpr uint32_t kAvStatus = 0xC0000005, kUnsuccessful = 0xC0000001;
    uint8_t b[kContextSize];
    if (!ex.ReadMem(ctx_va, b, sizeof(b))) return kAvStatus;
    if (t.state == X64Thread::State::Finished) return kUnsuccessful;
    const uint32_t flags = Get32(b, 0x30);
    auto has = [flags](uint32_t mask) { return (flags & (kContextAmd64 | mask)) == (kContextAmd64 | mask); };
    const bool self = &t == &ex.CurrentThread();
    X64CpuState c = self ? CallerContext(ex) : t.cpu;
    // ApplyContext reads its sections from the flags; keep only the ones whose whole mask is set.
    uint32_t eff = 0;
    if (has(kContextControl)) eff |= kContextControl;
    if (has(kContextInteger)) eff |= kContextInteger;
    if (has(kContextFloatingPoint)) eff |= kContextFloatingPoint;
    Put32(b, 0x30, eff);
    ApplyContext(b, c);
    if (has(kContextDebugRegisters)) {
        for (int i = 0; i < 4; ++i) dr.dr[i] = Get64(b, 0x48 + 8 * i);
        dr.dr[4] = Get64(b, 0x68);
        dr.dr[5] = Get64(b, 0x70);
    }
    if (!self) { // a parked thread: its saved CPU is what it resumes with
        if (eff & (kContextControl | kContextInteger | kContextFloatingPoint)) {
            const X64CpuState keep = t.cpu;
            t.cpu = c;
            if (!(eff & kContextControl)) { t.cpu.rip = keep.rip; t.cpu.gpr[R::RSP] = keep.gpr[R::RSP]; t.cpu.rflags = keep.rflags; }
        }
        return 0;
    }
    if (eff & kContextControl) { // the caller continues at the new Rip / Rsp, like NtContinue
        c.gpr[R::RAX] = (eff & kContextInteger) ? c.gpr[R::RAX] : ret_value;
        ex.ResumeGuest(c);
        return 0;
    }
    // No control transfer: write the registers back into the live state, still returning to the shim's caller.
    X64CpuState& live = ex.Cpu();
    if (eff & kContextInteger) {
        for (int r = 0; r < 16; ++r) {
            if (r != R::RSP && r != R::RAX) live.gpr[r] = c.gpr[r];
        }
    }
    if (eff & kContextFloatingPoint) {
        live.mxcsr = c.mxcsr;
        for (int x = 0; x < 16; ++x) std::memcpy(live.ymm[x], c.ymm[x], 16);
    }
    return 0;
}

uint64_t X64LookupFunctionEntry(const X64HybridExecutor& ex, uint64_t pc, uint64_t* image_base) {
    X64ExceptionState* st = ex.ExceptionState();
    auto search = [&](uint64_t table, uint32_t count, uint64_t base) -> uint64_t {
        if (pc < base) return 0;
        const uint64_t rva = pc - base;
        if (rva >> 32) return 0;
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            uint32_t b = 0, e = 0;
            ex.ReadU32(table + 12ull * mid, b);
            ex.ReadU32(table + 12ull * mid + 4, e);
            if (rva < b) hi = mid;
            else if (rva >= e) lo = mid + 1;
            else return table + 12ull * mid;
        }
        return 0;
    };
    const uint64_t image = ex.ImageBase();
    if (image != 0 && pc >= image) {
        uint64_t pdata = 0;
        uint32_t count = 0;
        if (st && st->pdata_image == image) {
            pdata = st->pdata_va;
            count = st->pdata_count;
        } else {
            uint32_t pe = 0, rva = 0, size = 0, size_of_image = 0;
            if (ex.ReadU32(image + 0x3C, pe) && ex.ReadU32(image + pe + 0x18 + 56, size_of_image) && ex.ReadU32(image + pe + 0xA0, rva) &&
                ex.ReadU32(image + pe + 0xA4, size) && rva != 0) {
                pdata = image + rva;
                count = size / 12;
            }
            if (st) {
                st->pdata_image = image;
                st->pdata_va = pdata;
                st->pdata_count = count;
            }
        }
        if (pdata) {
            if (const uint64_t fn = search(pdata, count, image)) {
                if (image_base) *image_base = image;
                return fn;
            }
        }
    }
    if (st) {
        for (const auto& t : st->tables) {
            if (const uint64_t fn = search(t.table, t.count, t.base)) {
                if (image_base) *image_base = t.base;
                return fn;
            }
        }
    }
    return 0;
}

void SetX64ExceptionTrace(X64HybridExecutor& ex, bool on, size_t cap, bool print) {
    if (X64ExceptionState* st = ex.ExceptionState()) {
        st->trace_on = on;
        st->trace_cap = cap;
        st->trace_print = print;
    }
}

std::vector<X64ExceptionTraceEntry> X64ExceptionTrace(const X64HybridExecutor& ex) {
    const X64ExceptionState* st = ex.ExceptionState();
    return st ? st->trace : std::vector<X64ExceptionTraceEntry>{};
}

X64ExceptionStats X64ExceptionCounters(const X64HybridExecutor& ex) {
    const X64ExceptionState* st = ex.ExceptionState();
    return st ? st->stats : X64ExceptionStats{};
}

const char* const* X64ExceptionExports(const char* module) {
    static const char* const kNtdll[] = {"KiUserExceptionDispatcher", "RtlAddVectoredExceptionHandler", "RtlRemoveVectoredExceptionHandler",
                                         "RtlAddVectoredContinueHandler", "RtlRemoveVectoredContinueHandler", "RtlRaiseException",
                                         "RtlCaptureContext", "RtlRestoreContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind",
                                         "RtlUnwindEx", "RtlUnwind", "RtlAddFunctionTable", "RtlDeleteFunctionTable",
                                         "__C_specific_handler", nullptr};
    static const char* const kKernel[] = {"AddVectoredExceptionHandler", "RemoveVectoredExceptionHandler", "AddVectoredContinueHandler",
                                          "RemoveVectoredContinueHandler", "RaiseException", "SetUnhandledExceptionFilter",
                                          "UnhandledExceptionFilter", "RtlCaptureContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind",
                                          "RtlUnwindEx", nullptr};
    static const char* const kVcruntime[] = {"__C_specific_handler", "__CxxFrameHandler3", "_CxxThrowException",
                                             "__current_exception", "__current_exception_context", nullptr};
    const std::string m = module;
    if (m == "ntdll.dll") return kNtdll;
    if (m == "kernel32.dll" || m == "kernelbase.dll") return kKernel;
    if (m == "vcruntime140.dll") return kVcruntime;
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Executor members

void X64HybridExecutor::ResetExceptions() {
    if (!exc_) return;
    X64ExceptionState& st = *exc_;
    st.ki_va = 0;
    st.veh.clear();
    st.vch.clear();
    st.top_filter = 0;
    st.tables.clear();
    st.pdata_image = st.pdata_va = 0;
    st.pdata_count = 0;
    st.per_thread.clear();
}

bool X64HybridExecutor::DeliverException(const X64CpuException& e) {
    X64ExceptionState* st = exc_.get();
    if (!st || !st->installed) return false;
    Record rec;
    rec.code = e.code;
    rec.address = e.address;
    rec.nparams = e.nparams;
    rec.info[0] = e.params[0];
    rec.info[1] = e.params[1];
    X64CpuState ctx = T().cpu;
    ctx.rip = e.context_rip;
    X64CpuState entry;
    if (!BuildDispatchFrame(*this, *st, rec, ctx, entry)) return false;
    // The game rarely survives one of its own: say where, while the registers are the fault's (the first few; a guest may probe memory).
    if (e.code == 0xC0000005u && st->access_reports < 8) {
        ++st->access_reports;
        const X64CpuState& c = T().cpu;
        std::fprintf(stderr, "[x64] access violation in thread 0x%x at 0x%llx: %s 0x%llx\n[x64]  ", T().id, (unsigned long long)e.address,
                     e.params[0] == 1 ? "write" : e.params[0] == 8 ? "execute" : "read", (unsigned long long)e.params[1]);
        static const char* const kRegs[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %s=%llx", kRegs[i], (unsigned long long)c.gpr[i]);
        std::fprintf(stderr, "\n[x64]   code addresses on the stack:");
        int shown = 0;
        for (uint64_t a = c.gpr[X64CpuState::RSP], n = 0; n < 512 && shown < 24; ++n, a += 8) {
            uint64_t v = 0;
            if (!ReadU64(a, v)) break;
            if ((v >= image_base_ && v < image_base_ + image_size_) || (v >> 40) == 0x7F) { std::fprintf(stderr, " %llx", (unsigned long long)v); ++shown; }
        }
        std::fprintf(stderr, "\n");
    }
    ++st->stats.delivered;
    CountException(*st, e.code);
    uint64_t hook = 0;
    if (st->trace_on) ReadU64(Wow64PrepareForExceptionSlot(), hook); // only the log names it
    TraceDeliver(*this, *st, e.code, e.address, hook);
    // The first seven instructions of KiUserExceptionDispatcher, up to `call rax` with a hook in place, as long as its
    // bytes are ours: a protection that runs one instruction per exception comes through here thousands of times a second.
    // Only with concurrent threads, where no event depends on the exact step.
    static constexpr uint8_t kHead[4] = {0xFC, 0x48, 0x8B, 0x05};
    static constexpr uint8_t kTail[18] = {0x48, 0x85, 0xC0, 0x74, 0x0D, 0x48, 0x89, 0xE2, 0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x04, 0x00, 0x00, 0xFF, 0xD0};
    if (uint8_t b[26]; concurrent_ && rip_history_.empty() && ReadMem(entry.rip, b, sizeof b) && !std::memcmp(b, kHead, 4) && !std::memcmp(b + 8, kTail, 18)) {
        int32_t disp;
        std::memcpy(&disp, b + 4, 4);
        uint64_t to = 0;
        const uint64_t rsp = entry.gpr[R::RSP], ret = entry.rip + sizeof b;
        if (ReadU64(entry.rip + 8 + static_cast<uint64_t>(static_cast<int64_t>(disp)), to) && to && WriteMem(rsp - 8, &ret, 8)) {
            entry.gpr[R::RAX] = to;
            entry.gpr[R::RDX] = rsp;
            entry.gpr[R::RCX] = rsp + kRecordOffset;
            entry.gpr[R::RSP] = rsp - 8;
            entry.rflags &= ~uint64_t{0x8D5}; // test rax, rax
            if (to >> 63) entry.rflags |= 0x80;
            if (!(__builtin_popcountll(to & 0xFF) & 1)) entry.rflags |= 0x04;
            T().prev_rip = ret - 2;
            entry.rip = to;
        }
    }
    T().cpu = entry;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Shims

void RegisterX64ExceptionShims(X64HybridExecutor& ex) {
    using E = X64HybridExecutor;
    std::shared_ptr<X64ExceptionState> holder;
    if (!ex.ExceptionState()) {
        holder = std::make_shared<X64ExceptionState>();
        ex.InstallExceptionState(holder);
    }
    X64ExceptionState* st = ex.ExceptionState();
    st->installed = true;
    st->owner = &ex;
    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; };
    // Per-trap traffic stays out of the import log (diagnostics: SetX64ExceptionTrace / X64ExceptionCounters).
    ex.SetQuietImport("ntdll.dll", "KiUserExceptionDispatcher");
    ex.SetQuietSyscall("NtContinue");

    // The dispatch step of KiUserExceptionDispatcher (after the Wow64PrepareForException call), entered with
    // rcx = ExceptionRecord, rdx = Context: RtlDispatchException, then NtContinue or the second chance.
    ex.RegisterImport("ntdll.dll!KiUserExceptionDispatcher", [st](X64CpuState& cpu, E& e) {
        const uint64_t rec_va = cpu.gpr[R::RCX], ctx_va = cpu.gpr[R::RDX];
        const Outcome o = DispatchNative(e, *st, rec_va, ctx_va);
        if (o == Outcome::Stopped) return !e.GuestCallFailed();
        if (o == Outcome::Exited) return true;
        if (o == Outcome::Handled) {
            Resume(e, *st, ctx_va, "NtContinue");
            return true;
        }
        SecondChance(e, *st, rec_va, ctx_va);
        return true;
    });

    // NtContinue(Context, TestAlert): the whole CPU state from the CONTEXT (per its ContextFlags).
    ex.RegisterSyscall("NtContinue", [st](E& e) -> uint32_t {
        ++st->stats.nt_continue;
        X64CpuState c = e.Cpu();
        if (!X64ReadContext(e, e.SyscallArg(0), c)) return kX64StatusAccessViolation;
        TraceResolve(*st, "NtContinue", c.rip);
        e.ResumeGuest(c);
        return 0;
    });
    // NtRaiseException(ExceptionRecord, Context, FirstChance): first chance goes through
    // KiUserExceptionDispatcher like a fault; second chance ends the run.
    ex.RegisterSyscall("NtRaiseException", [st](E& e) -> uint32_t {
        const uint64_t rec_va = e.SyscallArg(0), ctx_va = e.SyscallArg(1);
        Record rec;
        X64CpuState c = e.Cpu();
        if (!ReadRecord(e, rec_va, rec) || !X64ReadContext(e, ctx_va, c)) return kX64StatusAccessViolation;
        if ((e.SyscallArg(2) & 0xFF) == 0) {
            SecondChance(e, *st, rec_va, ctx_va);
            return 0;
        }
        X64CpuState entry;
        if (!BuildDispatchFrame(e, *st, rec, c, entry)) {
            e.StopRun(X64StopReason::UnhandledException, "NtRaiseException: no stack for the exception frame", rec.code, rec.address);
            return 0;
        }
        ++st->stats.delivered;
        CountException(*st, rec.code);
        TraceDeliver(e, *st, rec.code, rec.address, 0);
        e.ResumeGuest(entry);
        return 0;
    });

    // ---- vectored handlers ----
    auto add_vectored = [st](E& e, std::vector<X64ExceptionState::Vectored>& list, uint64_t first, uint64_t handler) -> uint64_t {
        const uint64_t entry = e.HeapAlloc(0x20, true);
        if (entry == 0) return 0;
        e.WriteU64(entry + 0x18, handler);
        X64ExceptionState::Vectored v{entry, handler};
        if (first) list.insert(list.begin(), v);
        else list.push_back(v);
        (void)st;
        return entry;
    };
    auto remove_vectored = [](E& e, std::vector<X64ExceptionState::Vectored>& list, uint64_t entry) -> uint64_t {
        auto it = std::find_if(list.begin(), list.end(), [&](const X64ExceptionState::Vectored& v) { return v.entry == entry; });
        if (it == list.end()) return 0;
        list.erase(it);
        e.HeapFree(entry);
        return 1;
    };
    for (const char* name : {"RtlAddVectoredExceptionHandler", "AddVectoredExceptionHandler"}) {
        ex.RegisterImport(name, [st, add_vectored, ret](X64CpuState& cpu, E& e) {
            ret(cpu, add_vectored(e, st->veh, e.Arg(0), e.Arg(1)));
            return true;
        });
    }
    for (const char* name : {"RtlAddVectoredContinueHandler", "AddVectoredContinueHandler"}) {
        ex.RegisterImport(name, [st, add_vectored, ret](X64CpuState& cpu, E& e) {
            ret(cpu, add_vectored(e, st->vch, e.Arg(0), e.Arg(1)));
            return true;
        });
    }
    for (const char* name : {"RtlRemoveVectoredExceptionHandler", "RemoveVectoredExceptionHandler"}) {
        ex.RegisterImport(name, [st, remove_vectored, ret](X64CpuState& cpu, E& e) {
            ret(cpu, remove_vectored(e, st->veh, e.Arg(0)));
            return true;
        });
    }
    for (const char* name : {"RtlRemoveVectoredContinueHandler", "RemoveVectoredContinueHandler"}) {
        ex.RegisterImport(name, [st, remove_vectored, ret](X64CpuState& cpu, E& e) {
            ret(cpu, remove_vectored(e, st->vch, e.Arg(0)));
            return true;
        });
    }

    // ---- raising ----
    // RtlRaiseException(ExceptionRecord): ExceptionAddress = the caller's return address (Windows unwinds one
    // frame from RtlRaiseException's own context), dispatched from the caller's context.
    ex.RegisterImport("RtlRaiseException", [st](X64CpuState& cpu, E& e) {
        const uint64_t rec_va = e.Arg(0);
        Record rec;
        if (!ReadRecord(e, rec_va, rec)) return false;
        uint64_t ra = 0;
        e.ReadU64(cpu.gpr[R::RSP], ra);
        rec.address = ra;
        e.WriteU64(rec_va + 0x10, ra);
        return RaiseFromShim(e, *st, rec, rec_va);
    });
    // RaiseException(code, flags, nargs, args): flags keep only EXCEPTION_NONCONTINUABLE; at most 15 arguments.
    // ExceptionAddress is the caller's return address (on Windows an address inside KERNELBASE!RaiseException).
    ex.RegisterImport("RaiseException", [st](X64CpuState& cpu, E& e) {
        Record rec;
        rec.code = static_cast<uint32_t>(e.Arg(0));
        rec.flags = static_cast<uint32_t>(e.Arg(1)) & kNoncontinuable;
        const uint64_t args = e.Arg(3);
        rec.nparams = args ? std::min<uint32_t>(static_cast<uint32_t>(e.Arg(2)), 15) : 0;
        for (uint32_t k = 0; k < rec.nparams; ++k) e.ReadU64(args + 8ull * k, rec.info[k]);
        e.ReadU64(cpu.gpr[R::RSP], rec.address);
        return RaiseFromShim(e, *st, rec, 0);
    });

    // ---- context ----
    // RtlCaptureContext(Context): the caller's state after the call returns (Rip = return address, Rsp past it).
    ex.RegisterImport("RtlCaptureContext", [](X64CpuState&, E& e) {
        return X64WriteContext(e, e.Arg(0), CallerContext(e), kContextAmd64 | kContextControl | kContextInteger | kContextSegments | kContextFloatingPoint);
    });
    ex.RegisterImport("RtlRestoreContext", [st](X64CpuState&, E& e) {
        return RestoreContext(e, *st, e.Arg(0), e.Arg(1)) || e.GuestCallFailed();
    });

    // ---- unwinding ----
    // RtlLookupFunctionEntry(ControlPc, PDWORD64 ImageBase, HistoryTable)
    ex.RegisterImport("RtlLookupFunctionEntry", [ret](X64CpuState& cpu, E& e) {
        uint64_t base = 0;
        const uint64_t fn = X64LookupFunctionEntry(e, e.Arg(0), &base);
        if (e.Arg(1)) e.WriteU64(e.Arg(1), fn ? base : 0);
        ret(cpu, fn);
        return true;
    });
    // RtlVirtualUnwind(HandlerType, ImageBase, ControlPc, FunctionEntry, ContextRecord, HandlerData*,
    //                  EstablisherFrame*, KNONVOLATILE_CONTEXT_POINTERS*)
    ex.RegisterImport("RtlVirtualUnwind", [ret](X64CpuState& cpu, E& e) {
        const uint64_t ctx_va = e.Arg(4), data_p = e.Arg(5), frame_p = e.Arg(6), ptrs_p = e.Arg(7);
        X64CpuState c = e.Cpu();
        if (!X64ReadContext(e, ctx_va, c)) return false;
        uint64_t int_ptrs[16]{}, xmm_ptrs[16]{};
        UnwindOut u;
        if (!VirtualUnwind(e, static_cast<uint32_t>(e.Arg(0)), e.Arg(1), e.Arg(2), e.Arg(3), c, u, int_ptrs, xmm_ptrs)) {
            ret(cpu, 0);
            return true;
        }
        // Write back only what unwinding changes (control, integer, XMM), keeping the caller's ContextFlags.
        uint8_t b[kContextSize];
        if (!e.ReadMem(ctx_va, b, sizeof(b))) return false;
        for (int r = 0; r < 16; ++r) Put64(b, 0x78 + 8 * r, c.gpr[r]);
        Put64(b, 0xF8, c.rip);
        for (int x = 0; x < 16; ++x) std::memcpy(b + 0x1A0 + 16 * x, c.ymm[x], 16);
        e.WriteMem(ctx_va, b, sizeof(b));
        if (data_p) e.WriteU64(data_p, u.handler_data);
        if (frame_p) e.WriteU64(frame_p, u.frame);
        if (ptrs_p) {
            for (int x = 0; x < 16; ++x) if (xmm_ptrs[x]) e.WriteU64(ptrs_p + 8ull * x, xmm_ptrs[x]);
            for (int r = 0; r < 16; ++r) if (int_ptrs[r]) e.WriteU64(ptrs_p + 0x80 + 8ull * r, int_ptrs[r]);
        }
        ret(cpu, u.handler);
        return true;
    });
    // RtlUnwindEx(TargetFrame, TargetIp, ExceptionRecord, ReturnValue, OriginalContext, HistoryTable)
    ex.RegisterImport("RtlUnwindEx", [st](X64CpuState&, E& e) {
        UnwindTo(e, *st, e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), CallerContext(e), e.Arg(4));
        return true; // resumed at the target, or stopped (StopRun / a failed guest call): DispatchImport reports it
    });
    // RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue)
    ex.RegisterImport("RtlUnwind", [st](X64CpuState&, E& e) {
        UnwindTo(e, *st, e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), CallerContext(e), 0);
        return true;
    });
    // RtlAddFunctionTable(FunctionTable, EntryCount, BaseAddress) / RtlDeleteFunctionTable(FunctionTable)
    ex.RegisterImport("RtlAddFunctionTable", [st, ret](X64CpuState& cpu, E& e) {
        st->tables.push_back({e.Arg(0), e.Arg(2), static_cast<uint32_t>(e.Arg(1))});
        ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("RtlDeleteFunctionTable", [st, ret](X64CpuState& cpu, E& e) {
        auto it = std::find_if(st->tables.begin(), st->tables.end(), [&](const X64ExceptionState::FunctionTable& t) { return t.table == e.Arg(0); });
        const bool found = it != st->tables.end();
        if (found) st->tables.erase(it);
        ret(cpu, found ? 1 : 0);
        return true;
    });

    // __C_specific_handler(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext): the language
    // handler of __try/__except/__finally (SCOPE_TABLE in HandlerData: Count, then {Begin, End, Handler, JumpTarget}).
    ex.RegisterImport("__C_specific_handler", [st, ret](X64CpuState& cpu, E& e) {
        const uint64_t rec_va = e.Arg(0), frame = e.Arg(1), ctx_va = e.Arg(2), dc = e.Arg(3);
        uint64_t control_pc = 0, image = 0, target_ip = 0, scope = 0;
        uint32_t scope_index = 0, count = 0, flags = 0;
        e.ReadU64(dc + 0x00, control_pc);
        e.ReadU64(dc + 0x08, image);
        e.ReadU64(dc + 0x20, target_ip);
        e.ReadU64(dc + 0x38, scope);
        e.ReadU32(dc + 0x48, scope_index);
        e.ReadU32(scope, count);
        e.ReadU32(rec_va + 4, flags);
        const uint64_t rel = control_pc - image;
        auto entry = [&](uint32_t i, uint32_t field) { uint32_t v = 0; e.ReadU32(scope + 4 + 16ull * i + 4 * field, v); return v; };
        if (flags & (kUnwinding | kExitUnwind)) {
            for (uint32_t i = scope_index; i < count; ++i) {
                const uint32_t b = entry(i, 0), en = entry(i, 1), handler = entry(i, 2), jump = entry(i, 3);
                if (rel < b || rel >= en) continue;
                if (jump != 0) continue; // __except blocks do not run on unwind
                if ((flags & kTargetUnwind) && target_ip - image >= b && target_ip - image < en) break;
                e.WriteU32(dc + 0x48, i + 1);
                e.CallGuest(image + handler, {1, frame}); // __finally(AbnormalTermination = TRUE, EstablisherFrame)
                if (e.GuestCallFailed()) return false;
            }
            ret(cpu, 1); // ExceptionContinueSearch
            return true;
        }
        for (uint32_t i = scope_index; i < count; ++i) {
            const uint32_t b = entry(i, 0), en = entry(i, 1), handler = entry(i, 2), jump = entry(i, 3);
            if (rel < b || rel >= en || jump == 0) continue;
            int32_t filter = 1; // EXCEPTION_EXECUTE_HANDLER as a constant filter
            if (handler != 1) {
                uint64_t ptrs = 0;
                const uint64_t old = Reserve(e, 0x20, ptrs);
                e.WriteU64(ptrs, rec_va);
                e.WriteU64(ptrs + 8, ctx_va);
                filter = static_cast<int32_t>(e.CallGuest(image + handler, {ptrs, frame}));
                if (e.GuestCallFailed()) return false;
                e.Cpu().gpr[R::RSP] = old;
            }
            if (filter < 0) { ret(cpu, 0); return true; } // EXCEPTION_CONTINUE_EXECUTION
            if (filter == 0) continue;                       // EXCEPTION_CONTINUE_SEARCH
            uint32_t code = 0;
            e.ReadU32(rec_va, code);
            // Into the __except block: unwind to its frame (never returns).
            UnwindTo(e, *st, frame, image + jump, rec_va, code, CallerContext(e), ctx_va);
            return true;
        }
        ret(cpu, 1);
        return true;
    });


    // ---- C++ exceptions (vcruntime140) ----
    // _CxxThrowException(object, ThrowInfo): RaiseException(0xE06D7363, EXCEPTION_NONCONTINUABLE, 4,
    // {0x19930520, object, ThrowInfo, image base of the ThrowInfo}); (NULL, NULL) is `throw;`.
    ex.RegisterImport("_CxxThrowException", [st](X64CpuState& cpu, E& e) {
        Record rec;
        rec.code = kCxxException;
        rec.flags = kNoncontinuable;
        rec.nparams = 4;
        const uint64_t object = e.Arg(0), info = e.Arg(1);
        rec.info[0] = (info && (U32(e, info) & 8)) ? 0x01994000u : kCxxMagic6; // TI_IsPure: the pure-MSIL magic
        rec.info[1] = object;
        rec.info[2] = info;
        rec.info[3] = info ? ImageContaining(e, info) : 0;
        e.ReadU64(cpu.gpr[R::RSP], rec.address);
        return RaiseFromShim(e, *st, rec, 0);
    });
    // __current_exception / __current_exception_context: the per-thread cells the catch block being run fills
    // (they supersede the plain cells of x64_shims_vcruntime_rtti.cpp, registered earlier).
    ex.RegisterImport("__current_exception", [st, ret](X64CpuState& cpu, E& e) {
        if (!st->Local().current_cell) CxxSetCurrent(e, *st);
        ret(cpu, st->Local().current_cell);
        return true;
    });
    ex.RegisterImport("__current_exception_context", [st, ret](X64CpuState& cpu, E& e) {
        if (!st->Local().current_cell) CxxSetCurrent(e, *st);
        ret(cpu, st->Local().current_cell ? st->Local().current_cell + 8 : 0);
        return true;
    });

    // Consolidation callback (RtlRestoreContext, after the unwind to the catching frame): runs the catch funclet
    // and returns where execution continues. Record: [1] frame, [2] FuncInfo, [3] try start level, [5] funclet,
    // [6] exception record, [7] its context, [9] the unwound CONTEXT of the catching frame.
    st->cxx_catch_block = ex.AddImportTrampoline("vcruntime140.dll", "__CxxCallCatchBlock");
    ex.RegisterImport("__CxxCallCatchBlock", [st, ret](X64CpuState& cpu, E& e) {
        Record rec;
        if (!ReadRecord(e, e.Arg(0), rec) || rec.nparams < 11) return false;
        const uint64_t frame = rec.info[1], handler = rec.info[5], exc_rec = rec.info[6];
        CxxFunc f;
        if (!ReadCxxFunc(e, rec.info[2], f)) return false;
        Record thrown;
        ReadRecord(e, exc_rec, thrown);
        auto& t = st->Local();
        t.catches.push_back({exc_rec, rec.info[7], thrown.info[1]});
        CxxSetCurrent(e, *st);
        struct Pop { // also when an unwind (GuestResume) leaves the catch block through this frame
            X64ExceptionState& st; X64HybridExecutor& e; size_t depth;
            ~Pop() { auto& c = st.Local().catches; if (c.size() >= depth) c.resize(depth - 1); CxxSetCurrent(e, st); }
        } pop{*st, e, t.catches.size()};
        uint64_t target = 0;
        {
            // The funclet's caller, for a stack walk from inside it, is the catching frame (as RcConsolidateFrames).
            DispatchScope scope(*st, e.GuestCallDepth(), rec.info[9], e.Arg(0));
            target = e.CallGuest(handler, {handler, frame, 0x100});
        }
        if (e.GuestCallFailed()) return false;
        // The catch block ended normally: destroy the object unless an enclosing catch still owns it (`throw;`
        // caught again inside this catch block).
        bool owned = false;
        for (size_t k = 0; k + 1 < st->Local().catches.size(); ++k) owned |= st->Local().catches[k].object == thrown.info[1];
        if (!owned && thrown.code == kCxxException && thrown.info[2] && thrown.info[1]) {
            if (const uint32_t dtor = U32(e, thrown.info[2] + 4)) {
                e.CallGuest(thrown.info[3] + dtor, {thrown.info[1]});
                if (e.GuestCallFailed()) return false;
            }
        }
        e.WriteU32(frame + static_cast<int64_t>(f.unwind_help), static_cast<uint32_t>(-2));
        e.WriteU32(frame + static_cast<int64_t>(f.unwind_help) + 4, static_cast<uint32_t>(-1));
        ret(cpu, target);
        return true;
    });

    // __CxxFrameHandler3(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext); HandlerData = RVA of FuncInfo.
    ex.RegisterImport("__CxxFrameHandler3", [st, ret](X64CpuState& cpu, E& e) {
        const uint64_t rec_va = e.Arg(0), frame = e.Arg(1), ctx_va = e.Arg(2), dc = e.Arg(3);
        uint64_t pc = 0, image = 0, fn_entry = 0, handler_data = 0;
        e.ReadU64(dc + 0x00, pc);
        e.ReadU64(dc + 0x08, image);
        e.ReadU64(dc + 0x10, fn_entry);
        e.ReadU64(dc + 0x38, handler_data);
        ret(cpu, 1); // ExceptionContinueSearch unless a catch is entered (which never returns here)
        CxxFunc f;
        if (!ReadCxxFunc(e, image + U32(e, handler_data), f)) return true;
        Record rec;
        if (!ReadRecord(e, rec_va, rec)) return true;
        const bool consolidate = rec.code == kX64StatusUnwindConsolidate && rec.nparams >= 11 && rec.info[0] == st->cxx_catch_block;
        if (f.magic >= kCxxMagic8 && (f.flags & 1) && rec.code != kCxxException && !consolidate && rec.code != kStatusLongjump)
            return true; // /EHs: only C++ exceptions
        int level = CxxIpToState(e, image, f, pc);
        // Inside a catch funclet: work on the parent frame.
        uint64_t orig_frame = frame;
        int unwind_level = -1;
        const uint64_t throw_func = fn_entry ? image + U32(e, fn_entry) : 0;
        for (uint32_t i = f.try_count; i > 0; --i) {
            const CxxTry tb = ReadTry(e, image, f, i - 1);
            if (!(level > tb.end && level <= tb.catch_level)) continue;
            for (uint32_t j = 0; j < tb.count; ++j) {
                const CxxCatchBlock cb = ReadCatch(e, image, tb, j);
                if (image + cb.handler != throw_func) continue;
                unwind_level = tb.end;
                e.ReadU64(frame + cb.frame, orig_frame);
            }
        }
        if (rec.flags & (kUnwinding | kExitUnwind)) {
            const int last = (rec.flags & kTargetUnwind) ? (consolidate ? static_cast<int>(static_cast<int64_t>(rec.info[3])) : level) : unwind_level;
            CxxLocalUnwind(e, orig_frame, image, pc, f, last);
            return !e.GuestCallFailed();
        }
        auto check_noexcept = [&]() {
            if (orig_frame == frame && rec.code == kCxxException && f.magic >= kCxxMagic8 && (f.flags & 4))
                e.StopRun(X64StopReason::UnhandledException, "C++ exception leaving a noexcept function (std::terminate)", rec.code, rec.address);
            return true;
        };
        if (f.try_count == 0) return check_noexcept();
        if (rec.code == kCxxException && !rec.info[1] && !rec.info[2]) { // `throw;`: the exception of the running catch block
            const auto& c = st->Local().catches;
            if (c.empty()) {
                e.StopRun(X64StopReason::UnhandledException, "C++ `throw;` with no exception being handled (std::terminate)", rec.code, rec.address);
                return true;
            }
            uint8_t b[kRecordSize];
            e.ReadMem(c.back().rec_va, b, sizeof(b));
            e.WriteMem(rec_va, b, sizeof(b));
            ReadRecord(e, rec_va, rec);
        }
        const uint64_t throw_info = rec.code == kCxxException ? rec.info[2] : 0;
        const uint64_t object = rec.info[1], exc_base = rec.nparams == 4 ? rec.info[3] : 0;
        // find_catch_block
        int in_catch = -1;
        for (uint32_t i = f.try_count; i > 0; --i) {
            const CxxTry tb = ReadTry(e, image, f, i - 1);
            if (level > tb.end && level <= tb.catch_level) { in_catch = static_cast<int>(i - 1); break; }
        }
        const uint64_t help = orig_frame + static_cast<int64_t>(f.unwind_help);
        if (level > I32(e, help + 4)) {
            e.WriteU32(help, static_cast<uint32_t>(level));
            e.WriteU32(help + 4, static_cast<uint32_t>(level));
        } else {
            level = I32(e, help + 4);
        }
        const CxxTry outer = in_catch >= 0 ? ReadTry(e, image, f, static_cast<uint32_t>(in_catch)) : CxxTry{};
        for (uint32_t i = 0; i < f.try_count; ++i) {
            const CxxTry tb = ReadTry(e, image, f, i);
            if (level < tb.start || level > tb.end) continue;
            if (in_catch >= 0 && (tb.start <= outer.end || tb.end > outer.catch_level)) continue;
            uint64_t funclet = 0;
            for (uint32_t j = 0; j < tb.count && !funclet; ++j) {
                const CxxCatchBlock cb = ReadCatch(e, image, tb, j);
                const uint64_t catch_ti = cb.type ? image + cb.type : 0;
                if (throw_info) {
                    const uint64_t type = CxxCaughtType(e, throw_info, exc_base, catch_ti, cb.flags);
                    if (!type) continue;
                    if (catch_ti && U32(e, catch_ti + 16) != 0 && cb.offset &&
                        !CxxCopyException(e, object, orig_frame + static_cast<int64_t>(cb.offset), cb.flags, type, exc_base))
                        return !e.GuestCallFailed();
                } else if (cb.type) {
                    continue; // a non-C++ exception only enters catch(...)
                }
                funclet = image + cb.handler;
            }
            if (!funclet) continue;
            // Unwind to the catching frame and enter the funclet there (never returns).
            const X64CpuState start = CallerContext(e); // before Reserve moves RSP off the return address
            uint64_t area = 0;
            Reserve(e, kRecordSize + kContextSize + 0x20, area);
            const uint64_t catch_rec = area, unwound_ctx = (area + kRecordSize + 0xF) & ~0xFull;
            Record cr;
            cr.code = kX64StatusUnwindConsolidate;
            cr.flags = kNoncontinuable;
            cr.nparams = 11;
            cr.info[0] = st->cxx_catch_block;
            cr.info[1] = orig_frame;
            cr.info[2] = f.va;
            cr.info[3] = static_cast<uint64_t>(static_cast<int64_t>(tb.start));
            cr.info[5] = funclet;
            cr.info[6] = rec_va;
            cr.info[7] = ctx_va;
            cr.info[9] = unwound_ctx;
            cr.info[10] = ~0ull;
            uint8_t b[kRecordSize];
            BuildRecord(cr, b);
            e.WriteMem(catch_rec, b, sizeof(b));
            UnwindTo(e, *st, frame, pc, catch_rec, 0, start, unwound_ctx);
            return true;
        }
        return check_noexcept();
    });

    // ---- top-level filter ----
    ex.RegisterImport("SetUnhandledExceptionFilter", [st, ret](X64CpuState& cpu, E& e) {
        ret(cpu, st->top_filter);
        st->top_filter = e.Arg(0);
        return true;
    });
    // UnhandledExceptionFilter(EXCEPTION_POINTERS*): the top-level filter's verdict; with none, and no
    // debugger, EXCEPTION_EXECUTE_HANDLER (the process ends).
    ex.RegisterImport("UnhandledExceptionFilter", [st, ret](X64CpuState& cpu, E& e) {
        if (st->top_filter == 0) { ret(cpu, 1); return true; }
        const uint64_t r = e.CallGuest(st->top_filter, {e.Arg(0)});
        if (e.GuestCallFailed()) return false;
        ret(cpu, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r))) & 0xFFFFFFFFull);
        return true;
    });
}

} // namespace macky
