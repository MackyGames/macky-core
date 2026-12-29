#include "macky/x86_hybrid.hpp"
#include "macky/image_snapshot.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_lifter.hpp"
#include "x86_shims_sync.hpp"
#include "x86_shims_win32_wnd.hpp"
#include "x86_shims_kernel_misc.hpp"
#include "x86_shims_winmm_mmio.hpp"
#include "x86_shims_crt_printf.hpp"
#include "x86_shims_dxdiag.hpp"
#include "x86_shims_time.hpp"
#include "x86_shims_locale.hpp"
#include "macky/dev_console.hpp"
#include "macky/dsound.hpp"
#include "macky/x86_lifted_runtime.hpp" // generated from X86StaticLifter::RuntimePrelude()

#include <cctype>
#include <algorithm>
#include <chrono>
#include <iterator>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <tuple>
#include <set>
#include <unordered_map>
#include <limits>
#include <type_traits>
#include <sstream>

namespace fs = std::filesystem;

namespace macky {

GuestMemory::~GuestMemory() {
    if (data_) munmap(data_, kSpan);
}

size_t GuestMemory::HostPageSize() {
    static const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE)); // 16 KB on Apple Silicon
    return page;
}

bool GuestMemory::Reset() {
    if (data_) munmap(data_, kSpan);
    data_ = nullptr;
    void* p = mmap(nullptr, kSpan, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
    data_ = static_cast<uint8_t*>(p);
    return true;
}

bool GuestMemory::Commit(uint32_t va, uint64_t size) {
    if (!data_ || size == 0) return false;
    const uint64_t page = HostPageSize();
    uint64_t lo = std::max<uint64_t>(va, kNullGuardEnd) & ~(page - 1);
    if (lo < kNullGuardEnd) lo = kNullGuardEnd; // kNullGuardEnd is host-page aligned (64 KB)
    const uint64_t hi = std::min<uint64_t>((static_cast<uint64_t>(va) + size + page - 1) & ~(page - 1), kSpan);
    if (hi <= lo) return false;
    // mprotect keeps the contents of pages that were already committed (overlapping commits).
    return mprotect(data_ + lo, static_cast<size_t>(hi - lo), PROT_READ | PROT_WRITE) == 0;
}

bool GuestMemory::Release(uint32_t va, uint64_t size) {
    if (!data_) return false;
    const uint64_t page = HostPageSize();
    const uint64_t lo = (static_cast<uint64_t>(va) + page - 1) & ~(page - 1);
    const uint64_t hi = std::min<uint64_t>((static_cast<uint64_t>(va) + size) & ~(page - 1), kSpan);
    if (hi <= lo) return true; // no whole host page inside
    // A fresh PROT_NONE mapping over the range drops the pages (host RAM and contents).
    void* p = mmap(data_ + lo, static_cast<size_t>(hi - lo), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return p != MAP_FAILED;
}

namespace {

constexpr uint32_t kStackTopOffset = 0x01F00000u;
constexpr uint32_t kReturnSentinel = 0xDEAD0000u;
// Return addresses planted while lifted code hands a frame to the interpreter: base + 4 * depth.
constexpr uint32_t kNativeReturnBase = 0xDEAE0000u;
// s.eip while a PendingUnwind goes back through lifted frames: no RetCheck matches it (they
// compare with return addresses in the image), so each frame hands it to s.interp, which returns
// at once. Outside kNativeReturnBase's range (depth < 0x3FFF).
constexpr uint32_t kUnwindEip = 0xDEAF0000u;
// Nested interpreter runs under lifted code beyond which RunLoop no longer enters lifted code,
// and the host stack it keeps free: each interpreter <-> lifted level costs a few KB of host stack
// (RunLoop, the hooks, lifted frames), and the main guest thread runs on its caller's stack (a
// 512 KB std::thread in TheSims2.app). SecuROM's VM-wrapped calls alternate levels at every call.
constexpr uint32_t kMaxNativeNesting = 256u;
constexpr uintptr_t kHostStackReserve = 192u * 1024u;

// Leaves a chain of lifted native calls (host stack frames) for the outermost one, which then
// returns `result` from RunFromEntry, or resumes the interpreter (thread / process exit).
struct LiftedUnwind {
    HybridRunResult result;
    HybridCpuState cpu;
    bool resume = false;
};

// Thrown on the main stack when a fiber ended the run (ended_result_), and on a parked fiber by
// ShutdownFibers: both unwind every frame of that stack (lifted ones too) with destructors run.
struct RunEnded {};
struct FiberShutdown {};

// An SEH handler (MSVC catch / __except) moved the guest above the innermost lifted native frame:
// that host frame can never resume. Caught by its CallLifted, which hands `cpu` back to the
// interpreter loop that made the call.
struct LiftedAbandon {
    HybridCpuState cpu;
    uint64_t step = 0;
};

// A nested interpreter run reached the sentinel of an outer one (base + 4 * depth, depth lower
// than its own): guest code left the frames in between without returning through them. SecuROM's
// VM does it: a relocated function calls it with `push R; push T; ret`, and it unwinds that
// function's frame and jumps to the real code (Sims2EP9.exe 0x1f2f830 -> 0x15539e0 -> VM 0x24a0000,
// which resumes at 0x5202c0 one frame up). Every host frame in between (lifted code, inner runs)
// is dead; the RunNested that planted `sentinel` catches it and ends as if its RET had come.
struct OuterSentinelReturn {
    uint32_t sentinel = 0;
    HybridCpuState cpu;
    uint64_t step = 0;
};

// Guest thread stacks on the host: 16 MB each, touched pages only, plus a PROT_NONE guard page.
constexpr size_t kFiberStackSize = 16u << 20;
// macky_fiber_switch's frame: x19-x30, d8-d15 (AAPCS64 callee-saved) and FPCR.
constexpr size_t kFiberFrameSize = 176;

} // namespace
} // namespace macky

// User-mode stack switch, AAPCS64: saves the callee-saved state on the current stack, stores SP
// in *save_sp and resumes the stack whose saved SP is load_sp. Same OS thread, no syscall.
// A new stack starts in macky_fiber_start with x19 = argument and x20 = function (never returns).
#if !(defined(__APPLE__) && defined(__aarch64__))
#error "x86_hybrid fibers are written for macOS ARM64"
#endif
extern "C" void macky_fiber_switch(void** save_sp, void* load_sp);
extern "C" void macky_fiber_start();
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".private_extern _macky_fiber_switch\n"
    "_macky_fiber_switch:\n"
    "    sub sp, sp, #176\n"
    "    stp x19, x20, [sp, #0]\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    stp x25, x26, [sp, #48]\n"
    "    stp x27, x28, [sp, #64]\n"
    "    stp x29, x30, [sp, #80]\n"
    "    stp d8, d9, [sp, #96]\n"
    "    stp d10, d11, [sp, #112]\n"
    "    stp d12, d13, [sp, #128]\n"
    "    stp d14, d15, [sp, #144]\n"
    "    mrs x9, fpcr\n"
    "    str x9, [sp, #160]\n"
    "    mov x9, sp\n"
    "    str x9, [x0]\n"
    "    mov sp, x1\n"
    "    ldr x9, [sp, #160]\n"
    "    msr fpcr, x9\n"
    "    ldp x19, x20, [sp, #0]\n"
    "    ldp x21, x22, [sp, #16]\n"
    "    ldp x23, x24, [sp, #32]\n"
    "    ldp x25, x26, [sp, #48]\n"
    "    ldp x27, x28, [sp, #64]\n"
    "    ldp x29, x30, [sp, #80]\n"
    "    ldp d8, d9, [sp, #96]\n"
    "    ldp d10, d11, [sp, #112]\n"
    "    ldp d12, d13, [sp, #128]\n"
    "    ldp d14, d15, [sp, #144]\n"
    "    add sp, sp, #176\n"
    "    ret\n"
    ".p2align 2\n"
    ".private_extern _macky_fiber_start\n"
    "_macky_fiber_start:\n"
    "    .cfi_startproc\n"
    "    .cfi_undefined x30\n" // outermost frame: unwinders and debuggers stop here
    "    mov x0, x19\n"
    "    blr x20\n"
    "    brk #1\n"
    "    .cfi_endproc\n");

namespace macky {
namespace {


// MMX packed integer ops live in the lifted runtime prelude (macky_lifted::mmx), so the
// interpreter and lifted ARM64 code share one implementation.
namespace mmx = macky_lifted::mmx;

// PF: set when the low byte of a result has an even number of 1 bits.
// SSE arithmetic with x86 NaN rules: a NaN operand propagates (first source first, quieted);
// an invalid operation (0/0, sqrt(-1), inf-inf) gives the negative "QNaN indefinite";
// MIN/MAX return the second operand when either is NaN (they are a<b?a:b / a>b?a:b).
template <typename T>
T SseArith(uint8_t op, T a, T b) {
    auto quiet = [](T v) {
        if constexpr (sizeof(T) == 4) { uint32_t u; std::memcpy(&u, &v, 4); u |= 0x00400000u; std::memcpy(&v, &u, 4); }
        else { uint64_t u; std::memcpy(&u, &v, 8); u |= 0x0008000000000000ull; std::memcpy(&v, &u, 8); }
        return v;
    };
    auto indefinite = []() {
        T v;
        if constexpr (sizeof(T) == 4) { const uint32_t u = 0xFFC00000u; std::memcpy(&v, &u, 4); }
        else { const uint64_t u = 0xFFF8000000000000ull; std::memcpy(&v, &u, 8); }
        return v;
    };
    if (op == 0x5D) return (a < b) ? a : b;
    if (op == 0x5F) return (a > b) ? a : b;
    T r;
    switch (op) {
        case 0x51: r = std::sqrt(b); if (std::isnan(b)) return quiet(b); return std::isnan(r) ? indefinite() : r;
        case 0x58: r = a + b; break;
        case 0x59: r = a * b; break;
        case 0x5C: r = a - b; break;
        case 0x5E: r = a / b; break;
        default: return a;
    }
    if (!std::isnan(r)) return r;
    if (std::isnan(a)) return quiet(a);
    if (std::isnan(b)) return quiet(b);
    return indefinite();
}

// SSE float -> int32 (cvt*2si, cvt*2dq, cvt*2pi): NaN or out of range gives the x86
// "integer indefinite" 0x80000000. Non-truncating forms round to nearest-even (STMXCSR
// always reports 0x1F80 here, RC = 00).
inline int32_t SseCvtI32(double v, bool truncate) {
    const double r = truncate ? std::trunc(v) : std::nearbyint(v);
    return (r >= -2147483648.0 && r < 2147483648.0) ? static_cast<int32_t>(r) : INT32_MIN;
}

// RCPPS/RSQRTPS approximations: x86 gives ~12 bits; the exact value is within that error.
inline float SseRcp(float v) { return 1.0f / v; }
inline float SseRsqrt(float v) { return 1.0f / std::sqrt(v); }

// Packed-integer SSE2 ops (66 0F xx) whose lanes never cross a 64-bit half: the MMX
// implementation (macky_lifted::mmx::Binary) runs on each half. Shifts by register, pack,
// unpack and 0xD6/0xD7/0xE6/0xE7/0xF7 are excluded (they cross halves or are not binary).
inline bool SseIntHalfwise(uint8_t op) {
    switch (op) {
    case 0x64: case 0x65: case 0x66: case 0x74: case 0x75: case 0x76:
    case 0xD4: case 0xD5: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
    case 0xE0: case 0xE3: case 0xE4: case 0xE5: case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED:
    case 0xEE: case 0xEF: case 0xF4: case 0xF5: case 0xF6: case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC:
    case 0xFD: case 0xFE:
        return true;
    default:
        return false;
    }
}

inline bool EvenParity(uint32_t v) { return (__builtin_popcount(v & 0xFFu) & 1) == 0; }

bool EvalJcc(uint8_t cc, const HybridCpuState& s) {
    switch (cc & 0x0Fu) {
    case 0x0: return s.of;                        // JO
    case 0x1: return !s.of;                       // JNO
    case 0x2: return s.cf;                        // JB / JC
    case 0x3: return !s.cf;                       // JAE / JNC
    case 0x4: return s.zf;                        // JE / JZ
    case 0x5: return !s.zf;                       // JNE / JNZ
    case 0x6: return s.cf || s.zf;                // JBE
    case 0x7: return !s.cf && !s.zf;              // JA
    case 0x8: return s.sf;                        // JS
    case 0x9: return !s.sf;                       // JNS
    case 0xA: return s.pf;                        // JP / JPE
    case 0xB: return !s.pf;                       // JNP / JPO
    case 0xC: return s.sf != s.of;                // JL
    case 0xD: return s.sf == s.of;                // JGE
    case 0xE: return s.zf || (s.sf != s.of);      // JLE
    case 0xF: return !s.zf && (s.sf == s.of);     // JG
    default: return false;
    }
}

void UpdateFlagsSub32(HybridCpuState& s, uint32_t a, uint32_t b, uint32_t res) {
    s.zf = (res == 0); s.pf = EvenParity(res);
    s.sf = (res & 0x80000000u) != 0;
    s.cf = (a < b);
    s.of = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0;
    s.af = ((a ^ b ^ res) & 0x10u) != 0;
}

void UpdateFlagsLogic32(HybridCpuState& s, uint32_t res) {
    s.zf = (res == 0); s.pf = EvenParity(res);
    s.sf = (res & 0x80000000u) != 0;
    s.cf = false;
    s.of = false;
    s.af = false;
}

// Flags shared by the arithmetic group (ADD OR ADC SBB AND SUB XOR CMP, subop 0..7) at 8, 16 or
// 32 bits; returns the result (CMP returns the difference, the caller does not store it).
uint32_t Alu(HybridCpuState& s, uint32_t subop, uint32_t a, uint32_t b, uint32_t width) {
    const uint32_t mask = width == 32 ? 0xFFFFFFFFu : ((1u << width) - 1u), msb = 1u << (width - 1);
    a &= mask; b &= mask;
    uint64_t r = 0;
    const uint32_t cin = s.cf ? 1u : 0u;
    switch (subop) {
        case 0: r = static_cast<uint64_t>(a) + b; break;
        case 2: r = static_cast<uint64_t>(a) + b + cin; break;
        case 3: r = static_cast<uint64_t>(a) - b - cin; break;
        case 5: case 7: r = static_cast<uint64_t>(a) - b; break;
        case 1: r = a | b; break;
        case 4: r = a & b; break;
        case 6: r = a ^ b; break;
        default: break;
    }
    const uint32_t res = static_cast<uint32_t>(r) & mask;
    s.zf = res == 0; s.sf = (res & msb) != 0; s.pf = EvenParity(res);
    s.af = (subop == 1 || subop == 4 || subop == 6) ? false : ((a ^ b ^ res) & 0x10u) != 0;
    switch (subop) {
        case 0: case 2: s.cf = (r >> width) & 1u; s.of = ((~(a ^ b) & (a ^ res)) & msb) != 0; break;
        case 3: s.cf = (static_cast<uint64_t>(a) < static_cast<uint64_t>(b) + cin); s.of = (((a ^ b) & (a ^ res)) & msb) != 0; break;
        case 5: case 7: s.cf = a < b; s.of = (((a ^ b) & (a ^ res)) & msb) != 0; break;
        default: s.cf = false; s.of = false; break;
    }
    return res;
}

// Shift/rotate group 2 (ROL ROR RCL RCR SHL SHR SAL SAR = subop 0..7) on a width-bit value, with
// the flags Intel defines; a masked count of 0 changes nothing.
uint32_t Group2(HybridCpuState& s, uint32_t subop, uint32_t v, uint32_t count, uint32_t width) {
    const uint32_t mask = width == 32 ? 0xFFFFFFFFu : ((1u << width) - 1u), msb = 1u << (width - 1);
    v &= mask;
    const uint32_t c = count & 0x1Fu;
    if (c == 0) return v;
    auto szp = [&](uint32_t r) { s.zf = r == 0; s.sf = (r & msb) != 0; s.pf = EvenParity(r); };
    uint32_t r = v;
    switch (subop) {
        case 0: { // ROL
            const uint32_t k = c % width;
            r = k ? (((v << k) | (v >> (width - k))) & mask) : v;
            s.cf = (r & 1u) != 0;
            s.of = ((r & msb) != 0) != s.cf;
            return r;
        }
        case 1: { // ROR
            const uint32_t k = c % width;
            r = k ? (((v >> k) | (v << (width - k))) & mask) : v;
            s.cf = (r & msb) != 0;
            s.of = ((r & msb) != 0) != ((r & (msb >> 1)) != 0);
            return r;
        }
        case 2: { // RCL
            const uint32_t k = c % (width + 1);
            bool cf = s.cf;
            for (uint32_t i = 0; i < k; ++i) { const bool out = (r & msb) != 0; r = ((r << 1) | (cf ? 1u : 0u)) & mask; cf = out; }
            s.cf = cf;
            if (k == 1) s.of = ((r & msb) != 0) != s.cf; // hardware also sets it when the effective count is 1
            return r;
        }
        case 3: { // RCR
            const uint32_t k = c % (width + 1);
            if (k == 1) s.of = ((v & msb) != 0) != s.cf;
            bool cf = s.cf;
            for (uint32_t i = 0; i < k; ++i) { const bool out = (r & 1u) != 0; r = (r >> 1) | (cf ? msb : 0u); cf = out; }
            s.cf = cf;
            return r;
        }
        case 4: case 6: // SHL / SAL
            s.cf = c <= width ? ((v >> (width - c)) & 1u) != 0 : false;
            r = c >= width ? 0u : (v << c) & mask;
            s.of = ((r & msb) != 0) != s.cf;
            szp(r);
            return r;
        case 5: // SHR
            s.cf = c <= width ? ((v >> (c - 1)) & 1u) != 0 : false;
            r = c >= width ? 0u : v >> c;
            s.of = (v & msb) != 0;
            szp(r);
            return r;
        default: { // SAR
            const int32_t sv = (v & msb) ? static_cast<int32_t>(v | ~mask) : static_cast<int32_t>(v);
            const uint32_t k = c >= width ? width - 1 : c;
            s.cf = c >= width ? sv < 0 : ((sv >> (c - 1)) & 1) != 0;
            r = static_cast<uint32_t>(sv >> k) & mask;
            s.of = false;
            szp(r);
            return r;
        }
    }
}

uint8_t ReadReg8(const HybridCpuState& s, uint8_t idx) {
    if (idx < 4) return static_cast<uint8_t>(s.regs[idx] & 0xFFu);
    return static_cast<uint8_t>((s.regs[idx - 4] >> 8) & 0xFFu);
}

void WriteReg8(HybridCpuState& s, uint8_t idx, uint8_t val) {
    if (idx < 4) {
        s.regs[idx] = (s.regs[idx] & 0xFFFFFF00u) | val;
    } else {
        uint32_t r = idx - 4;
        s.regs[r] = (s.regs[r] & 0xFFFF00FFu) | (static_cast<uint32_t>(val) << 8);
    }
}

struct DecodedModRm {
    bool ok = false;
    bool is_reg = false;
    uint8_t reg = 0;
    uint8_t rm_reg = 0;
    uint32_t ea = 0;
    uint32_t insn_len = 0; // bytes consumed starting from modrm byte
};

template <typename ReadFn>
DecodedModRm DecodeModRm(uint32_t modrm_va, const HybridCpuState& cpu, ReadFn&& read_bytes) {
    DecodedModRm d;
    uint8_t modrm = 0;
    if (!read_bytes(modrm_va, &modrm, 1)) return d;
    const uint8_t mod = (modrm >> 6) & 3u;
    d.reg = (modrm >> 3) & 7u;
    const uint8_t rm = modrm & 7u;
    d.insn_len = 1;

    if (mod == 3u) {
        d.is_reg = true;
        d.rm_reg = rm;
        d.ok = true;
        return d;
    }

    uint32_t base = 0;
    bool has_base = true;
    uint32_t index_val = 0;

    if (rm == 4u) { // SIB byte
        uint8_t sib = 0;
        if (!read_bytes(modrm_va + d.insn_len, &sib, 1)) return d;
        d.insn_len += 1;
        const uint8_t scale = 1u << ((sib >> 6) & 3u);
        const uint8_t idx = (sib >> 3) & 7u;
        const uint8_t base_reg = sib & 7u;
        if (idx != 4u) {
            index_val = cpu.regs[idx] * scale;
        }
        if (base_reg == 5u && mod == 0u) {
            has_base = false;
        } else {
            base = cpu.regs[base_reg];
        }
    } else if (rm == 5u && mod == 0u) {
        has_base = false;
    } else {
        base = cpu.regs[rm];
    }

    int32_t disp = 0;
    if (mod == 1u) {
        int8_t d8 = 0;
        if (!read_bytes(modrm_va + d.insn_len, &d8, 1)) return d;
        disp = d8;
        d.insn_len += 1;
    } else if (mod == 2u || (!has_base && mod == 0u)) {
        if (!read_bytes(modrm_va + d.insn_len, &disp, 4)) return d;
        d.insn_len += 4;
    }

    d.ea = static_cast<uint32_t>(static_cast<int64_t>(base) + static_cast<int64_t>(index_val) + disp);
    d.ok = true;
    return d;
}

} // namespace

bool X86HybridExecutor::LoadPe(const PeImage& pe, uint32_t memory_size) {
    pe_ = &pe;
    image_base_ = pe.ImageBase();
    const uint32_t low_base_pad = (image_base_ >= 0x00400000u && image_base_ <= 0x10000000u) ? image_base_ : 0u;
    const uint32_t min_mem = low_base_pad + pe.SizeOfImage() + 0x04000000u;
    if (memory_size < min_mem) {
        memory_size = min_mem;
    }
    // Place guest memory window at 0x00000000 if image_base is low, or image_base - 0x00400000
    guest_base_ = (image_base_ >= 0x00400000u && image_base_ + pe.SizeOfImage() <= memory_size)
                      ? 0u
                      : (image_base_ > 0x00400000u ? image_base_ - 0x00400000u : 0u);

    // The main window must not run into the import trampolines / TEB / PEB above it: they share
    // the flat space now, so an overlap would let the heap overwrite them.
    if (guest_base_ < kTrampolineBase && static_cast<uint64_t>(guest_base_) + memory_size > kTrampolineBase) {
        memory_size = kTrampolineBase - guest_base_;
    } else if (static_cast<uint64_t>(guest_base_) + memory_size > GuestMemory::kSpan) {
        memory_size = static_cast<uint32_t>(GuestMemory::kSpan - guest_base_);
    }
    if (static_cast<uint64_t>(image_base_) + pe.SizeOfImage() > static_cast<uint64_t>(guest_base_) + memory_size) return false;
    main_size_ = memory_size;
    teb_committed_ = false;
    main_lo_ = 0xFFFFFFFFu;
    main_hi_ = 0;
    if (!memory_.Reset() || !memory_.Commit(guest_base_, main_size_) ||
        !memory_.Commit(kTrampolineBase, kTrampolineSpan) || !memory_.Commit(kTebBase, kTebSize)) {
        main_size_ = 0;
        return false;
    }
    teb_committed_ = true;
    main_lo_ = std::max<uint32_t>(guest_base_, kNullGuardEnd);
    main_hi_ = static_cast<uint64_t>(guest_base_) + main_size_;
    dynamic_regions_.clear();
    heap_live_.clear();
    heap_free_small_.clear();
    heap_free_large_.clear();
    trampoline_to_func_.clear();
    tramp_slots_.clear();
    next_synth_tramp_ = kTrampolineBase + 0x10000u;
    decrypted_reached_ = false;
    deferred_lifted_.clear();
    memory_module_pages_.clear();
    DropMemoryModules(0);
    memory_modules_translated_ = 0;
    guest_modules_.clear();
    pending_dll_inits_.clear();
    dll_tls_.clear();
    next_dll_tls_index_ = 1u;
    process_init_tramp_ = 0u;
    text_modified_ = false;
    text_va_start_ = 0;
    text_va_end_ = 0;
    const uint32_t image_end_aligned = (image_base_ + pe.SizeOfImage() + 0xFFFFu) & ~0xFFFFu;
    heap_cursor_ = std::max(guest_base_ + (memory_size / 2u), image_end_aligned);
    heap_limit_ = guest_base_ + memory_size - 0x00200000u; // leave 2 MB at top for stack
    // Sims2EP9 (not LARGE_ADDRESS_AWARE, 2 GB user space on Windows) reserves ~900 MB through
    // VirtualAlloc(NULL) before the main menu; serving it from the bump heap alone (upper half)
    // returned NULL at 0x1ed3b8d and 0x41891a wrote to NULL+0xC. The lower half is free too.
    valloc_live_.clear();
    live_hit_.store(0, std::memory_order_relaxed);
    valloc_free_.clear();
    if (heap_cursor_ > image_end_aligned) VirtualFreeInsert(image_end_aligned, heap_cursor_ - image_end_aligned);

    // Map PE headers (up to first section or 0x1000 bytes) at ImageBase
    if (!pe.RawBytes().empty()) {
        size_t hdr_bytes = std::min<size_t>(pe.RawBytes().size(), 0x1000u);
        if (!pe.Sections().empty() && pe.Sections()[0].virtual_address > 0) {
            hdr_bytes = std::min<size_t>(hdr_bytes, pe.Sections()[0].virtual_address);
        }
        WriteGuestBytes(image_base_, pe.RawBytes().data(), hdr_bytes);
    }

    // VirtualAlloc arenas beyond the main window (see VallocArena). Large Address Aware comes
    // from IMAGE_FILE_HEADER.Characteristics (bit 0x20), as Windows decides it at load time.
    valloc_arenas_.clear();
    {
        uint32_t lfanew = 0, chars = 0;
        const bool exe_laa = ReadGuestU32(image_base_ + 0x3Cu, lfanew) && lfanew < 0x1000u &&
                             ReadGuestU32(image_base_ + lfanew + 0x14u, chars) && ((chars >> 16) & 0x20u) != 0;
        const char* env = std::getenv("MACKY_LARGE_ADDRESS_AWARE");
        large_address_aware_active_ = large_address_aware_ >= 0 ? large_address_aware_ == 1
                                      : (env && *env)          ? std::strcmp(env, "0") != 0
                                                               : exe_laa;
        const uint64_t main_lo = guest_base_, main_hi = static_cast<uint64_t>(guest_base_) + main_size_;
        auto add_arena = [&](uint64_t lo, uint64_t hi) {
            if (lo < main_hi && main_lo < hi) lo = std::max(lo, (main_hi + 0xFFFFu) & ~uint64_t{0xFFFFu}); // clip at the window
            if (lo < main_hi && main_lo < hi) return;
            if (hi <= lo + 0x10000u) return;
            valloc_arenas_.push_back({static_cast<uint32_t>(lo), static_cast<uint32_t>(hi)});
            VirtualFreeInsert(static_cast<uint32_t>(lo), static_cast<uint32_t>(hi - lo));
        };
        if (main_hi < kLowArenaEnd) add_arena(main_hi, kLowArenaEnd);
        if (large_address_aware_active_) add_arena(kUpperArenaBase, kUpperArenaEnd);
    }

    for (const auto& sec : pe.Sections()) {
        const uint32_t sec_va = image_base_ + sec.virtual_address;
        if (sec.name == ".text") {
            text_va_start_ = sec_va;
            text_va_end_ = sec_va + std::max(sec.virtual_size, sec.raw_size);
        }
        if (sec.raw_size > 0) {
            const uint8_t* raw_ptr = pe.DataAtVa(sec_va, sec.raw_size);
            if (!raw_ptr || !WriteGuestBytes(sec_va, raw_ptr, sec.raw_size)) {
                return false;
            }
        }
    }
    text_modified_ = false; // reset after initial load

    // Populate IAT slots with synthetic trampoline VAs
    uint32_t next_tramp = kTrampolineBase;
    for (const auto& imp : pe.Imports()) {
        MapTrampoline(next_tramp, imp.function_name);
        WriteGuestU32(imp.iat_va, next_tramp);
        next_tramp += 4u;
    }

    // Initialize minimal 32-bit Windows TEB/PEB at 0x7FFDE000..0x7FFE2000 for fs:[0x30] etc.
    // (committed above in the flat space: zero, so lifted fs: accesses hit the same bytes)
    WriteGuestU32(kTebBase + 0x00u, 0xFFFFFFFFu);        // TEB.NtTib.ExceptionList
    // Main stack: [heap_limit_, initial ESP) (RunFromEntryImpl starts ESP 1 MB below the top).
    // The VS2003+ CRT's _except_handler3 (__ValidateEH3RN) rejects SEH nodes outside these bounds.
    WriteGuestU32(kTebBase + 0x04u, guest_base_ + memory_size - 0x00100000u); // TEB.NtTib.StackBase
    WriteGuestU32(kTebBase + 0x08u, heap_limit_);        // TEB.NtTib.StackLimit
    WriteGuestU32(kTebBase + 0x18u, kTebBase);           // TEB.NtTib.Self
    WriteGuestU32(kTebBase + 0x20u, 1000u);              // TEB.ClientId.UniqueProcess
    WriteGuestU32(kTebBase + 0x24u, 1001u);              // TEB.ClientId.UniqueThread
    WriteGuestU32(kTebBase + 0x30u, kTebBase + 0x1000u); // TEB.ProcessEnvironmentBlock (PEB)
    WriteGuestU32(kTebBase + 0x1008u, image_base_);      // PEB.ImageBaseAddress
    WriteGuestU32(kTebBase + 0x100Cu, kTebBase + 0x2000u); // PEB.Ldr
    WriteGuestU32(kTebBase + 0x1010u, kTebBase + 0x2400u); // PEB.ProcessParameters
    WriteGuestU32(kTebBase + 0x2400u, 0x400u);             // RTL_USER_PROCESS_PARAMETERS.MaximumLength
    WriteGuestU32(kTebBase + 0x2404u, 0x400u);             // Length
    WriteGuestU32(kTebBase + 0x2408u, 1u);                 // Flags (NORMALIZED)
    WriteGuestU32(kTebBase + 0x2418u, 0x16u);              // StandardInput
    WriteGuestU32(kTebBase + 0x241Cu, 0x15u);              // StandardOutput
    WriteGuestU32(kTebBase + 0x2420u, 0x14u);              // StandardError
    WriteGuestU32(kTebBase + 0x1018u, 0x7D000000u);        // PEB.ProcessHeap
    WriteGuestU32(kTebBase + 0x10A0u, kTebBase + 0x2100u); // PEB.LoaderLock
    WriteGuestU32(kTebBase + 0x2104u, 0xFFFFFFFFu);      // LoaderLock.LockCount = -1 (unlocked)
    WriteGuestU32(kTebBase + 0x10A4u, kTebBase + 0x2140u); // PEB.FastPebLock
    WriteGuestU32(kTebBase + 0x2144u, 0xFFFFFFFFu);      // FastPebLock.LockCount = -1

    // Initialize implicit PE TLS array (TEB.ThreadLocalStoragePointer at +0x2C)
    tls_template_.clear();
    tls_block_size_ = 4096u;
    uint32_t tls_block_va = GuestAlloc(4096u);
    uint32_t lfanew = 0;
    if (ReadGuestU32(image_base_ + 0x3Cu, lfanew) && lfanew < 0x1000u) {
        uint32_t num_dirs = 0;
        ReadGuestU32(image_base_ + lfanew + 24u + 92u, num_dirs);
        if (num_dirs > 9u) {
            uint32_t tls_dir_rva = 0, tls_dir_sz = 0;
            ReadGuestU32(image_base_ + lfanew + 24u + 96u + 9u * 8u, tls_dir_rva);
            ReadGuestU32(image_base_ + lfanew + 24u + 96u + 9u * 8u + 4u, tls_dir_sz);
            if (tls_dir_rva != 0 && tls_dir_sz >= 16u) {
                const uint32_t tls_va = image_base_ + tls_dir_rva;
                uint32_t start_raw = 0, end_raw = 0, idx_va = 0, cb_va = 0, zero_fill = 0;
                ReadGuestU32(tls_va + 0u, start_raw);
                ReadGuestU32(tls_va + 4u, end_raw);
                ReadGuestU32(tls_va + 8u, idx_va);
                ReadGuestU32(tls_va + 12u, cb_va);
                ReadGuestU32(tls_va + 16u, zero_fill);
                (void)cb_va;
                const uint32_t raw_sz = (end_raw > start_raw) ? (end_raw - start_raw) : 0u;
                const uint32_t total_tls = std::max(4096u, raw_sz + zero_fill + 64u);
                tls_block_size_ = total_tls;
                tls_template_.assign(raw_sz, 0);
                if (raw_sz > 0) ReadGuestBytes(start_raw, tls_template_.data(), raw_sz);
                if (uint32_t alloc_tls = GuestAlloc(total_tls)) {
                    tls_block_va = alloc_tls;
                    if (raw_sz > 0) WriteGuestBytes(tls_block_va, tls_template_.data(), raw_sz);
                }
                if (idx_va != 0) WriteGuestU32(idx_va, 0u); // _tls_index = 0
            }
        }
    }
    WriteGuestU32(kTebBase + 0x2200u, tls_block_va);      // tls_slots[0]
    WriteGuestU32(kTebBase + 0x002Cu, kTebBase + 0x2200u); // TEB.ThreadLocalStoragePointer
    // Empty circular doubly-linked lists in PEB_LDR_DATA so list walks terminate cleanly
    for (uint32_t list_off : {0x200Cu, 0x2014u, 0x201Cu}) {
        WriteGuestU32(kTebBase + list_off, kTebBase + list_off);
        WriteGuestU32(kTebBase + list_off + 4u, kTebBase + list_off);
    }

    RegisterBuiltinShims();
    return true;
}

void X86HybridExecutor::SetCacheDirectory(const std::string& dir_path) {
    cache_dir_ = dir_path;
}

void X86HybridExecutor::SetGuestModulePath(const std::string& win_path) {
    guest_module_path_ = win_path;
}

void X86HybridExecutor::RegisterImportHandler(const std::string& function_name, ImportHandler handler) {
    import_handlers_[function_name] = std::move(handler);
}

X86HybridExecutor::TrampSlot* X86HybridExecutor::AdoptTrampoline(uint32_t va, uint32_t idx) {
    auto t = trampoline_to_func_.find(va);
    if (t == trampoline_to_func_.end()) return nullptr;
    if (idx == UINT32_MAX) { // unaligned VA (never produced today): no slot, a transient one per call
        static thread_local TrampSlot scratch;
        auto h = import_handlers_.find(t->second);
        scratch = {&t->second, h != import_handlers_.end() ? &*h : nullptr, IsLeafImport(t->second)};
        return &scratch;
    }
    if (idx >= tramp_slots_.size()) tramp_slots_.resize(idx + 1u);
    auto h = import_handlers_.find(t->second);
    tramp_slots_[idx] = {&t->second, h != import_handlers_.end() ? &*h : nullptr, IsLeafImport(t->second)};
    return &tramp_slots_[idx];
}

X86HybridExecutor::ImportCoverage X86HybridExecutor::CheckImportCoverage() const {
    ImportCoverage c;
    if (!pe_) return c;
    std::unordered_set<std::string> dlls;
    for (const auto& imp : pe_->Imports()) {
        ++c.total;
        std::string dll = imp.dll_name;
        for (auto& ch : dll) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        dlls.insert(dll);
        if (import_handlers_.find(imp.function_name) == import_handlers_.end())
            c.missing.push_back(imp.dll_name + "!" + imp.function_name);
    }
    c.dlls = dlls.size();
    return c;
}

void X86HybridExecutor::ResolveTrampolineEntry(TrampSlot& t) {
    auto h = import_handlers_.find(*t.name);
    if (h != import_handlers_.end()) t.entry = &*h;
}

void X86HybridExecutor::MapTrampoline(uint32_t va, const std::string& name) {
    auto& stored = trampoline_to_func_[va];
    stored = name;
    const uint32_t off = va - kTrampolineBase;
    if (off >= kTrampolineSpan || (off & (kTrampolineStride - 1u)) != 0) return; // map only (AdoptTrampoline)
    const uint32_t idx = off / kTrampolineStride;
    if (idx >= tramp_slots_.size()) tramp_slots_.resize(idx + 1u);
    auto h = import_handlers_.find(name);
    tramp_slots_[idx] = {&stored, h != import_handlers_.end() ? &*h : nullptr, IsLeafImport(name)};
}

// The hottest imports of a Sims 2 session (MACKY_PROFILE, 45 min: EnterCriticalSection and
// LeaveCriticalSection 133 M calls each, GetLastError / SetLastError / FlsGetValue 70 M, Heap* 9 M,
// QueryPerformanceCounter 11 M, Interlocked* 6 M) whose handlers were checked to be leaves: they
// pop their arguments, read/write guest memory and set EAX, and at most block (EnterCriticalSection
// on contention, which has no side effects and is then redone on the full path). A handler added
// under one of these names must keep that contract or leave this list.
bool X86HybridExecutor::IsLeafImport(const std::string& name) {
    static const std::unordered_set<std::string> kLeaf = {
        "EnterCriticalSection", "LeaveCriticalSection", "TryEnterCriticalSection",
        "GetLastError", "SetLastError", "FlsGetValue", "FlsSetValue", "TlsGetValue", "TlsSetValue",
        "InterlockedIncrement", "InterlockedDecrement", "InterlockedExchange", "InterlockedExchangeAdd",
        "InterlockedCompareExchange", "QueryPerformanceCounter", "GetCurrentThreadId", "GetTickCount",
        "timeGetTime", "HeapAlloc", "HeapFree",
    };
    return kLeaf.count(name) != 0;
}

uint32_t X86HybridExecutor::RegisterSyntheticTrampoline(const std::string& name, ImportHandler handler) {
    const uint32_t va = next_synth_tramp_;
    next_synth_tramp_ += 4u;
    import_handlers_[name] = std::move(handler);
    MapTrampoline(va, name);
    return va;
}

bool X86HybridExecutor::IsGuestRangeMapped(uint32_t va, size_t size) const {
    if (!memory_.data()) return false;
    const uint64_t end = static_cast<uint64_t>(va) + size;
    // Windows never maps the first 64 KB: a NULL (or NULL + small offset) access must fault,
    // not silently land in guest memory and run on into the image at 0x400000.
    const uint64_t main_lo = std::max<uint64_t>(guest_base_, kNullGuardEnd);
    if (va >= main_lo && end <= static_cast<uint64_t>(guest_base_) + main_size_) return true;
    if (teb_committed_ && va >= kTebBase && end <= static_cast<uint64_t>(kTebBase) + kTebSize) return true;
    // Last live reservation that answered (see live_hit_): O(1) for runs of accesses in one region.
    {
        const uint64_t hit = live_hit_.load(std::memory_order_relaxed);
        if (hit && va >= static_cast<uint32_t>(hit) && end <= (hit & 0xFFFFFFFFu) + (hit >> 32)) return true;
    }
    // Arena reservations (committed while live). Adjacent ones may be crossed by one access.
    if (!valloc_arenas_.empty() && InVallocArena(va, std::max<uint64_t>(end, va + 1u))) {
        uint64_t p = va;
        do {
            auto it = valloc_live_.upper_bound(static_cast<uint32_t>(p));
            if (it == valloc_live_.begin()) break;
            --it;
            const uint64_t r_hi = static_cast<uint64_t>(it->first) + it->second;
            if (r_hi <= p) break;
            p = r_hi;
        } while (p < end);
        if (p > va && p >= end) {
            auto one = valloc_live_.upper_bound(va);
            if (one != valloc_live_.begin()) {
                --one;
                if (static_cast<uint64_t>(one->first) + one->second >= end) // one entry covers it: cache it
                    live_hit_.store(static_cast<uint64_t>(one->first) | (static_cast<uint64_t>(one->second) << 32), std::memory_order_relaxed);
            }
            return true;
        }
    }
    for (const auto& reg : dynamic_regions_) {
        if (va >= reg.base && end <= static_cast<uint64_t>(reg.base) + reg.size) return true;
    }
    return false;
}

uint8_t* X86HybridExecutor::TranslateGuestPtr(uint32_t va, size_t size) {
    return IsGuestRangeMapped(va, size) ? memory_.data() + va : nullptr;
}

void X86HybridExecutor::ReleaseDynamicRegion(size_t idx) {
    if (idx >= dynamic_regions_.size()) return;
    const DynamicRegion reg = dynamic_regions_[idx];
    dynamic_regions_.erase(dynamic_regions_.begin() + static_cast<std::ptrdiff_t>(idx));
    // 4 KB guest pages no other range still covers read as zero if committed again.
    for (uint64_t pg = reg.base; pg < static_cast<uint64_t>(reg.base) + reg.size; pg += 0x1000u) {
        const uint32_t va = static_cast<uint32_t>(pg);
        if (!IsGuestRangeMapped(va, 1)) std::memset(memory_.data() + va, 0, 0x1000u);
    }
    // Host pages that nothing else touches go back to PROT_NONE: lifted code faults on them.
    const uint64_t hp = GuestMemory::HostPageSize();
    const uint64_t lo = reg.base & ~(hp - 1);
    const uint64_t hi = (static_cast<uint64_t>(reg.base) + reg.size + hp - 1) & ~(hp - 1);
    auto touched = [&](uint64_t a, uint64_t b) {
        auto overlaps = [&](uint64_t x, uint64_t y) { return x < b && a < y; };
        if (overlaps(guest_base_, static_cast<uint64_t>(guest_base_) + main_size_)) return true;
        if (overlaps(kTrampolineBase, static_cast<uint64_t>(kTrampolineBase) + kTrampolineSpan)) return true;
        if (overlaps(kTebBase, static_cast<uint64_t>(kTebBase) + kTebSize)) return true;
        for (const auto& r : dynamic_regions_) {
            if (overlaps(r.base, static_cast<uint64_t>(r.base) + r.size)) return true;
        }
        auto lv = valloc_live_.upper_bound(static_cast<uint32_t>(std::min<uint64_t>(b - 1, 0xFFFFFFFFu)));
        if (lv != valloc_live_.begin() && overlaps(std::prev(lv)->first, uint64_t{std::prev(lv)->first} + std::prev(lv)->second)) return true;
        return false;
    };
    for (uint64_t p = lo; p < hi; p += hp) {
        if (!touched(p, p + hp)) memory_.Release(static_cast<uint32_t>(p), hp);
    }
}

bool X86HybridExecutor::ReadGuestBytes(uint32_t va, void* dst, size_t size) const {
    if (!InMainWindow(va, size) && !IsGuestRangeMapped(va, size)) return false;
    std::memcpy(dst, memory_.data() + va, size);
    return true;
}

bool X86HybridExecutor::WriteGuestBytes(uint32_t va, const void* src, size_t size) {
    if (!InMainWindow(va, size) && !IsGuestRangeMapped(va, size)) return false;
    std::memcpy(memory_.data() + va, src, size);
    if (watch_write_va_ && va <= watch_write_va_ && watch_write_va_ < va + size && watch_write_hits_ < 200) {
        ++watch_write_hits_;
        uint32_t first = 0;
        std::memcpy(&first, src, std::min<size_t>(size, 4));
        const uint32_t weip = recent_eips_[(recent_idx_ - 1) & 15u];
        auto tf = trampoline_to_func_.find(weip);
        std::fprintf(stderr, "[watch] write va=0x%08x size=%zu value=0x%08x eip=0x%08x%s%s prev=0x%08x 0x%08x\n", va, size, first, weip,
                     tf != trampoline_to_func_.end() ? " import=" : "", tf != trampoline_to_func_.end() ? tf->second.c_str() : "",
                     recent_eips_[(recent_idx_ - 2) & 15u], recent_eips_[(recent_idx_ - 3) & 15u]);
        if (active_cpu_) {
            uint32_t r0 = 0;
            ReadGuestU32(active_cpu_->regs[4], r0);
            std::fprintf(stderr, "  [watch] eax=%08x ecx=%08x edx=%08x [esp]=%08x frames:", active_cpu_->regs[0], active_cpu_->regs[1],
                         active_cpu_->regs[2], r0);
            uint32_t fp = active_cpu_->regs[5];
            for (int f = 0; f < 8 && fp; ++f) {
                uint32_t next = 0, ret = 0;
                if (!ReadGuestU32(fp, next) || !ReadGuestU32(fp + 4u, ret)) break;
                std::fprintf(stderr, " 0x%08x", ret);
                if (next <= fp) break;
                fp = next;
            }
            std::fprintf(stderr, "\n");
        }
    }
    if (text_va_end_ > text_va_start_ && va + size > text_va_start_ && va < text_va_end_) {
        text_modified_ = true;
    }
    return true;
}


std::string X86HybridExecutor::ReadGuestCString(uint32_t va, size_t max_len) const {
    std::string out;
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t c = 0;
        if (!ReadGuestBytes(va + static_cast<uint32_t>(i), &c, 1) || c == 0) {
            break;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}


uint32_t X86HybridExecutor::GuestAlloc(uint32_t size_bytes) {
    const uint32_t aligned = (std::max(size_bytes, 4u) + 15u) & ~15u;
    if (heap_cursor_ + aligned > heap_limit_) {
        return 0;
    }
    const uint32_t addr = heap_cursor_;
    heap_cursor_ += aligned;
    return addr;
}

void X86HybridExecutor::VirtualFreeInsert(uint32_t base, uint32_t size) {
    if (size == 0) return;
    uint64_t lo = base, hi = static_cast<uint64_t>(base) + size;
    auto next = valloc_free_.lower_bound(base);
    if (next != valloc_free_.begin()) {
        auto prev = std::prev(next);
        if (static_cast<uint64_t>(prev->first) + prev->second == lo) {
            lo = prev->first;
            valloc_free_.erase(prev);
        }
    }
    if (next != valloc_free_.end() && next->first == hi) {
        hi += next->second;
        valloc_free_.erase(next);
    }
    valloc_free_[static_cast<uint32_t>(lo)] = static_cast<uint32_t>(hi - lo);
}

uint32_t X86HybridExecutor::VirtualReserve(uint32_t size) {
    const uint64_t want = (static_cast<uint64_t>(std::max(size, 1u)) + 0xFFFFu) & ~uint64_t{0xFFFFu};
    const uint64_t main_hi = static_cast<uint64_t>(guest_base_) + main_size_;
    // First fit from the lowest address, like Windows' bottom-up VirtualAlloc(NULL): the main
    // window's gaps, then the arenas above it (committed on hand-out), and the bump heap last.
    // HeapAlloc can only grow into the bump heap: with the arenas after it, Sims2EP9's 16 MB
    // segments used it up and operator new threw std::bad_alloc (0xe5fb2b) at 81.3 G steps.
    auto first_fit = [&](bool arenas) -> uint32_t {
        for (auto it = valloc_free_.begin(); it != valloc_free_.end(); ++it) {
            const bool in_arena = it->first >= main_hi || it->first < guest_base_;
            if (in_arena != arenas || it->second < want) continue;
            const uint32_t base = it->first;
            if (arenas && !memory_.Commit(base, want)) return 0u;
            const uint32_t rest = it->second - static_cast<uint32_t>(want);
            valloc_free_.erase(it);
            if (rest) valloc_free_[base + static_cast<uint32_t>(want)] = rest;
            valloc_live_[base] = static_cast<uint32_t>(want);
            return base;
        }
        return 0u;
    };
    if (const uint32_t base = first_fit(false)) return base;
    if (const uint32_t base = first_fit(true)) return base;
    // No gap: carve from the bump heap (shared with GuestAlloc), as before.
    const uint32_t aligned_cursor = (heap_cursor_ + 0xFFFFu) & ~0xFFFFu;
    if (aligned_cursor < heap_cursor_ || static_cast<uint64_t>(aligned_cursor) + want > heap_limit_) return 0;
    heap_cursor_ = aligned_cursor + static_cast<uint32_t>(want);
    valloc_live_[aligned_cursor] = static_cast<uint32_t>(want);
    return aligned_cursor;
}

bool X86HybridExecutor::VirtualReleaseRegion(uint32_t base) {
    auto it = valloc_live_.find(base);
    if (it == valloc_live_.end()) return false;
    const uint32_t size = it->second;
    valloc_live_.erase(it);
    live_hit_.store(0, std::memory_order_relaxed);
    // Drop the host pages (RAM back, contents gone): zero when reused. base and size are 64 KB
    // multiples, so whole 16 KB host pages. The main window stays committed; an arena range
    // stays PROT_NONE (lifted code faults on it, as on Windows) until handed out again.
    memory_.Release(base, size);
    if (!InVallocArena(base, static_cast<uint64_t>(base) + size)) memory_.Commit(base, size);
    VirtualFreeInsert(base, size);
    return true;
}

bool X86HybridExecutor::InVallocArena(uint64_t lo, uint64_t hi) const {
    for (const auto& a : valloc_arenas_) {
        if (lo >= a.lo && hi <= a.hi) return true;
    }
    return false;
}

bool X86HybridExecutor::VirtualClaimArena(uint32_t va, uint32_t size) {
    const uint64_t lo = va & ~uint64_t{0xFFFFu};
    const uint64_t hi = (static_cast<uint64_t>(va) + std::max(size, 1u) + 0xFFFFu) & ~uint64_t{0xFFFFu};
    if (!InVallocArena(lo, hi)) return false;
    auto it = valloc_free_.upper_bound(static_cast<uint32_t>(lo));
    if (it == valloc_free_.begin()) return false;
    --it;
    const uint64_t f_lo = it->first, f_hi = f_lo + it->second;
    if (f_lo > lo || f_hi < hi) return false; // part of it is already reserved
    if (!memory_.Commit(static_cast<uint32_t>(lo), hi - lo)) return false;
    valloc_free_.erase(it);
    if (f_lo < lo) valloc_free_[static_cast<uint32_t>(f_lo)] = static_cast<uint32_t>(lo - f_lo);
    if (f_hi > hi) valloc_free_[static_cast<uint32_t>(hi)] = static_cast<uint32_t>(f_hi - hi);
    valloc_live_[static_cast<uint32_t>(lo)] = static_cast<uint32_t>(hi - lo);
    return true;
}

void X86HybridExecutor::VirtualClaim(uint32_t va, uint32_t size, bool reserve) {
    const uint64_t lo = va & ~uint64_t{0xFFFFu};
    const uint64_t hi = (static_cast<uint64_t>(va) + std::max(size, 1u) + 0xFFFFu) & ~uint64_t{0xFFFFu};
    auto it = valloc_free_.upper_bound(static_cast<uint32_t>(lo));
    if (it != valloc_free_.begin()) --it;
    // A MEM_RESERVE that lies wholly in one free gap becomes a reservation MEM_RELEASE returns.
    if (reserve && it != valloc_free_.end() && it->first <= lo && static_cast<uint64_t>(it->first) + it->second >= hi &&
        hi <= GuestMemory::kSpan) {
        valloc_live_[static_cast<uint32_t>(lo)] = static_cast<uint32_t>(hi - lo);
    }
    while (it != valloc_free_.end() && it->first < hi) {
        const uint64_t f_lo = it->first, f_hi = f_lo + it->second;
        if (f_hi <= lo) { ++it; continue; }
        it = valloc_free_.erase(it);
        if (f_lo < lo) valloc_free_[static_cast<uint32_t>(f_lo)] = static_cast<uint32_t>(lo - f_lo);
        if (f_hi > hi) valloc_free_[static_cast<uint32_t>(hi)] = static_cast<uint32_t>(f_hi - hi);
    }
}

void X86HybridExecutor::PrintAddressSpaceStats() const {
    uint64_t v_live = 0, v_free = 0, v_largest = 0, h_live_req = 0, h_live_cap = 0, h_free_small = 0, h_free_large = 0;
    size_t h_free_small_n = 0;
    for (const auto& kv : valloc_live_) v_live += kv.second;
    for (const auto& kv : valloc_free_) { v_free += kv.second; v_largest = std::max<uint64_t>(v_largest, kv.second); }
    for (const auto& kv : heap_live_) { h_live_req += kv.second.requested; h_live_cap += kv.second.capacity; }
    for (const auto& kv : heap_free_small_) { h_free_small += uint64_t{kv.first} * kv.second.size(); h_free_small_n += kv.second.size(); }
    for (const auto& kv : heap_free_large_) h_free_large += kv.first;
    const double mb = 1.0 / (1024.0 * 1024.0);
    std::fprintf(stderr,
                 "[x86 address space] valloc live=%zu (%.1f MB) free=%zu gaps (%.1f MB, largest %.1f MB) | "
                 "heap live=%zu (%.1f MB req, %.1f MB cap) free small=%zu (%.1f MB) free large=%zu (%.1f MB) | "
                 "bump cursor=0x%08x limit=0x%08x | dynamic regions=%zu\n",
                 valloc_live_.size(), v_live * mb, valloc_free_.size(), v_free * mb, v_largest * mb, heap_live_.size(),
                 h_live_req * mb, h_live_cap * mb, h_free_small_n, h_free_small * mb, heap_free_large_.size(), h_free_large * mb,
                 heap_cursor_, heap_limit_, dynamic_regions_.size());
    // Reservation sizes, largest totals first: which allocator holds the space.
    std::map<uint32_t, std::pair<size_t, uint64_t>> by_size;
    for (const auto& kv : valloc_live_) { auto& e = by_size[kv.second]; ++e.first; e.second += kv.second; }
    std::vector<std::pair<uint32_t, std::pair<size_t, uint64_t>>> v(by_size.begin(), by_size.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
    for (size_t i = 0; i < v.size() && i < 8; ++i)
        std::fprintf(stderr, "  valloc size=0x%x x%zu = %.1f MB\n", v[i].first, v[i].second.first, v[i].second.second * mb);
}

bool X86HybridExecutor::FillGuest(uint32_t va, uint8_t value, size_t size) {
    static const std::vector<uint8_t> zeros(65536, 0);
    std::vector<uint8_t> pattern;
    const uint8_t* src = zeros.data();
    if (value != 0) {
        pattern.assign(std::min<size_t>(size, 65536), value);
        src = pattern.data();
    }
    size_t done = 0;
    while (done < size) {
        const size_t n = std::min<size_t>(size - done, 65536);
        if (!WriteGuestBytes(va + static_cast<uint32_t>(done), src, n)) return false;
        done += n;
    }
    return true;
}

uint32_t X86HybridExecutor::HeapAllocBlock(uint32_t size, bool zero) {
    const uint32_t cap = (std::max(size, 1u) + 15u) & ~15u;
    uint32_t va = 0;
    uint32_t got_cap = cap;
    if (cap <= 0x10000u) {
        auto it = heap_free_small_.find(cap);
        if (it != heap_free_small_.end() && !it->second.empty()) {
            va = it->second.back();
            it->second.pop_back();
        }
    } else {
        auto it = heap_free_large_.lower_bound(cap);
        // Best fit, but do not burn a block more than twice the size on a small request.
        if (it != heap_free_large_.end() && it->first <= cap * 2u) {
            va = it->second;
            got_cap = it->first;
            heap_free_large_.erase(it);
        }
    }
    const bool reused = (va != 0);
    if (!va) va = GuestAlloc(cap);
    if (!va) {
        // The bump heap is the only place HeapAlloc grows: operator new throws std::bad_alloc next.
        static int heap_oom_dumps = 0;
        if (heap_oom_dumps++ < 2) {
            std::fprintf(stderr, "[x86 HeapAlloc] out of guest heap space: size=0x%x\n", size);
            PrintAddressSpaceStats();
        }
        return 0;
    }
    // Fresh bump memory is already zero; reused blocks are cleared so no stale data leaks in.
    if (reused || zero) FillGuest(va, 0, got_cap);
    heap_live_[va] = HeapBlock{size, got_cap};
    if (watch_write_va_ && va <= watch_write_va_ && watch_write_va_ < va + got_cap) {
        watch_write_hits_ = 0; // a reused block starts a new life: report its writes again
        std::fprintf(stderr, "[watch] HeapAlloc va=0x%08x size=%u cap=%u reused=%d eip=0x%08x\n", va, size, got_cap, reused ? 1 : 0,
                     recent_eips_[(recent_idx_ - 1) & 15u]);
    }
    return va;
}

bool X86HybridExecutor::HeapFreeBlock(uint32_t va) {
    auto it = heap_live_.find(va);
    if (it == heap_live_.end()) return false;
    const uint32_t cap = it->second.capacity;
    if (watch_write_va_ && va <= watch_write_va_ && watch_write_va_ < va + cap) {
        std::fprintf(stderr, "[watch] HeapFree va=0x%08x cap=%u eip=0x%08x\n", va, cap, recent_eips_[(recent_idx_ - 1) & 15u]);
    }
    heap_live_.erase(it);
    if (cap <= 0x10000u) heap_free_small_[cap].push_back(va);
    else heap_free_large_.emplace(cap, va);
    return true;
}

uint32_t X86HybridExecutor::HeapBlockSize(uint32_t va) const {
    auto it = heap_live_.find(va);
    return it == heap_live_.end() ? 0xFFFFFFFFu : it->second.requested;
}

uint32_t X86HybridExecutor::HeapReAllocBlock(uint32_t va, uint32_t size, bool in_place_only, bool zero_growth) {
    if (!va) return in_place_only ? 0u : HeapAllocBlock(size, zero_growth);
    auto it = heap_live_.find(va);
    if (it == heap_live_.end()) {
        // Not ours (e.g. a static buffer): best effort, copy what the new size asks for.
        if (in_place_only) return 0u;
        const uint32_t np = HeapAllocBlock(size, zero_growth);
        if (np && size) {
            std::vector<uint8_t> tmp(size, 0);
            ReadGuestBytes(va, tmp.data(), size);
            WriteGuestBytes(np, tmp.data(), size);
        }
        return np;
    }
    const uint32_t old_req = it->second.requested;
    if (size <= it->second.capacity) {
        if (zero_growth && size > old_req) FillGuest(va + old_req, 0, size - old_req);
        it->second.requested = size;
        return va;
    }
    if (in_place_only) return 0u; // HEAP_REALLOC_IN_PLACE_ONLY: callers expect failure, not a move
    const uint32_t np = HeapAllocBlock(size, zero_growth);
    if (!np) return 0u;
    if (old_req) {
        std::vector<uint8_t> tmp(old_req, 0);
        ReadGuestBytes(va, tmp.data(), old_req);
        WriteGuestBytes(np, tmp.data(), old_req);
    }
    HeapFreeBlock(va);
    return np;
}

namespace {
bool TraceThreads() {
    static const bool on = std::getenv("MACKY_TRACE_THREADS") != nullptr;
    return on;
}

// MACKY_PROFILE=1: every 2^18 steps record the running thread, its EIP and up to four return
// addresses from the EBP chain; at process exit print the hottest EIPs and call chains.
// A leaf without a frame (strlen) shows its caller's caller first.
struct SamplingProfiler {
    bool on = std::getenv("MACKY_PROFILE") != nullptr;
    uint64_t total = 0;
    std::unordered_map<uint64_t, uint64_t> by_tid;      // tid -> samples
    std::unordered_map<std::string, uint64_t> imports;  // import name -> calls (every call, not sampled)
    std::unordered_map<uint64_t, uint64_t> by_eip;      // (tid << 32 | eip) -> samples
    std::unordered_map<std::string, uint64_t> by_chain; // "tid eip <- ret <- ret ..." -> samples
    std::unordered_map<uint32_t, uint64_t> handoffs;    // s.interp target -> calls (every call)
    std::unordered_map<uint32_t, uint64_t> guard_handoffs; // the same, handed over by the host stack guard
    ~SamplingProfiler() {
        if (!on || (total == 0 && imports.empty())) return;
        auto top = [](const auto& m, size_t n) {
            std::vector<std::pair<typename std::decay_t<decltype(m)>::key_type, uint64_t>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            if (v.size() > n) v.resize(n);
            return v;
        };
        std::fprintf(stderr, "[profile] %llu samples\n", static_cast<unsigned long long>(total));
        for (const auto& [k, c] : top(imports, 60))
            std::fprintf(stderr, "[profile] import %-32s %llu calls\n", k.c_str(), static_cast<unsigned long long>(c));
        for (const auto& [k, c] : top(handoffs, 30))
            std::fprintf(stderr, "[profile] s.interp 0x%08x %llu calls\n", k, static_cast<unsigned long long>(c));
        for (const auto& [k, c] : top(guard_handoffs, 10))
            std::fprintf(stderr, "[profile] stack guard 0x%08x %llu calls\n", k, static_cast<unsigned long long>(c));
        for (const auto& [k, c] : top(by_tid, 16))
            std::fprintf(stderr, "[profile] %5.1f%% tid=%u (thread total)\n", 100.0 * c / total, static_cast<uint32_t>(k));
        for (const auto& [k, c] : top(by_eip, 30))
            std::fprintf(stderr, "[profile] %5.1f%% tid=%u eip=0x%08x\n", 100.0 * c / total, static_cast<uint32_t>(k >> 32), static_cast<uint32_t>(k));
        for (const auto& [k, c] : top(by_chain, 40))
            std::fprintf(stderr, "[profile] %5.1f%% %s\n", 100.0 * c / total, k.c_str());
    }
};
SamplingProfiler& Profiler() {
    static SamplingProfiler p;
    return p;
}
} // namespace

void X86HybridExecutor::RegisterBuiltinShims() {
    RegisterKernelShims();
    RegisterModuleShims(); // LoadLibrary / GetModuleHandle / GetProcAddress over the guest modules
    RegisterWin32UiShims();
    RegisterWindowShims(*this);
    RegisterKernelMiscShims(*this);
    RegisterFileMutationShims(); // real RemoveDirectory{A,W}: replaces the misc stub above
    RegisterSehShims(); // RaiseException / RtlUnwind: replaces the chain-cutting RtlUnwind above
    RegisterMmioShims(*this);
    RegisterCrtPrintfShims(*this); // msvcrt sprintf family (SteamStub loader of Sims 2 Legacy)
    RegisterDxDiagShims(*this);
    RegisterDirectXShims();
    RegisterSyncShims(*this);
    RegisterChangeNotificationShims(); // waitable, never-signaled handles: replaces the misc stubs above
    RegisterTimeShims(*this); // last: real FILETIME/SYSTEMTIME, time zone, process and file times replace the older stubs
    RegisterLocaleShims(*this); // NLS (locale info, collation, code pages, date/time formats): last, so it wins over the kernel/misc versions
    // A CallGuest target returns here: restore the caller's stack, run the continuation and
    // make the interrupted import return (or chain the next guest call).
    guest_call_tramp_ = RegisterSyntheticTrampoline("__macky_guest_call_return", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        if (exec.current_thread_idx_ >= exec.threads_.size()) return false;
        auto& frames = exec.threads_[exec.current_thread_idx_].guest_calls;
        if (frames.empty()) return false;
        // Calls newer than this one whose guest code never came back (an SEH handler jumped to a
        // catch block instead of returning to RaiseException): they started deeper in the stack.
        // ESP here is one word above where the RET left it (the trampoline dispatch popped it),
        // and a live call returns at or below its own frame.esp.
        while (frames.size() > 1 && frames.back().esp + 4u < cpu.regs[4]) frames.pop_back();
        GuestThread::GuestCallFrame frame = std::move(frames.back());
        frames.pop_back();
        cpu.regs[4] = frame.esp;
        exec.override_return_va_ = frame.return_va; // `done` may redirect it (SEH CONTEXT.Eip)
        if (frame.done) frame.done(cpu, exec);
        return true;
    });
}

bool X86HybridExecutor::QueueGuestApc(uint32_t thread_handle, uint32_t pfn, uint32_t data) {
    return QueueGuestApc(thread_handle, pfn, std::vector<uint32_t>{data});
}

bool X86HybridExecutor::QueueGuestApc(uint32_t thread_handle, uint32_t pfn, std::vector<uint32_t> args) {
    const uint32_t data = args.empty() ? 0u : args[0];
    if (thread_handle == 0xFFFFFFFEu) thread_handle = CurrentThreadHandle();
    for (auto& t : threads_) {
        if (t.handle != thread_handle) continue;
        if (t.finished || !pfn) return false;
        t.apcs.emplace_back(pfn, std::move(args));
        if (TraceThreads()) std::fprintf(stderr, "[thread] apc queued tid=%u pfn=0x%08x data=0x%08x pending=%zu by tid=%u\n", t.tid, pfn, data, t.apcs.size(), CurrentThreadId());
        return true;
    }
    return false;
}

bool X86HybridExecutor::HasPendingApc() const {
    return current_thread_idx_ < threads_.size() && !threads_[current_thread_idx_].apcs.empty();
}

void X86HybridExecutor::CallGuest(uint32_t fn, std::vector<uint32_t> args, GuestCallDone done) {
    pending_call_.requested = true;
    pending_call_.fn = fn;
    pending_call_.args = std::move(args);
    pending_call_.done = std::move(done);
}

void X86HybridExecutor::DeliverPendingApcs() {
    if (current_thread_idx_ >= threads_.size()) return;
    auto& q = threads_[current_thread_idx_].apcs;
    if (q.empty()) return;
    const uint32_t pfn = q.front().first;
    std::vector<uint32_t> args = std::move(q.front().second);
    q.pop_front();
    const uint32_t data = args.empty() ? 0u : args[0];
    if (TraceThreads()) std::fprintf(stderr, "[thread] apc run tid=%u pfn=0x%08x data=0x%08x\n", CurrentThreadId(), pfn, data);
    CallGuest(pfn, std::move(args), [](HybridCpuState& cpu, X86HybridExecutor& exec) {
        cpu.regs[0] = 0xC0u; // WAIT_IO_COMPLETION once the last APC ran
        if (exec.HasPendingApc()) exec.DeliverPendingApcs();
    });
}

void X86HybridExecutor::FinishImportReturn(HybridCpuState& cpu, uint32_t return_va) {
    if (override_return_va_) {
        return_va = override_return_va_;
        override_return_va_ = 0;
    }
    if (!pending_call_.requested || current_thread_idx_ >= threads_.size()) {
        pending_call_.requested = false;
        cpu.eip = return_va;
        return;
    }
    PendingGuestCall call = std::move(pending_call_);
    pending_call_ = PendingGuestCall{};
    GuestThread::GuestCallFrame frame;
    frame.return_va = return_va;
    frame.esp = cpu.regs[4];
    frame.done = std::move(call.done);
    threads_[current_thread_idx_].guest_calls.push_back(std::move(frame));
    for (auto it = call.args.rbegin(); it != call.args.rend(); ++it) Push32(cpu, *it);
    Push32(cpu, guest_call_tramp_);
    cpu.eip = call.fn;
}

// Guest CPU speed as the game perceives it: ~1000 instructions per microsecond, a 2008-era
// PC. It must not be the interpreter's speed (~50/us): at that rate real-time work such as
// audio mixing needs more than 100% of the virtual CPU and starves every other thread.
constexpr uint64_t kStepsPerMicro = 1000;

X86HybridExecutor::LiveProbe X86HybridExecutor::ProbeLive() const {
    LiveProbe p;
    p.steps = __atomic_load_n(&current_step_, __ATOMIC_RELAXED);
    const size_t idx = __atomic_load_n(&recent_idx_, __ATOMIC_RELAXED);
    p.last_eip = __atomic_load_n(&recent_eips_[(idx - 1) & 15u], __ATOMIC_RELAXED);
    p.native_calls = __atomic_load_n(&lifted_stats_.native_calls, __ATOMIC_RELAXED);
    return p;
}

uint64_t X86HybridExecutor::PeekVirtualMicros() const {
    return std::max(current_step_ / kStepsPerMicro + clock_offset_us_, last_clock_us_);
}

void X86HybridExecutor::SleepCurrentThread(uint64_t micros) {
    // A busy lead (rule 3) is not part of the sleep: drop it before fixing the wake time, or the
    // sleeper would wait the lead out on top of what it asked.
    if (clock_policy_ == ClockPolicy::kWallSync) HoldLeadToWall(WallVirtualMicros());
    if (current_thread_idx_ < threads_.size() && micros > 0) {
        const uint64_t now = PeekVirtualMicros();
        threads_[current_thread_idx_].wake_us = (micros >= UINT64_MAX - now) ? UINT64_MAX : now + micros;
        threads_[current_thread_idx_].block_deadline_us = UINT64_MAX;
    }
    // A wait: the time the host spent beyond the virtual clock passes now. The wake time was
    // fixed first (the caller computed `micros` from the clock before the catch-up), so a sleep
    // that real time already covered ends at once, as a late Sleep on Windows does.
    if (clock_policy_ == ClockPolicy::kWallSync) SyncToWall();
    RequestYield();
}

// ClockPolicy::kWallSync (see the header). Caps: one catch-up adds at most kMaxCatchUpUs (a host
// hitch longer than that, e.g. a debugger stop or a cold compile inside an import, is forgiven
// instead of handing the guest one giant frame); a lead over the wall above kMaxLeadUs is
// forgiven at idle instead of freezing the guest to pay it back. kMaxBusyLeadUs is how far busy
// work may carry the clock past the wall before rule (3) takes it back: far below the audio pump's
// 10 ms tick and 50 ms pending cap, and enough that a fast loop reads its steps between syncs.
// kIdleChunkUs bounds one host sleep while some thread is blocked (its wait may be satisfied by
// host input meanwhile).
namespace {
constexpr uint64_t kMaxCatchUpUs = 250000;
constexpr uint64_t kMaxLeadUs = 250000;
constexpr uint64_t kMaxBusyLeadUs = 1000;
constexpr uint64_t kIdleChunkUs = 2000;
constexpr uint64_t kIdleSleepSliceUs = 10000; // all asleep: wake this often to honor RequestStop
} // namespace

int64_t X86HybridExecutor::HostMicros() {
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    const uint64_t ticks = mach_absolute_time();
    return static_cast<int64_t>(static_cast<unsigned __int128>(ticks) * tb.numer / (static_cast<uint64_t>(tb.denom) * 1000u));
}

// Rule (3): the clock is steps / 1000 + offset, so a host that runs more than 1000 guest
// instructions per real microsecond (native ARM64 code: 1.0-1.7G steps/s in Sims 2 while loading
// or moving the camera) carried guest time ahead of real time while busy, and nothing took it back
// until every thread idled. Sims 2 measured virt/wall 1.27-1.92 for 5 s windows (2026-12-07): the
// game ran fast, and the audio pump, which never waits under this policy, dropped every ms of the
// lead as cuts with fades (music crackling at every load, "damaged" while moving the camera).
// A faster host is a faster CPU, not a faster clock: the offset gives the lead back. It may go
// "negative" (steps / 1000 alone past the wall): unsigned arithmetic is modular and the sum stays
// >= last_clock_us_ >= 0, so the clock never moves backwards.
void X86HybridExecutor::HoldLeadToWall(int64_t wall) {
    const int64_t limit = wall + static_cast<int64_t>(kMaxBusyLeadUs);
    const uint64_t raw = current_step_ / kStepsPerMicro + clock_offset_us_;
    if (limit >= 0 && raw <= static_cast<uint64_t>(limit)) return;
    const uint64_t target = std::max<uint64_t>(limit > 0 ? static_cast<uint64_t>(limit) : 0u, last_clock_us_);
    if (raw <= target) return;
    clock_offset_us_ -= raw - target;
    clock_sync_stats_.held_us += raw - target;
}

void X86HybridExecutor::SyncToWall() {
    const int64_t wall = WallVirtualMicros();
    HoldLeadToWall(wall);
    const uint64_t now = PeekVirtualMicros();
    if (wall <= static_cast<int64_t>(now)) return;
    uint64_t lag = static_cast<uint64_t>(wall) - now;
    if (lag > kMaxCatchUpUs) {
        wall_anchor_us_ += static_cast<int64_t>(lag - kMaxCatchUpUs);
        clock_sync_stats_.forgiven_us += lag - kMaxCatchUpUs;
        lag = kMaxCatchUpUs;
    }
    clock_offset_us_ += lag;
    ++clock_sync_stats_.catchups;
    clock_sync_stats_.catchup_us += lag;
}

// Every live thread is idle and the next event is `target`. Returns where the clock may jump:
// `target` once the wall has reached it. All asleep: nothing but time can wake anyone, so the host
// sleeps the whole way (in slices, for RequestStop). Some thread blocked: one short host sleep,
// then the blocked waits retry (host input may satisfy them) and the scheduler comes back here.
uint64_t X86HybridExecutor::PaceIdleToWall(uint64_t now, uint64_t target, bool all_asleep) {
    int64_t wall = WallVirtualMicros();
    if (static_cast<int64_t>(now) > wall + static_cast<int64_t>(kMaxLeadUs)) {
        const int64_t excess = static_cast<int64_t>(now) - wall - static_cast<int64_t>(kMaxLeadUs);
        wall_anchor_us_ -= excess;
        clock_sync_stats_.forgiven_us += static_cast<uint64_t>(excess);
        wall += excess;
    }
    if (static_cast<int64_t>(target) <= wall) return target;
    const int64_t start = HostMicros();
    do {
        if (StopRequested()) { wall = static_cast<int64_t>(target); break; }
        const uint64_t gap = static_cast<uint64_t>(static_cast<int64_t>(target) - wall);
        const uint64_t chunk = std::min<uint64_t>(gap, all_asleep ? kIdleSleepSliceUs : kIdleChunkUs);
        usleep(static_cast<useconds_t>(chunk));
        wall = WallVirtualMicros();
    } while (all_asleep && wall < static_cast<int64_t>(target));
    ++clock_sync_stats_.idle_waits;
    clock_sync_stats_.idle_wait_us += static_cast<uint64_t>(HostMicros() - start);
    if (all_asleep || wall >= static_cast<int64_t>(target)) return target;
    return std::max<uint64_t>(now, static_cast<uint64_t>(std::max<int64_t>(wall, 0)));
}

uint64_t X86HybridExecutor::VirtualMicros() {
    const bool wall = clock_policy_ == ClockPolicy::kWallSync;
    if (wall) SyncToWall();
    uint64_t us = current_step_ / kStepsPerMicro + clock_offset_us_;
    if (us <= last_clock_us_) {
        // Strictly increasing (callers divide by deltas), so a query in the same microsecond
        // adds 1 us. Deterministic: a loop polling the clock thus moves it 1 us per query, ahead
        // of real time. Wall sync: that +1 us may not outrun the wall, so a query costs at least
        // one host microsecond (as QueryPerformanceCounter on the ACPI/HPET timers of 2008 did,
        // ~1 us): a busy wait on the clock ends after its real duration, not 10x sooner.
        if (wall) {
            while (HostMicros() <= last_query_host_us_) {
            }
            SyncToWall();
            us = current_step_ / kStepsPerMicro + clock_offset_us_;
        }
        if (us <= last_clock_us_) us = last_clock_us_ + 1;
    }
    last_clock_us_ = us;
    if (wall) last_query_host_us_ = HostMicros();
    return us;
}

bool X86HybridExecutor::DispatchWrappedImport(const std::string& func_name, HybridCpuState& cpu) {
    auto it = import_handlers_.find(func_name);
    if (it == import_handlers_.end()) {
        return false;
    }
    return RunImportHandler(*it, func_name, cpu);
}

bool X86HybridExecutor::DispatchWrappedImport(TrampSlot& slot, HybridCpuState& cpu) {
    if (!slot.entry) { // handler registered after the trampoline was mapped: resolve once by name
        auto it = import_handlers_.find(*slot.name);
        if (it == import_handlers_.end()) return false;
        slot.entry = &*it;
    }
    const TrampSlot local = slot; // `slot` may move if the handler grows tramp_slots_
    return RunImportHandler(*local.entry, *local.name, cpu);
}

void X86HybridExecutor::OnDecryptedCodeReached() {
    __atomic_store_n(&decrypted_reached_, true, __ATOMIC_RELEASE);
    const PeSection* text = pe_ ? pe_->FindSectionByName(".text") : nullptr;
    DropMemoryModules(0); // the protection's module did its work; the exe's own module takes the entry bitmap
    if (!text || text->raw_size == 0) return;
    std::vector<uint8_t> live(text->raw_size);
    if (!ReadGuestBytes(image_base_ + text->virtual_address, live.data(), live.size())) return;
    if (!text_modified_) {
        const uint8_t* file = pe_->DataAtVa(image_base_ + text->virtual_address, text->raw_size);
        text_modified_ = !file || std::memcmp(file, live.data(), live.size()) != 0;
        if (!text_modified_) return; // an exe whose .text was never encrypted
    }
    const uint32_t live_hash = SnapshotBytesHash(live.data(), live.size());
    if (!decrypted_snapshot_path_.empty()) {
        ImageSnapshot old;
        const bool same = ReadImageSnapshot(decrypted_snapshot_path_, &old) && old.ranges.size() == 1 &&
                          old.ranges[0].rva == text->virtual_address &&
                          SnapshotBytesHash(old.ranges[0].bytes.data(), old.ranges[0].bytes.size()) == live_hash;
        if (!same) {
            ImageSnapshot snap;
            snap.image_base = image_base_;
            snap.ranges.push_back({text->virtual_address, live});
            std::string err;
            if (WriteImageSnapshot(decrypted_snapshot_path_, snap, &err))
                std::fprintf(stderr, "[x86] .text decrypted by the protection in this run: snapshot for the lifter at %s (this Mac only)\n",
                             decrypted_snapshot_path_.c_str());
            else
                std::fprintf(stderr, "[x86] cannot save the decrypted .text snapshot: %s\n", err.c_str());
        }
    }
    for (const DeferredLifted& d : deferred_lifted_) {
        if (d.text_rva == text->virtual_address && d.text_size == text->raw_size && d.text_hash == live_hash) {
            RegisterLiftedFunctions(d.call, d.entries);
            std::fprintf(stderr, "[x86] deferred native module on: %zu functions (live .text matches its snapshot)\n", d.entries.size());
        } else {
            std::fprintf(stderr, "[x86] deferred native module stays off: the live .text differs from its snapshot\n");
        }
    }
    deferred_lifted_.clear();
}

bool X86HybridExecutor::RunImportHandler(std::pair<const std::string, ImportHandler>& entry, const std::string& func_name,
                                         HybridCpuState& cpu) {
    if (memory_module_translator_ && !decrypted_reached_) MaybeTranslateMemoryModule(import_return_va_);
    // First import from the exe's own .text after the protection rewrote it: its code now exists. Native code
    // of a memory module writes .text without the interpreter seeing it.
    if (!decrypted_reached_ && (text_modified_ || memory_modules_translated_ != 0) && (!decrypted_snapshot_path_.empty() || !deferred_lifted_.empty()) &&
        import_return_va_ - text_va_start_ < text_va_end_ - text_va_start_)
        OnDecryptedCodeReached();
    auto* it = &entry;
    if (Profiler().on) ++Profiler().imports[func_name];
    // MACKY_TRACE_IMPORTS_FROM=<step>: every import from that virtual step on, with its thread,
    // call site, first stack words (arguments) and result. Blocked retries print once.
    static const uint64_t trace_from = [] {
        const char* e = std::getenv("MACKY_TRACE_IMPORTS_FROM");
        return e ? std::strtoull(e, nullptr, 0) : UINT64_MAX;
    }();
    static const uint32_t trace_tid = [] { // MACKY_TRACE_IMPORTS_TID: only that thread
        const char* e = std::getenv("MACKY_TRACE_IMPORTS_TID");
        return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0u;
    }();
    uint32_t args[4]{};
    const bool trace = current_step_ >= trace_from && (trace_tid == 0 || CurrentThreadId() == trace_tid);
    if (trace) for (uint32_t k = 0; k < 4; ++k) ReadGuestU32(cpu.regs[4] + 4u * k, args[k]);
    const bool was_blocked = current_thread_idx_ < threads_.size() && threads_[current_thread_idx_].blocked_since_us != 0;
    dispatching_import_ = it->first.c_str();
    const bool ok = it->second(cpu, *this);
    dispatching_import_ = nullptr;
    if (trace && !(import_retry_requested_ && was_blocked)) {
        std::fprintf(stderr, "[import] step=%llu t=%.3f tid=%u %s(%08x %08x %08x %08x) ret=0x%08x -> eax=0x%08x%s\n",
                     static_cast<unsigned long long>(current_step_), static_cast<double>(PeekVirtualMicros()) / 1e6, CurrentThreadId(),
                     func_name.c_str(), args[0], args[1], args[2], args[3], import_return_va_, cpu.regs[0],
                     import_retry_requested_ ? " BLOCKED" : "");
    }
    return ok;
}

bool X86HybridExecutor::WriteStaticCacheIfDecrypted(const PeImage& pe, HybridRunResult& result) {
    if (cache_dir_.empty() || text_va_end_ <= text_va_start_) {
        return false;
    }

    // Build a temporary PeImage copy with decrypted .text bytes in RAM?
    // Even simpler: save the decrypted .text binary blob + lifted C++ source to cache_dir_
    std::error_code ec;
    fs::create_directories(cache_dir_, ec);

    std::ostringstream fname;
    fname << "cache_0x" << std::hex << std::setw(8) << std::setfill('0') << pe.ImageBase() << ".bin";
    const fs::path bin_path = fs::path(cache_dir_) / fname.str();

    const size_t text_sz = text_va_end_ - text_va_start_;
    std::vector<uint8_t> decrypted_text(text_sz);
    if (!ReadGuestBytes(text_va_start_, decrypted_text.data(), text_sz)) {
        return false;
    }

    std::ofstream out(bin_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(decrypted_text.data()), static_cast<std::streamsize>(decrypted_text.size()));
    result.cache_file_path = bin_path.string();
    return true;
}

uint32_t X86HybridExecutor::SpawnThread(uint32_t start_va, uint32_t param, uint32_t creation_flags, uint32_t& out_tid) {
    const uint32_t stack_sz = 64u * 1024u;
    const uint32_t stack_base = GuestAlloc(stack_sz);
    if (stack_base == 0) {
        return 0u;
    }
    GuestThread t;
    t.tid = next_tid_++;
    t.handle = 0x320u + ((t.tid - 1002u) % 0xC0u);
    t.suspend_count = (creation_flags & 0x00000004u) != 0 ? 1u : 0u; // CREATE_SUSPENDED
    t.suspended = t.suspend_count > 0;
    t.cpu.eip = start_va;
    t.cpu.regs[4] = stack_base + stack_sz - 16u;
    Push32(t.cpu, param);
    Push32(t.cpu, kReturnSentinel);
    // Its own TEB: copy of the creator's, then the per-thread fields reset.
    t.teb_page.assign(TebHost(), TebHost() + kTebPageSize);
    auto put = [&](uint32_t off, uint32_t v) { std::memcpy(t.teb_page.data() + off, &v, 4); };
    put(0x00u, 0xFFFFFFFFu);           // NtTib.ExceptionList: no SEH frame yet
    put(0x04u, stack_base + stack_sz); // NtTib.StackBase
    put(0x08u, stack_base);            // NtTib.StackLimit
    put(0x24u, t.tid);                 // ClientId.UniqueThread
    put(0x34u, 0u);                    // LastErrorValue
    std::memset(t.teb_page.data() + kTebTlsSlots, 0, 64u * 4u);
    put(kTebFlsData, 0u);              // FlsData: the thread's first FlsSetValue allocates its own array
    // Implicit TLS: a fresh copy of the template block behind a one-entry pointer array.
    // Slot 0 is the exe's; guest DLLs with implicit TLS (LoadGuestDll) have their own index after it.
    const uint32_t tls_slots = std::max<uint32_t>(4u, next_dll_tls_index_);
    const uint32_t tls_array = GuestAlloc(4u * tls_slots);
    const uint32_t tls_block = GuestAlloc(tls_block_size_);
    if (tls_array && tls_block) {
        if (!tls_template_.empty()) WriteGuestBytes(tls_block, tls_template_.data(), tls_template_.size());
        WriteGuestU32(tls_array, tls_block);
        for (const DllTls& d : dll_tls_) {
            const uint32_t b = GuestAlloc(std::max<uint32_t>(d.size, 4u));
            if (!b) continue;
            if (!d.init.empty()) WriteGuestBytes(b, d.init.data(), d.init.size());
            WriteGuestU32(tls_array + 4u * d.index, b);
        }
        put(0x2Cu, tls_array);         // ThreadLocalStoragePointer
    }
    if (TraceThreads()) std::fprintf(stderr, "[thread] create tid=%u start=0x%08x param=0x%08x flags=0x%x by tid=%u\n", t.tid, start_va, param, creation_flags, CurrentThreadId());
    threads_.push_back(t);
    out_tid = t.tid;
    return t.handle;
}

uint32_t X86HybridExecutor::ResumeGuestThread(uint32_t handle) {
    if (handle == 0xFFFFFFFEu) handle = CurrentThreadHandle();
    for (auto& t : threads_) {
        if (t.handle == handle) {
            const uint32_t prev = t.suspend_count;
            if (t.suspend_count > 0) --t.suspend_count;
            t.suspended = t.suspend_count > 0;
            if (TraceThreads()) std::fprintf(stderr, "[thread] resume tid=%u count=%u->%u\n", t.tid, prev, t.suspend_count);
            return prev;
        }
    }
    return 0xFFFFFFFFu;
}

uint32_t X86HybridExecutor::SuspendGuestThread(uint32_t handle) {
    if (handle == 0xFFFFFFFEu) handle = CurrentThreadHandle();
    for (auto& t : threads_) {
        if (t.handle == handle) {
            const uint32_t prev = t.suspend_count;
            if (!t.finished) ++t.suspend_count;
            t.suspended = t.suspend_count > 0;
            if (TraceThreads()) std::fprintf(stderr, "[thread] suspend tid=%u count=%u->%u\n", t.tid, prev, t.suspend_count);
            // Suspending yourself takes effect at once.
            if (&t == &threads_[current_thread_idx_] && t.suspended) RequestYield();
            return prev;
        }
    }
    return 0xFFFFFFFFu;
}

bool X86HybridExecutor::TerminateGuestThread(uint32_t handle, uint32_t exit_code) {
    for (size_t i = 0; i < threads_.size(); ++i) {
        GuestThread& t = threads_[i];
        if (t.handle != handle) continue;
        if (TraceThreads()) std::fprintf(stderr, "[thread] terminate tid=%u code=%u by tid=%u\n", t.tid, exit_code, CurrentThreadId());
        if (!t.finished) {
            t.finished = true;
            t.exit_code = exit_code;
        }
        return true;
    }
    return false;
}

uint32_t X86HybridExecutor::CurrentThreadHandle() const {
    return (current_thread_idx_ < threads_.size()) ? threads_[current_thread_idx_].handle : 0x31Fu;
}

uint32_t X86HybridExecutor::ThreadExitCode(uint32_t handle) const {
    for (const auto& t : threads_) {
        if (t.handle == handle) return t.exit_code;
    }
    return 0;
}

int X86HybridExecutor::ThreadHandleState(uint32_t handle) const {
    for (const auto& t : threads_) {
        if (t.handle == handle) return t.finished ? 1 : 0;
    }
    return -1;
}

void X86HybridExecutor::RequestYield() {
    yield_requested_ = true;
}

uint32_t X86HybridExecutor::CurrentThreadId() const {
    return (current_thread_idx_ < threads_.size()) ? threads_[current_thread_idx_].tid : 1001u;
}

// ---------------------------------------------------------------------------------------------
// Lifted ARM64 modules: native calls, s.interp and s.import_call
// ---------------------------------------------------------------------------------------------

void X86HybridExecutor::RegisterLiftedFunctions(LiftedCallFn call, const std::vector<uint32_t>& entries) {
    if (!call) return;
    for (uint32_t va : entries) lifted_fns_[va] = call;
    RebuildLiftedBitmap();
}

void X86HybridExecutor::RebuildLiftedBitmap() {
    // Bitmap over [min, max] of every registered VA: RunLoop tests one bit per interpreted
    // instruction and only hashes into lifted_fns_ when it is set (function entries).
    uint32_t lo = UINT32_MAX, hi = 0;
    for (const auto& [va, fn] : lifted_fns_) { lo = std::min(lo, va); hi = std::max(hi, va); }
    lifted_lo_ = lo;
    lifted_bits_.assign(lifted_fns_.empty() ? 0 : ((hi - lo) >> 6) + 1u, 0);
    for (const auto& [va, fn] : lifted_fns_) lifted_bits_[(va - lo) >> 6] |= 1ull << ((va - lo) & 63u);
}

X86HybridExecutor::~X86HybridExecutor() {
    // RunFromEntry always unwinds its fibers before returning; this only frees what is left
    // if it never got that far (an exception escaped it).
    for (HostFiber& f : fibers_) {
        if (f.stack) munmap(f.stack, f.stack_size);
    }
    lifted_fns_.clear();
    for (void* h : lifted_modules_) dlclose(h);
}

bool X86HybridExecutor::LoadLiftedModule(const std::string& dylib_path, std::string& error_out) {
    if (!pe_) {
        error_out = "LoadLiftedModule before LoadPe";
        return false;
    }
    void* h = dlopen(dylib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* e = dlerror();
        error_out = std::string("dlopen: ") + (e ? e : dylib_path);
        return false;
    }
    struct Closer {
        void* h;
        ~Closer() { if (h) dlclose(h); }
    } closer{h};
    auto sym = [&](const char* name) { return dlsym(h, name); };
    auto abi = reinterpret_cast<uint32_t (*)()>(sym("macky_module_abi_version"));
    auto image_hash = reinterpret_cast<uint32_t (*)()>(sym("macky_module_image_hash"));
    auto count = reinterpret_cast<size_t (*)()>(sym("macky_module_entry_count"));
    auto entries = reinterpret_cast<const uint32_t* (*)()>(sym("macky_module_entries"));
    auto call = reinterpret_cast<LiftedCallFn>(sym("macky_module_call"));
    if (!abi || !image_hash || !count || !entries || !call) {
        error_out = "not a macky_recomp module (missing macky_module_* exports): " + dylib_path;
        return false;
    }
    if (abi() != X86StaticLifter::ModuleAbiVersion()) {
        std::ostringstream oss;
        oss << "module ABI 0x" << std::hex << abi() << " != runtime 0x" << X86StaticLifter::ModuleAbiVersion()
            << " (rebuild it with this macky_recomp)";
        error_out = oss.str();
        return false;
    }
    if (image_hash() != X86StaticLifter::ImageCodeHash(*pe_)) {
        // A protected exe: the module may come from the code the protection decrypts in memory
        // (macky_recomp --image-snapshot). Then it waits for that code to exist in this run.
        ImageSnapshot snap;
        PeImage decrypted = *pe_;
        const PeSection* text = pe_->FindSectionByName(".text");
        if (decrypted_snapshot_path_.empty() || !text || !ReadImageSnapshot(decrypted_snapshot_path_, &snap) ||
            !ApplyImageSnapshot(decrypted, snap) || image_hash() != X86StaticLifter::ImageCodeHash(decrypted)) {
            error_out = "module was built for another executable (code hash mismatch)";
            return false;
        }
        DeferredLifted d;
        d.call = reinterpret_cast<LiftedCallFn>(sym("macky_module_call"));
        const uint32_t* list = entries();
        d.entries.assign(list, list + count());
        d.text_rva = text->virtual_address;
        d.text_size = text->raw_size;
        const uint8_t* bytes = decrypted.DataAtVa(pe_->ImageBase() + text->virtual_address, text->raw_size);
        d.text_hash = bytes ? SnapshotBytesHash(bytes, text->raw_size) : 0u;
        deferred_lifted_.push_back(std::move(d));
        lifted_modules_.push_back(h);
        closer.h = nullptr;
        error_out = "deferred until the protection decrypts .text in this run";
        return true;
    }
    const uint32_t* list = entries();
    const auto base_hash = reinterpret_cast<uint32_t (*)()>(sym("macky_module_base_hash"));
    const auto set_base = reinterpret_cast<void (*)(LiftedCallFn)>(sym("macky_module_set_base"));
    if (base_hash && set_base) {
        const auto base = std::find_if(loaded_modules_.begin(), loaded_modules_.end(),
                                       [&](const LoadedModule& m) { return m.entries_hash == base_hash(); });
        if (base == loaded_modules_.end()) {
            error_out = "complement of a module that is not loaded (load its base first, or rebuild it with --complement-of)";
            return false;
        }
        set_base(base->call);
    }
    loaded_modules_.push_back({X86StaticLifter::EntriesHash(list, count()), call});
    RegisterLiftedFunctions(call, std::vector<uint32_t>(list, list + count()));
    lifted_modules_.push_back(h);
    closer.h = nullptr;
    error_out.clear();
    return true;
}

void X86HybridExecutor::SyncToLifted(const HybridCpuState& cpu, macky_lifted::X86State& s) {
    s.eax = cpu.regs[0]; s.ecx = cpu.regs[1]; s.edx = cpu.regs[2]; s.ebx = cpu.regs[3];
    s.esp = cpu.regs[4]; s.ebp = cpu.regs[5]; s.esi = cpu.regs[6]; s.edi = cpu.regs[7];
    s.eip = cpu.eip;
    s.cf = cpu.cf; s.zf = cpu.zf; s.sf = cpu.sf; s.of = cpu.of; s.af = cpu.af; s.df = cpu.df;
    s.set_pf(cpu.pf);
    s.eflags_extra = cpu.eflags_extra;
    std::memcpy(s.st, cpu.st, sizeof(s.st));
    s.top = cpu.top & 7;
    s.fpu_cw = cpu.fpu_cw;
    s.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x3800u); // TOP lives in s.top
    static_assert(sizeof(macky_lifted::X86State::xmm) == sizeof(HybridCpuState::xmm), "XMM layout");
    std::memcpy(s.xmm, cpu.xmm, sizeof(s.xmm));
    static_assert(sizeof(macky_lifted::X86State::mm) == sizeof(HybridCpuState::mm), "MMX layout");
    std::memcpy(s.mm, cpu.mm, sizeof(s.mm));
}

void X86HybridExecutor::SyncFromLifted(const macky_lifted::X86State& s, HybridCpuState& cpu) {
    cpu.regs[0] = s.eax; cpu.regs[1] = s.ecx; cpu.regs[2] = s.edx; cpu.regs[3] = s.ebx;
    cpu.regs[4] = s.esp; cpu.regs[5] = s.ebp; cpu.regs[6] = s.esi; cpu.regs[7] = s.edi;
    cpu.eip = s.eip;
    cpu.cf = s.cf; cpu.zf = s.zf; cpu.sf = s.sf; cpu.of = s.of; cpu.af = s.af; cpu.df = s.df;
    cpu.pf = s.pf();
    cpu.eflags_extra = s.eflags_extra;
    std::memcpy(cpu.st, s.st, sizeof(cpu.st));
    cpu.top = s.top & 7;
    cpu.fpu_cw = s.fpu_cw;
    cpu.fpu_sw = s.fpu_status();
    std::memcpy(cpu.xmm, s.xmm, sizeof(cpu.xmm));
    std::memcpy(cpu.mm, s.mm, sizeof(cpu.mm));
}

void X86HybridExecutor::BindLiftedState(macky_lifted::X86State& s) {
    // Lifted code addresses guest memory as guest_mem + va: the flat 4 GB space starts at VA 0.
    s.guest_mem = memory_.data();
    s.fs_base = kTebBase;
    s.interp = &X86HybridExecutor::LiftedInterpHook;
    s.import_call = &X86HybridExecutor::LiftedImportHook;
    s.preempt = &X86HybridExecutor::LiftedPreemptHook;
    s.host = this;
}

bool X86HybridExecutor::CallLifted(HybridCpuState& cpu, uint64_t& step, LiftedCallFn fn) {
    macky_lifted::X86State s;
    BindLiftedState(s);
    SyncToLifted(cpu, s);
    s.preempt_at = PreemptAt(step);
    // Lifted -> lifted calls nest host frames: past this they go to the interpreter (the same
    // reserve RunLoop keeps before it enters native code).
    s.host_stack_guard = host_stack_low_ ? host_stack_low_ + kHostStackReserve : 0;
    lifted_frames_.push_back(LiftedFrame{&cpu, step, fn, 0, cpu.regs[4], cpu.eip});
    struct PopFrame {
        std::vector<LiftedFrame>& frames;
        bool& watch;
        ~PopFrame() {
            frames.pop_back();
            if (frames.empty()) watch = false;
        }
    } pop{lifted_frames_, seh_watch_lifted_};
    try {
        if (!fn(&s, cpu.eip)) return false;
    } catch (LiftedAbandon& a) {
        // A catch block above this frame took over (SEH): the interpreter goes on from there.
        ++lifted_stats_.native_calls;
        cpu = a.cpu;
        step = a.step;
        current_step_ = step;
        return true;
    }
    if (pending_unwind_.kind != PendingUnwind::kNone) {
        // An outer sentinel: RunLoop takes it on to its RunNested (uncounted, as when it was thrown through here).
        if (pending_unwind_.kind == PendingUnwind::kOuterSentinel) return true;
        // The same as the catch above, without the exception: the frames in between returned.
        ++lifted_stats_.native_calls;
        pending_unwind_.kind = PendingUnwind::kNone;
        ++lifted_stats_.abandon_returns;
        cpu = pending_unwind_.cpu;
        step = pending_unwind_.step;
        current_step_ = step;
        return true;
    }
    ++lifted_stats_.native_calls;
    SyncFromLifted(s, cpu); // eip = the return address its RET popped
    step += s.icount;
    current_step_ = step;
    return true;
}

bool X86HybridExecutor::IsInGuestStack(uint32_t va) {
    const uint8_t* teb = TebHost();
    if (!teb) return false;
    uint32_t base = 0, limit = 0; // TEB.NtTib.StackBase / StackLimit of the running thread
    std::memcpy(&base, teb + 4, 4);
    std::memcpy(&limit, teb + 8, 4);
    return va >= limit && va <= base;
}

bool X86HybridExecutor::IsReturnAddressSlotValue(uint32_t v) const {
    if (v == kReturnSentinel || (v & 0xFFFF0000u) == kNativeReturnBase) return true; // ours
    if (v - kTrampolineBase < kTrampolineSpan) return true;                           // import / guest-call return stubs
    if (!pe_) return false;
    const uint32_t rva = v - pe_->ImageBase();
    for (const auto& sec : pe_->Sections()) {
        if (!(sec.characteristics & 0x20000020u)) continue; // MEM_EXECUTE | CNT_CODE
        if (rva >= sec.virtual_address && rva - sec.virtual_address < std::max(sec.virtual_size, sec.raw_size)) return FollowsCall(v);
    }
    return false;
}

bool X86HybridExecutor::FollowsCall(uint32_t va) const {
    // A code section also holds data: Sims2EP9.exe pushes 0x1eb5c5a, a record inside .securom, as an
    // argument and jumps to 0x562901. Only a call right before the address makes it a return address;
    // for the rest (a pushed continuation too) InterpFromLifted's run without a sentinel is right.
    uint8_t b[7]{};
    if (!ReadGuestBytes(va - 7u, b, sizeof(b))) return false;
    if (b[2] == 0xE8) return true;                                           // call rel32
    const auto is_call = [&](size_t len) {                                   // call r/m32: FF /2 of that length
        const uint8_t* p = b + 7 - len;
        if (p[0] != 0xFF || ((p[1] >> 3) & 7u) != 2u) return false;
        const uint8_t mod = p[1] >> 6, rm = p[1] & 7u;
        size_t n = 2;
        if (mod != 3 && rm == 4) n += 1 + ((mod == 0 && (p[2] & 7u) == 5u) ? 4u : 0u);
        if (mod == 1) n += 1;
        if (mod == 2 || (mod == 0 && rm == 5)) n += 4;
        return n == len;
    };
    return is_call(2) || is_call(3) || is_call(4) || is_call(6) || is_call(7);
}

std::string X86HybridExecutor::DescribePlantedSentinels(const std::string& error) const {
    if (error.find("0xdeae") == std::string::npos && error.find("sentinel") == std::string::npos) return {};
    std::ostringstream oss;
    oss << " [sentinels planted, latest first (slot: value it replaced, handed to, esp, native entry):" << std::hex;
    for (uint32_t i = 1; i <= planted_.size() && i <= planted_idx_; ++i) {
        const PlantedSentinel& p = planted_[(planted_idx_ - i) & 63u];
        oss << " " << p.stop << "@" << p.slot << ":" << p.old_value << ",eip=" << p.eip << ",esp=" << p.esp << ",fn=" << p.entry_va;
    }
    oss << "]";
    return oss.str();
}

uint32_t X86HybridExecutor::NextNativeReturnSentinel() const {
    return kNativeReturnBase + 4u * (nested_depth_ + 1u);
}

void X86HybridExecutor::ThrowPendingUnwind() {
    const PendingUnwind p = pending_unwind_;
    pending_unwind_.kind = PendingUnwind::kNone;
    if (p.kind == PendingUnwind::kAbandon) {
        ++lifted_stats_.abandon_throws;
        throw LiftedAbandon{p.cpu, p.step};
    }
    if (p.kind != PendingUnwind::kOuterSentinel) std::abort();
    ++lifted_stats_.outer_throws;
    throw OuterSentinelReturn{p.sentinel, p.cpu, p.step};
}

uint64_t X86HybridExecutor::RunNested(HybridCpuState& cpu, uint64_t first_step, uint32_t stop, uint32_t stop_above_esp) {
    if (nested_depth_ >= 0x3FFEu) {
        HybridRunResult r;
        r.error = "Too many nested lifted / interpreter frames";
        r.steps_executed = first_step;
        throw LiftedUnwind{std::move(r), cpu, false};
    }
    struct Depth {
        uint32_t& d;
        uint32_t& stop_esp;
        const uint32_t saved_stop_esp;
        Depth(uint32_t& v, uint32_t& se, uint32_t now) : d(v), stop_esp(se), saved_stop_esp(se) { ++d; se = now; }
        ~Depth() { --d; stop_esp = saved_stop_esp; }
    } depth(nested_depth_, nested_stop_esp_, stop_above_esp);
    bool stopped = false;
    HybridRunResult r;
    try {
        r = RunLoop(cpu, first_step, stop, &stopped);
    } catch (OuterSentinelReturn& o) {
        if (o.sentinel != stop) throw; // planted further out
        cpu = o.cpu;
        stopped = true;
        r.halted_cleanly = true;
        r.steps_executed = o.step;
        ++lifted_stats_.abandoned_frames;
    }
    if (pending_unwind_.kind != PendingUnwind::kNone) {
        if (pending_unwind_.kind != PendingUnwind::kOuterSentinel || pending_unwind_.sentinel != stop) {
            return 0; // planted further out, or an abandon: the caller (a hook) passes it on
        }
        pending_unwind_.kind = PendingUnwind::kNone; // ours: as if its RET had come
        cpu = pending_unwind_.cpu;
        stopped = true;
        r.halted_cleanly = true;
        r.steps_executed = pending_unwind_.step;
        ++lifted_stats_.abandoned_frames;
        ++lifted_stats_.outer_returns;
    }
    if (!stopped) {
        const bool resume = r.error.empty() && !r.halted_cleanly && cpu.eip == kReturnSentinel;
        throw LiftedUnwind{std::move(r), cpu, resume};
    }
    return r.steps_executed - first_step;
}

// MACKY_TRACE_STALL=<virtual seconds>: when the virtual CPU idles, a thread blocked in the same
// import with no deadline for longer than that prints, once per wait, the import, the stack words
// under it (interpreted CALL: args from [esp]; lifted call: return address, then args) and the
// state of every thread. Finds deadlocks the progress lines cannot show (a blocked thread never
// reaches them).
void X86HybridExecutor::ReportStalledThreads(uint64_t now) {
    static const uint64_t limit_us = [] {
        const char* e = std::getenv("MACKY_TRACE_STALL");
        return e ? std::strtoull(e, nullptr, 0) * 1000000ull : UINT64_MAX;
    }();
    if (limit_us == UINT64_MAX) return;
    for (size_t i = 0; i < threads_.size(); ++i) {
        GuestThread& t = threads_[i];
        if (t.finished || t.stall_reported || t.blocked_since_us == 0 || t.block_deadline_us != UINT64_MAX) continue;
        if (now < t.blocked_since_us || now - t.blocked_since_us < limit_us) continue;
        t.stall_reported = true;
        const HybridCpuState& c = (i == current_thread_idx_ && active_cpu_) ? *active_cpu_ : t.cpu;
        uint32_t w[6]{};
        for (uint32_t k = 0; k < 6; ++k) ReadGuestU32(c.regs[4] + 4u * k, w[k]);
        std::fprintf(stderr, "[stall] tid=%u blocked in %s since t=%.3fs (now %.3fs) eip=0x%08x esp=0x%08x ebp=0x%08x stack: %08x %08x %08x %08x %08x %08x\n",
                     t.tid, t.blocked_import ? t.blocked_import : "?", static_cast<double>(t.blocked_since_us) / 1e6,
                     static_cast<double>(now) / 1e6, c.eip, c.regs[4], c.regs[5], w[0], w[1], w[2], w[3], w[4], w[5]);
        uint32_t fp = c.regs[5];
        std::fprintf(stderr, "[stall]   ebp chain:");
        for (int f = 0; f < 10 && fp != 0; ++f) {
            uint32_t next_fp = 0, ret_va = 0;
            if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
            std::fprintf(stderr, " 0x%08x", ret_va);
            if (next_fp <= fp) break;
            fp = next_fp;
        }
        std::fprintf(stderr, "\n");
        // The first argument as a pointer (a critical section: +4 LockCount, +8 recursion, +0xC owner).
        for (uint32_t k = 0; k < 2; ++k) {
            uint32_t p[4]{};
            for (uint32_t j = 0; j < 4; ++j) ReadGuestU32(w[k] + 4u * j, p[j]);
            std::fprintf(stderr, "[stall]   *[esp+%u]=0x%08x -> %08x %08x %08x %08x\n", 4u * k, w[k], p[0], p[1], p[2], p[3]);
        }
        for (size_t j = 0; j < threads_.size(); ++j) {
            const GuestThread& o = threads_[j];
            const HybridCpuState& oc = (j == current_thread_idx_ && active_cpu_) ? *active_cpu_ : o.cpu;
            uint32_t s[4]{};
            for (uint32_t k = 0; k < 4; ++k) ReadGuestU32(oc.regs[4] + 4u * k, s[k]);
            std::fprintf(stderr, "[stall]   tid=%u handle=0x%x%s%s susp=%u wake=%.3f deadline=%s blocked=%s eip=0x%08x stack: %08x %08x %08x %08x chain:",
                         o.tid, o.handle, o.finished ? " FINISHED" : "", o.suspended ? " SUSPENDED" : "", o.suspend_count,
                         static_cast<double>(o.wake_us) / 1e6, o.block_deadline_us == UINT64_MAX ? "inf" : "set",
                         o.blocked_import ? o.blocked_import : "-", oc.eip, s[0], s[1], s[2], s[3]);
            uint32_t ofp = oc.regs[5];
            for (int f = 0; f < 8 && ofp != 0; ++f) {
                uint32_t next_fp = 0, ret_va = 0;
                if (!ReadGuestU32(ofp, next_fp) || !ReadGuestU32(ofp + 4u, ret_va)) break;
                std::fprintf(stderr, " 0x%08x", ret_va);
                if (next_fp <= ofp) break;
                ofp = next_fp;
            }
            std::fprintf(stderr, "\n");
        }
    }
}

namespace {
uint64_t HostThrows(const X86HybridExecutor::LiftedStats& s) { return s.abandon_throws + s.outer_throws + s.unwind_throws; }
} // namespace

void X86HybridExecutor::MaybeReportPerf(uint64_t step) {
    static const double every_s = [] {
        const char* e = std::getenv("MACKY_PERF_LOG");
        return e ? std::atof(e) : 0.0;
    }();
    if (every_s <= 0.0) return;
    struct Mark {
        std::chrono::steady_clock::time_point t;
        uint64_t step = 0, frames = 0, virt_us = 0;
        LiftedStats ls;
        ClockSyncStats cs;
        uint64_t audio_dropped = 0, audio_underruns = 0;
    };
    static Mark last;
    static uint32_t tick = 0;
    // Longest real-time gap between two scheduler passes in the window: how long the running thread
    // kept every other one (the 10 ms audio mixer) off the CPU, an unsliced stretch or a host wait
    // inside one import.
    static int64_t last_pass_us = 0;
    static uint64_t sched_gap_max_us = 0;
    const int64_t pass_us = HostMicros();
    if (last_pass_us != 0 && pass_us > last_pass_us)
        sched_gap_max_us = std::max<uint64_t>(sched_gap_max_us, static_cast<uint64_t>(pass_us - last_pass_us));
    last_pass_us = pass_us;
    if ((++tick & 63u) != 0 && last.step != 0) return; // steady_clock only every 64 switches
    const auto now = std::chrono::steady_clock::now();
    auto* fm = devconsole::detail::g_frame_metrics.load(std::memory_order_relaxed);
    const uint64_t frames = fm ? fm->frames.load(std::memory_order_relaxed) : 0;
    const uint64_t virt = PeekVirtualMicros();
    // Audio as heard: frames the mixer skipped and device underruns (cuts), all DirectSound devices.
    const uint64_t audio_dropped = DirectSoundDroppedFrames(), audio_underruns = DirectSoundUnderruns();
    if (last.step == 0) {
        last = Mark{now, step, frames, virt, lifted_stats_, clock_sync_stats_, audio_dropped, audio_underruns};
        sched_gap_max_us = 0;
        DirectSoundTakeMaxPumpGapMicros();
        return;
    }
    const double dt = std::chrono::duration<double>(now - last.t).count();
    if (dt < every_s) return;
    const double steps = static_cast<double>(step - last.step);
    const double interp = static_cast<double>(lifted_stats_.interp_steps - last.ls.interp_steps);
    std::fprintf(stderr,
                 "[perf] step=%.1fM t=%.3fs wall_dt=%.2fs steps/s=%.1fM present/s=%.1f virt/wall=%.3f interp=%.1f%% "
                 "native_calls/s=%.0fk imports/s=%.0fk handoffs/s=%.0fk host_throws/s=%.0f clock=%s catchup=%.0fms/s idle_wait=%.0fms/s "
                 "held=%.0fms/s audio_drop=%.0fms/s underruns/s=%.1f slices/s=%.0f sched_gap_max=%.1fms pump_gap_max=%.1fms\n",
                 static_cast<double>(step) / 1e6, static_cast<double>(virt) / 1e6, dt, steps / dt / 1e6,
                 static_cast<double>(frames - last.frames) / dt, static_cast<double>(virt - last.virt_us) / 1e6 / dt,
                 steps > 0 ? 100.0 * interp / steps : 0.0,
                 static_cast<double>(lifted_stats_.native_calls - last.ls.native_calls) / dt / 1e3,
                 static_cast<double>(lifted_stats_.import_calls - last.ls.import_calls) / dt / 1e3,
                 static_cast<double>(lifted_stats_.interp_handoffs - last.ls.interp_handoffs) / dt / 1e3,
                 static_cast<double>(HostThrows(lifted_stats_) - HostThrows(last.ls)) / dt,
                 clock_policy_ == ClockPolicy::kWallSync ? "wall" : "det",
                 static_cast<double>(clock_sync_stats_.catchup_us - last.cs.catchup_us) / 1e3 / dt,
                 static_cast<double>(clock_sync_stats_.idle_wait_us - last.cs.idle_wait_us) / 1e3 / dt,
                 static_cast<double>(clock_sync_stats_.held_us - last.cs.held_us) / 1e3 / dt,
                 static_cast<double>(audio_dropped - last.audio_dropped) * 1000.0 / 44100.0 / dt,
                 static_cast<double>(audio_underruns - last.audio_underruns) / dt,
                 static_cast<double>(lifted_stats_.slice_switches - last.ls.slice_switches) / dt,
                 static_cast<double>(sched_gap_max_us) / 1e3, static_cast<double>(DirectSoundTakeMaxPumpGapMicros()) / 1e3);
    sched_gap_max_us = 0;
    last = Mark{now, step, frames, virt, lifted_stats_, clock_sync_stats_, audio_dropped, audio_underruns};
}

// Developer console (MACKY_DEV_CONSOLE=1): host C++ exceptions through lifted frames, by kind,
// totals since the run started. One relaxed load per thread switch while the console is off.
void X86HybridExecutor::PublishUnwindCounters() {
    static std::chrono::steady_clock::time_point last;
    if (!devconsole::CountersDue(last)) return;
    devconsole::PublishCounter("x86.unwind.abandon_return", static_cast<double>(lifted_stats_.abandon_returns));
    devconsole::PublishCounter("x86.unwind.abandon_throw", static_cast<double>(lifted_stats_.abandon_throws));
    devconsole::PublishCounter("x86.unwind.outer_return", static_cast<double>(lifted_stats_.outer_returns));
    devconsole::PublishCounter("x86.unwind.outer_throw", static_cast<double>(lifted_stats_.outer_throws));
    devconsole::PublishCounter("x86.unwind.lifted_throw", static_cast<double>(lifted_stats_.unwind_throws));
}

void X86HybridExecutor::ScheduleNext(HybridCpuState& cpu, uint64_t& step) {
    MaybeReportPerf(step);
    PublishUnwindCounters();
    yield_requested_ = false;
    current_step_ = step;
    const bool did_work = !slice_blocked_ || step - slice_start_step_ > 1;
    if (!slice_blocked_ && current_thread_idx_ < threads_.size()) {
        GuestThread& cur = threads_[current_thread_idx_];
        cur.block_deadline_us = UINT64_MAX; // not waiting any more
        cur.blocked_since_us = 0;
        cur.blocked_import = nullptr;
        cur.stall_reported = false;
    }
    slice_blocked_ = false;
    idle_slices_ = did_work ? 0 : idle_slices_ + 1;
    // kWallSync rule (1) at every switch too (each 4096 steps or yield): a sleeper (the vsync
    // wait, the audio mixer's 10 ms tick) wakes on real time even while another thread keeps the
    // virtual CPU busy and the host runs it below 1000 steps/us (Sims 2's logo: 430-760M/s).
    if (clock_policy_ == ClockPolicy::kWallSync) SyncToWall();
    const size_t n = threads_.size();
    auto live = [&](size_t i) { return !threads_[i].finished && !threads_[i].suspended; };
    uint64_t now = PeekVirtualMicros();
    size_t awake = 0;
    bool just_woke = false; // a sleeper whose time came has not run yet
    uint64_t next_event = UINT64_MAX;
    for (size_t i = 0; i < n; ++i) {
        if (!live(i)) continue;
        if (threads_[i].wake_us > now) next_event = std::min(next_event, threads_[i].wake_us);
        else {
            ++awake;
            if (threads_[i].wake_us != 0) just_woke = true;
            next_event = std::min(next_event, threads_[i].block_deadline_us);
        }
    }
    if (!just_woke && (awake == 0 || idle_slices_ >= awake)) { // the virtual CPU is idle
        if (next_event == UINT64_MAX) next_event = now + 1000u; // deadlock: keep time moving
        ReportStalledThreads(now);
        if (clock_policy_ == ClockPolicy::kWallSync) next_event = PaceIdleToWall(now, next_event, awake == 0);
        if (next_event > now) clock_offset_us_ += next_event - now;
        now = PeekVirtualMicros();
        idle_slices_ = 0;
    }
    slice_start_step_ = step;
    for (size_t offset = 1; offset <= n; ++offset) {
        const size_t idx = (current_thread_idx_ + offset) % n;
        if (!live(idx) || threads_[idx].wake_us > now) continue;
        threads_[idx].wake_us = 0;
        if (idx == current_thread_idx_) return;
        const size_t from = current_thread_idx_;
        GuestThread& out = threads_[from];
        out.cpu = cpu;
        out.teb_page.assign(TebHost(), TebHost() + kTebPageSize);
        out.last_error = GetLastError();
        current_thread_idx_ = idx;
        const GuestThread& in = threads_[idx];
        if (in.teb_page.size() == kTebPageSize) std::memcpy(TebHost(), in.teb_page.data(), kTebPageSize);
        WriteGuestU32(kTebBase + 0x24u, in.tid);
        SetLastError(in.last_error);
        SwitchHostStack(from, idx); // back when the scheduler picks `from` again
        step = current_step_;
        // At top level the saved registers are authoritative, as when one loop swapped them in.
        if (lifted_frames_.empty()) cpu = threads_[from].cpu;
        return;
    }
}

void X86HybridExecutor::ScheduleUnderLifted(HybridCpuState& cpu, uint64_t& step) {
    if (step >= run_max_steps_ || StopRequested()) {
        HybridRunResult r;
        r.steps_executed = step;
        r.halted_cleanly = StopRequested();
        if (!r.halted_cleanly) r.error = "Exceeded max hybrid execution steps while a thread waited under lifted code";
        throw LiftedUnwind{std::move(r), cpu, false};
    }
    ScheduleNext(cpu, step);
}

void X86HybridExecutor::SwitchHostStack(size_t from, size_t to) {
    if (pending_unwind_.kind != PendingUnwind::kNone) { // only plain returns run while one is pending
        std::fprintf(stderr, "[x86 hybrid] thread switch during a pending lifted-frame unwind\n");
        std::abort();
    }
    if (fibers_.size() < threads_.size()) fibers_.resize(threads_.size());
    HostFiber& target = fibers_[to];
    if (!target.started) {
        if (to == 0) std::abort(); // the main thread runs on the caller's stack from the start
        const size_t guard = GuestMemory::HostPageSize();
        void* mem = mmap(nullptr, kFiberStackSize + guard, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem == MAP_FAILED || mprotect(mem, guard, PROT_NONE) != 0) {
            std::fprintf(stderr, "[x86 hybrid] no host stack for guest thread tid=%u\n", threads_[to].tid);
            std::abort();
        }
        target.stack = mem;
        target.stack_size = kFiberStackSize + guard;
        // First frame for macky_fiber_switch to "return" from: x19 = this, x20 = FiberEntry,
        // x29 = 0 (end of the frame chain), x30 = macky_fiber_start, FPCR as it is now.
        auto* top = static_cast<uint8_t*>(mem) + target.stack_size;
        auto* frame = reinterpret_cast<uint64_t*>(top - kFiberFrameSize);
        std::memset(frame, 0, kFiberFrameSize);
        frame[0] = reinterpret_cast<uint64_t>(this);
        frame[1] = reinterpret_cast<uint64_t>(&X86HybridExecutor::FiberEntry);
        frame[11] = reinterpret_cast<uint64_t>(&macky_fiber_start);
        uint64_t fpcr = 0;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
        frame[20] = fpcr;
        target.sp = frame;
        target.started = true;
    }
    // This stack's executor state stays here while it is parked; the target starts empty or
    // restores its own when its SwitchHostStack returns.
    std::vector<LiftedFrame> frames;
    frames.swap(lifted_frames_);
    const uint32_t depth = nested_depth_;
    const uint32_t stop_esp = nested_stop_esp_;
    const uintptr_t stack_low = host_stack_low_;
    const HybridCpuState* active = active_cpu_;
    const bool seh_watch = seh_watch_lifted_;
    nested_depth_ = 0;
    nested_stop_esp_ = 0;
    seh_watch_lifted_ = false;
    void* load_sp = target.sp;
    macky_fiber_switch(&fibers_[from].sp, load_sp);
    lifted_frames_.swap(frames);
    nested_depth_ = depth;
    nested_stop_esp_ = stop_esp;
    host_stack_low_ = stack_low;
    seh_watch_lifted_ = seh_watch;
    active_cpu_ = active;
    if (from != 0 && fiber_shutdown_) throw FiberShutdown{};
    if (from == 0 && run_ended_) throw RunEnded{};
}

void X86HybridExecutor::FiberEntry(void* p) {
    auto& ex = *static_cast<X86HybridExecutor*>(p);
    const size_t self = ex.current_thread_idx_;
    try {
        HybridCpuState cpu = ex.threads_[self].cpu;
        ex.active_cpu_ = &cpu;
        ex.host_stack_low_ = reinterpret_cast<uintptr_t>(ex.fibers_[self].stack) + GuestMemory::HostPageSize(); // above the guard page
        // Top-level loop of this thread: it only returns when the whole run ends here (fault,
        // step budget, stop request). Thread exit switches away for good instead.
        HybridRunResult r = ex.RunLoop(cpu, ex.current_step_, 0, nullptr);
        ex.ended_result_ = std::move(r);
        ex.ended_cpu_ = cpu;
        ex.run_ended_ = true;
    } catch (const FiberShutdown&) {
    } catch (...) {
        ex.run_exception_ = std::current_exception();
        ex.ended_result_ = HybridRunResult{};
        ex.ended_result_.error = "host exception in a guest thread";
        ex.ended_cpu_ = ex.threads_[self].cpu;
        ex.run_ended_ = true;
    }
    ex.fibers_[self].done = true;
    void* load_sp = ex.fibers_[0].sp;
    macky_fiber_switch(&ex.fibers_[self].sp, load_sp); // never resumed
    std::abort();
}

void X86HybridExecutor::ShutdownFibers() {
    fiber_shutdown_ = true;
    for (size_t i = 1; i < fibers_.size(); ++i) {
        if (!fibers_[i].started || fibers_[i].done) continue;
        void* load_sp = fibers_[i].sp;
        macky_fiber_switch(&fibers_[0].sp, load_sp); // it unwinds, then switches back here
    }
    for (HostFiber& f : fibers_) {
        if (f.stack) munmap(f.stack, f.stack_size);
    }
    fibers_.clear();
    fiber_shutdown_ = false;
    run_ended_ = false;
    lifted_frames_.clear();
    nested_depth_ = 0;
}

void X86HybridExecutor::LiftedInterpHook(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp) {
    static_cast<X86HybridExecutor*>(s.host)->InterpFromLifted(s, eip, frame_esp, true);
}

void X86HybridExecutor::InterpFromLifted(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp, bool can_return) {
    X86HybridExecutor& ex = *this;
    if (ex.pending_unwind_.kind != PendingUnwind::kNone) {
        // A lifted frame above an unwind in progress (its RetCheck saw kUnwindEip): it returns next.
        if (!can_return) ex.ThrowPendingUnwind();
        s.eip = kUnwindEip;
        return;
    }
    if (ex.lifted_frames_.empty()) {
        std::fprintf(stderr, "[x86 hybrid] s.interp outside a lifted call: eip=0x%08x\n", eip);
        std::abort();
    }
    // An indirect call or jump from lifted code into a trampoline (COM vtable slot, GetProcAddress
    // pointer, IAT value copied to a register): dispatch the import here, like s.import_call,
    // instead of a nested interpreter run for that single step. Same steps, same scheduling.
    if (frame_esp == s.esp && eip - kTrampolineBase < kTrampolineSpan) {
        if (TrampSlot* slot = ex.FindTrampoline(eip)) {
            ex.CallTrampolineFromLifted(s, eip, *slot, slot->name->c_str(), true, can_return);
            return;
        }
    }
    const LiftedFrame frame = ex.lifted_frames_.back();
    HybridCpuState& cpu = *frame.cpu;
    SyncFromLifted(s, cpu);
    const uint64_t first = frame.step_base + s.icount;
    // The frame's return address is swapped for a sentinel: the RET that pops it (or a copy of
    // it, as _EH_prolog3 does) ends the nested run, wherever ESP is then. Only if the slot holds
    // a return address: the interpreter also enters lifted code it reached by a jump, where
    // [esp] can be data (Sims2EP9.exe: a saved edi = 2 under SecuROM's VM stub 0x1f042e0),
    // and a sentinel there would corrupt it.
    // Without a sentinel the run ends as soon as ESP rises above the slot (the frame is gone) and
    // lifted code goes on from the EIP the guest reached: every native continuation checks EIP
    // (RetCheck) or returns it to its caller. With one, ESP alone proves
    // nothing: __SEH_epilog4 pops its return address into ecx and RETs through it later. Frames
    // the guest leaves for good (SecuROM's VM resuming one frame up) end at the RET of an outer
    // sentinel (OuterSentinelReturn) or above the innermost native call (LiftedAbandon).
    const uint32_t stop = ex.NextNativeReturnSentinel();
    uint32_t ret = 0;
    const bool read_ok = ex.ReadGuestU32(frame_esp, ret);
    const bool plant = read_ok && ex.IsReturnAddressSlotValue(ret);
    if (!read_ok || (plant && !ex.WriteGuestU32(frame_esp, stop))) {
        HybridRunResult r;
        std::ostringstream oss;
        oss << "s.interp: frame_esp 0x" << std::hex << frame_esp << " outside guest memory (eip 0x" << eip << ")";
        r.error = oss.str();
        r.steps_executed = first;
        throw LiftedUnwind{std::move(r), cpu, false};
    }
    if (plant) ex.planted_[ex.planted_idx_++ & 63u] = PlantedSentinel{stop, frame_esp, ret, eip, s.esp, frame.entry_va};
    cpu.eip = eip;
    const bool slice_expired = ex.NativeSliceExpired(first);
    if (slice_expired) { // the nested run's first iteration switches threads
        ++ex.lifted_stats_.slice_switches;
        ex.RequestYield();
    }
    ++ex.lifted_stats_.interp_handoffs;
    if (Profiler().on) {
        ++Profiler().handoffs[eip];
        // This frame sits a few hundred bytes under the lifted one that handed over.
        if (s.host_stack_guard && reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) < s.host_stack_guard + 4096u)
            ++Profiler().guard_handoffs[eip];
    }
    ex.lifted_frames_.back().handoff_va = eip;
    uint64_t ran = 0;
    auto restore_dead_slot = [&] { // this frame was abandoned (OuterSentinelReturn, LiftedAbandon...): its dead slot gets its value back
        uint32_t dead = 0;
        if (plant && ex.ReadGuestU32(frame_esp, dead) && dead == stop) ex.WriteGuestU32(frame_esp, ret);
    };
    // SecuROM jumps to native entries via jmp [slot] in the middle of a function (esp != frame_esp).
    // When esp == frame_esp, lifted code already tail-calls native entries directly (and only calls
    // s.interp for uncovered stubs or unsupported instructions, which must run in the interpreter).
    // Also skip direct re-entry if an active lifted frame is already handing off this exact EIP.
    bool done_direct = false;
    uint64_t step = first;
    bool already_handed_off = false;
    for (size_t i = 0; i + 1 < ex.lifted_frames_.size(); ++i) {
        if (ex.lifted_frames_[i].handoff_va == eip) {
            already_handed_off = true;
            break;
        }
    }
    const bool stack_ok = !ex.host_stack_low_ ||
                          reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) >= ex.host_stack_low_ + kHostStackReserve;
    if (s.esp != frame_esp && !already_handed_off && !slice_expired && stack_ok && ex.nested_depth_ < 0x3FFEu &&
        ex.MaybeLiftedEntry(eip)) {
        auto lf = ex.lifted_fns_.find(eip);
        if (lf != ex.lifted_fns_.end()) {
            bool called = false;
            {
                struct DirectDepth {
                    uint32_t& d;
                    uint32_t& stop_esp;
                    const uint32_t saved_stop_esp;
                    DirectDepth(uint32_t& v, uint32_t& se, uint32_t now) : d(v), stop_esp(se), saved_stop_esp(se) {
                        ++d;
                        se = now;
                    }
                    ~DirectDepth() {
                        --d;
                        stop_esp = saved_stop_esp;
                    }
                } depth(ex.nested_depth_, ex.nested_stop_esp_, plant ? 0u : frame_esp);
                try {
                    called = ex.CallLifted(cpu, step, lf->second);
                } catch (OuterSentinelReturn& o) {
                    if (o.sentinel != stop) {
                        restore_dead_slot();
                        throw;
                    }
                    cpu = o.cpu;
                    step = o.step;
                    ++ex.lifted_stats_.abandoned_frames;
                    called = true;
                    done_direct = true;
                } catch (...) {
                    restore_dead_slot();
                    throw;
                }
            }
            if (ex.pending_unwind_.kind == PendingUnwind::kOuterSentinel && ex.pending_unwind_.sentinel == stop) {
                ex.pending_unwind_.kind = PendingUnwind::kNone;
                cpu = ex.pending_unwind_.cpu;
                step = ex.pending_unwind_.step;
                ++ex.lifted_stats_.abandoned_frames;
                ++ex.lifted_stats_.outer_returns;
                done_direct = true;
            } else if (ex.pending_unwind_.kind != PendingUnwind::kNone) {
                done_direct = true;
            } else if (called && ((plant && cpu.eip == stop) || (!plant && cpu.regs[4] > frame_esp))) {
                done_direct = true;
            }
            ran = step - first;
        }
    }
    if (!done_direct) {
        try {
            ran += ex.RunNested(cpu, step, stop, plant ? 0u : frame_esp);
        } catch (...) {
            restore_dead_slot();
            throw;
        }
    }
    if (ex.pending_unwind_.kind != PendingUnwind::kNone) {
        restore_dead_slot();
        if (!can_return) ex.ThrowPendingUnwind();
        s.eip = kUnwindEip; // the lifted call site returns (RetCheck), and so on up to CallLifted
        return;
    }
    uint32_t slot = 0;
    if (plant && ex.ReadGuestU32(frame_esp, slot) && slot == stop) ex.WriteGuestU32(frame_esp, ret); // memory as the RET left it
    if (plant && cpu.eip == stop) cpu.eip = ret; // the RET popped the sentinel in place of ret
    SyncToLifted(cpu, s);
    s.icount += ran;
}

void X86HybridExecutor::LiftedImportHook(macky_lifted::X86State& s, uint32_t iat_va, const char* name) {
    auto& ex = *static_cast<X86HybridExecutor*>(s.host);
    if (ex.lifted_frames_.empty()) {
        std::fprintf(stderr, "[x86 hybrid] s.import_call outside a lifted call: %s\n", name);
        std::abort();
    }
    // Lifted code never imports while an unwind goes back through it (contract above PendingUnwind);
    // if a module ever did, the exception still lands where it belongs.
    if (ex.pending_unwind_.kind != PendingUnwind::kNone) ex.ThrowPendingUnwind();
    // The IAT slot decides, as for the interpreter's CALL [IAT]: the game may have patched it.
    uint32_t target = 0;
    ex.ReadGuestU32(iat_va, target);
    TrampSlot* slot = ex.FindTrampoline(target);
    if (!slot) {
        // Guest code (patched slot, delay-load stub). The lifted body goes on after s.import_call,
        // so an unwind under it is thrown.
        ex.InterpFromLifted(s, target, s.esp, false);
        return;
    }
    ex.CallTrampolineFromLifted(s, target, *slot, name, false, false);
}

void X86HybridExecutor::LiftedPreemptHook(macky_lifted::X86State& s) {
    static_cast<X86HybridExecutor*>(s.host)->PreemptFromLifted(s);
}

// A loop back-edge in lifted code (MACKY_LX_PREEMPT) with icount past s.preempt_at. The guest's
// threads are fibers on one host thread, so nothing preempted a native loop that made no import:
// on Windows the timer interrupt does, and a woken THREAD_PRIORITY_TIME_CRITICAL thread (Sims 2's
// audio mixer, 0x10a88dc) runs at once. A switch here is the same as one inside an import hook:
// the other threads run on their own host stacks and this frame goes on with s untouched.
void X86HybridExecutor::PreemptFromLifted(macky_lifted::X86State& s) {
    if (lifted_frames_.empty() || pending_unwind_.kind != PendingUnwind::kNone) {
        s.preempt_at = ~uint64_t{0}; // not a slice point (never happens with generated code)
        return;
    }
    const LiftedFrame frame = lifted_frames_.back(); // a copy: a thread switch swaps lifted_frames_
    const uint64_t now = frame.step_base + s.icount;
    if (NativeSliceExpired(now)) {
        ++lifted_stats_.slice_switches;
        HybridCpuState& cpu = *frame.cpu;
        SyncFromLifted(s, cpu); // the thread's registers while it waits (diagnostics, GetThreadContext)
        uint64_t step = now;
        ScheduleUnderLifted(cpu, step);
        s.icount += step - now; // the other threads' work, as an import hook counts it
    }
    // Stale after a nested run or a switch (its slice restarted): a check that fires early lands here
    // and only moves the mark.
    s.preempt_at = PreemptAt(frame.step_base);
}

void X86HybridExecutor::CallTrampolineFromLifted(macky_lifted::X86State& s, uint32_t target, TrampSlot slot,
                                                 const char* name, bool as_interp_step, bool can_return) {
    const std::string& import = *slot.name;
    X86HybridExecutor& ex = *this;
    const LiftedFrame frame = ex.lifted_frames_.back(); // a copy: a thread switch swaps lifted_frames_
    HybridCpuState& cpu = *frame.cpu;
    const uint64_t now = frame.step_base + s.icount;
    // The native slice is over (see kNativeSliceSteps): the full path below, which switches threads
    // after the import. Leaf imports (EnterCriticalSection, HeapAlloc...) are most of a load's
    // imports; without this a loading thread kept EA's 10 ms audio mixer off the CPU for 100+ ms.
    const bool slice_over = ex.NativeSliceExpired(now);
    if (slice_over) ++ex.lifted_stats_.slice_switches;
    // Leaf import: only the integer registers cross over. A blocked attempt (contended critical
    // section) has no side effects and goes the full way below, which retries it.
    // MACKY_LEAF_IMPORTS=0 turns this path off (A/B checks); import tracing needs the full path.
    static const bool leaf_on = [] {
        const char* e = std::getenv("MACKY_LEAF_IMPORTS");
        return std::getenv("MACKY_TRACE_IMPORTS_FROM") == nullptr && !(e && e[0] == '0');
    }();
    if (slot.leaf && slot.entry && leaf_on && !slice_over && !ex.yield_requested_ && !ex.pending_call_.requested &&
        !ex.override_return_va_) {
        cpu.regs[0] = s.eax; cpu.regs[1] = s.ecx; cpu.regs[2] = s.edx; cpu.regs[3] = s.ebx;
        cpu.regs[4] = s.esp; cpu.regs[5] = s.ebp; cpu.regs[6] = s.esi; cpu.regs[7] = s.edi;
        uint32_t ret_va = 0;
        if (ex.Pop32(cpu, ret_va)) {
            ex.current_step_ = now;
            ex.import_return_va_ = ret_va;
            cpu.eip = target;
            if (!ex.RunImportHandler(*slot.entry, import, cpu)) {
                HybridRunResult r;
                r.error = "Unsupported wrapped import: " + import;
                r.steps_executed = now;
                throw LiftedUnwind{std::move(r), cpu, false};
            }
            if (!ex.import_retry_requested_) {
                const uint64_t extra = as_interp_step ? 1u : 0u; // the trampoline's own interpreter step
                ++ex.lifted_stats_.import_calls;
                s.eax = cpu.regs[0]; s.ecx = cpu.regs[1]; s.edx = cpu.regs[2]; s.ebx = cpu.regs[3];
                s.esp = cpu.regs[4]; s.ebp = cpu.regs[5]; s.esi = cpu.regs[6]; s.edi = cpu.regs[7];
                s.eip = ret_va;
                s.icount += extra;
                ex.current_step_ = now + extra;
                return;
            }
            ex.import_retry_requested_ = false; // redone (and blocked again) on the full path
        }
    }
    SyncFromLifted(s, cpu);
    auto fail = [&](const std::string& msg) {
        HybridRunResult r;
        r.error = msg;
        r.steps_executed = now;
        throw LiftedUnwind{std::move(r), cpu, false};
    };
    uint64_t step = now;
    const uint32_t esp_before = cpu.regs[4];
    uint32_t ret_va = 0;
    for (;;) {
        ex.current_step_ = step;
        if (!ex.Pop32(cpu, ret_va)) fail(std::string("s.import_call: bad stack for ") + name);
        ex.import_return_va_ = ret_va;
        cpu.eip = target;
        if (!ex.DispatchWrappedImport(slot, cpu)) fail("Unsupported wrapped import: " + import);
        if (!ex.import_retry_requested_) break;
        ex.import_retry_requested_ = false; // blocked: undo the call, let the other threads run
        cpu.regs[4] = esp_before;
        ++step; // the blocked attempt, as RunLoop's `continue` counts it
        ex.ScheduleUnderLifted(cpu, step); // the others run, native code included, on their own stacks
        if (as_interp_step) ++step;
    }
    if (cpu.eip == kReturnSentinel) { // ExitThread / ExitProcess
        HybridRunResult r;
        r.steps_executed = step;
        throw LiftedUnwind{std::move(r), cpu, true};
    }
    if (as_interp_step) ++step; // the trampoline's own step, as the nested RunLoop counted it
    // A handler that called CallGuest (window procedure, callback) returns through guest code
    // first: it ends at the sentinel instead of the real return address.
    ++ex.lifted_stats_.import_calls;
    const uint32_t stop = ex.NextNativeReturnSentinel();
    ex.FinishImportReturn(cpu, stop);
    // Sleep / SwitchToThread or the end of the slice: switch now, as RunLoop does on the
    // instruction after an import.
    if (ex.yield_requested_ || slice_over) ex.ScheduleUnderLifted(cpu, step);
    s.icount += step - now; // the retries and the other threads' work while this one waited
    ex.lifted_frames_.back().handoff_va = 0;
    uint64_t ran = 0;
    auto retarget_guest_calls = [&] {
        // This host frame is being dropped (LiftedAbandon, OuterSentinelReturn): a guest call the
        // handler started returns to the real return address, not to this frame's sentinel.
        if (ex.current_thread_idx_ < ex.threads_.size()) {
            for (auto& gc : ex.threads_[ex.current_thread_idx_].guest_calls) {
                if (gc.return_va == stop) gc.return_va = ret_va;
            }
        }
    };
    try {
        ran = cpu.eip != stop ? ex.RunNested(cpu, step, stop) : 0;
    } catch (...) {
        retarget_guest_calls();
        throw;
    }
    if (ex.pending_unwind_.kind != PendingUnwind::kNone) {
        retarget_guest_calls();
        // s.import_call: the lifted body would go on after the import, so this one is thrown.
        if (!can_return) ex.ThrowPendingUnwind();
        s.eip = kUnwindEip;
        return;
    }
    cpu.eip = ret_va;
    SyncToLifted(cpu, s);
    s.icount += ran;
}

HybridRunResult X86HybridExecutor::RunFromEntry(uint64_t max_steps) {
    HybridRunResult res = RunFromEntryImpl(max_steps);
    // Every failure reports where execution came from: a fault at a bad EIP usually means
    // the previous instruction (a jump, call or ret) went to the wrong place.
    if (!res.error.empty() && res.error.find("last EIPs") == std::string::npos && recent_idx_ > 0) {
        std::ostringstream oss;
        oss << " [last EIPs:";
        for (size_t i = 0; i < 8 && i < recent_idx_; ++i) {
            const size_t k = (recent_idx_ - 1 - i) & 15u;
            oss << " 0x" << std::hex << recent_eips_[k] << "(eax=" << recent_eax_[k] << ")";
        }
        oss << "]" << DescribePlantedSentinels(res.error);
        res.error += oss.str();
    }
    return res;
}

HybridRunResult X86HybridExecutor::RunFromEntryImpl(uint64_t max_steps) {
    HybridRunResult res;
    if (!pe_) {
        res.error = "No PE loaded";
        return res;
    }

    if (pe_->Imports().size()) { // one line up front: a missing shim shows here, not deep in the log when first called
        const ImportCoverage cov = CheckImportCoverage();
        std::string list;
        for (size_t i = 0; i < cov.missing.size() && i < 12; ++i) list += (i ? ", " : "") + cov.missing[i];
        if (cov.missing.size() > 12) list += ", ...";
        std::fprintf(stderr, "[imports] %zu imports from %zu DLLs, %zu without shim%s%s\n", cov.total, cov.dlls,
                     cov.missing.size(), cov.missing.empty() ? "" : " (fail when called): ", list.c_str());
    }

    threads_.clear();
    current_thread_idx_ = 0;
    yield_requested_ = false;
    next_tid_ = 1002u;

    GuestThread main_thread;
    main_thread.tid = 1001u;
    main_thread.handle = 0x31Fu;
    main_thread.cpu.eip = pe_->EntryPointVa();
    main_thread.cpu.regs[4] = guest_base_ + main_size_ - 0x00100000u; // esp
    Push32(main_thread.cpu, kReturnSentinel);
    if (!pending_dll_inits_.empty() && process_init_tramp_ != 0) {
        // Static game DLLs (BindStaticGameDlls): their initializers run first, then the entry point,
        // as the Windows loader does. The init trampoline returns to the entry like any call.
        Push32(main_thread.cpu, main_thread.cpu.eip);
        main_thread.cpu.eip = process_init_tramp_;
    }
    threads_.push_back(main_thread);

    HybridCpuState cpu = threads_[0].cpu;
    recent_idx_ = 0;
    current_step_ = 0;
    active_cpu_ = &cpu;
    { // the main guest thread runs on this host thread's stack
        pthread_t self = pthread_self();
        host_stack_low_ = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self)) - pthread_get_stacksize_np(self);
    }
    clock_offset_us_ = 0;
    last_clock_us_ = 0;
    if (const char* cp = std::getenv("MACKY_CLOCK")) { // det | wall: overrides SetClockPolicy
        if (std::strcmp(cp, "det") == 0) clock_policy_ = ClockPolicy::kDeterministic;
        else if (std::strcmp(cp, "wall") == 0) clock_policy_ = ClockPolicy::kWallSync;
    }
    wall_anchor_us_ = HostMicros(); // virtual 0 = now
    last_query_host_us_ = 0;
    clock_sync_stats_ = ClockSyncStats{};
    if (const char* ww = std::getenv("MACKY_WATCH_WRITE")) watch_write_va_ = static_cast<uint32_t>(std::strtoul(ww, nullptr, 0));
    // 0 (or UINT64_MAX) = no budget: interactive play only stops on a halt, RequestStop or an
    // error. Any other value is an exact budget (tests, benchmarks, smoke runs).
    run_max_steps_ = max_steps == 0 ? UINT64_MAX : max_steps;
    lifted_frames_.clear();
    nested_depth_ = 0;
    lifted_stats_ = LiftedStats{};
    pending_unwind_.kind = PendingUnwind::kNone;
    if (const char* ur = std::getenv("MACKY_UNWIND_RETURNS"); ur && ur[0] == '0') unwind_by_return_ = false; // A/B: throw as before
    // The main thread runs on this stack; the others get fibers when they first run.
    fibers_.assign(1, HostFiber{});
    fibers_[0].started = true;
    run_ended_ = false;
    fiber_shutdown_ = false;
    run_exception_ = nullptr;
    try {
        res = RunLoop(cpu, 0, 0, nullptr);
        res.final_cpu = cpu;
    } catch (const RunEnded&) { // another thread's loop ended the run
        res = std::move(ended_result_);
        res.final_cpu = ended_cpu_;
    } catch (...) {
        ShutdownFibers();
        throw;
    }
    ShutdownFibers(); // no host stack or thread outlives the run
    active_cpu_ = nullptr;
    if (run_exception_) {
        std::exception_ptr e = run_exception_;
        run_exception_ = nullptr;
        std::rethrow_exception(e);
    }
    return res;
}

HybridRunResult X86HybridExecutor::RunLoop(HybridCpuState& cpu, uint64_t first_step, uint32_t stop_eip, bool* stopped) {
    HybridRunResult res;
    const uint64_t max_steps = run_max_steps_;
    const bool nested = stop_eip != 0;
    // A nested run starts on an instruction lifted code handed over (or an import's return): a
    // lifted entry there is that same function's stub and must not go straight back to it.
    bool handoff_iteration = nested;

    auto read8 = [&](uint32_t va, uint8_t& out) -> bool { return ReadGuestBytes(va, &out, 1); };
    auto read32 = [&](uint32_t va, uint32_t& out) -> bool { return ReadGuestU32(va, out); };

    // Last 8 interpreted imports ("Name=0xEAX"), for error messages and the progress line. Names
    // point into trampoline_to_func_ (never erased while running); text is built only when read.
    struct RecentImports {
        std::pair<const std::string*, uint32_t> ring[8]{};
        size_t n = 0; // total recorded
        void Add(const std::string& fn, uint32_t eax) { ring[n++ & 7u] = {&fn, eax}; }
        bool empty() const { return n == 0; }
        std::string At(size_t i) const { // 0 = oldest kept
            const auto& [fn, eax] = ring[(n - std::min<size_t>(n, 8u) + i) & 7u];
            char hex[16];
            std::snprintf(hex, sizeof(hex), "=0x%x", eax);
            return *fn + hex;
        }
        std::vector<std::string> List() const {
            std::vector<std::string> v;
            for (size_t i = 0; i < std::min<size_t>(n, 8u); ++i) v.push_back(At(i));
            return v;
        }
        std::string back() const { return At(std::min<size_t>(n, 8u) - 1u); }
    } recent_imports;

    auto record_import = [&](const std::string& fn, uint32_t ret_eax) { recent_imports.Add(fn, ret_eax); };

    // MACKY_TRACE_EIP=0xADDR[,0xADDR...] prints registers and the top of the stack each
    // time execution reaches one of those guest addresses (debugging aid, off by default).
    // MACKY_TRACE_FROM=step MACKY_TRACE_COUNT=n prints every instruction (registers and code bytes)
    // in that step window, to follow short paths whose addresses are not known in advance.
    // Read once per process: RunLoop is entered for every s.interp handoff (millions of times).
    struct TraceEnv {
        std::unordered_set<uint32_t> eips;
        uint64_t from = 0, count = 0;
        // Cheap pre-filters for the per-instruction check: `on` is false for an absent or empty
        // list (zero cost); otherwise a [min, max] range test and an 8 KB hashed bitmap reject
        // almost every EIP before the unordered_set lookup.
        bool on = false;
        uint32_t min_eip = 0, span = 0;
        std::vector<uint64_t> filter;
        static uint32_t Slot(uint32_t eip) { return (eip ^ (eip >> 16)) & 0xFFFFu; }
        bool MayMatch(uint32_t eip) const {
            if (eip - min_eip > span) return false;
            const uint32_t h = Slot(eip);
            return (filter[h >> 6] >> (h & 63u)) & 1u;
        }
        TraceEnv() {
            if (const char* tf = std::getenv("MACKY_TRACE_FROM")) from = std::strtoull(tf, nullptr, 0);
            if (const char* tc = std::getenv("MACKY_TRACE_COUNT")) count = std::strtoull(tc, nullptr, 0);
            if (const char* te = std::getenv("MACKY_TRACE_EIP")) {
                std::string list(te);
                size_t pos = 0;
                while (pos < list.size()) {
                    size_t comma = list.find(',', pos);
                    if (comma == std::string::npos) comma = list.size();
                    eips.insert(static_cast<uint32_t>(std::strtoul(list.substr(pos, comma - pos).c_str(), nullptr, 0)));
                    pos = comma + 1;
                }
            }
            if (!eips.empty()) {
                on = true;
                uint32_t lo = UINT32_MAX, hi = 0;
                filter.assign(1024, 0);
                for (uint32_t e : eips) {
                    lo = std::min(lo, e);
                    hi = std::max(hi, e);
                    const uint32_t h = Slot(e);
                    filter[h >> 6] |= 1ull << (h & 63u);
                }
                min_eip = lo;
                span = hi - lo;
            }
        }
    };
    static const TraceEnv trace_env;
    const std::unordered_set<uint32_t>& trace_eips = trace_env.eips;
    const uint64_t trace_from = trace_env.from, trace_count = trace_env.count;

    // MACKY_OPSTAT=lo:hi counts the opcodes executed with EIP in [lo, hi) and prints them at exit
    // (prefixes kept, plus the ModRM reg field for group opcodes), to see what a code region uses.
    struct OpStat {
        uint32_t lo = 0, hi = 0;
        std::map<std::string, uint64_t> counts;
        ~OpStat() {
            if (!hi) return;
            std::vector<std::pair<uint64_t, std::string>> v;
            for (auto& [k, n] : counts) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(stderr, "[opstat] %zu distinct opcodes in [0x%x, 0x%x)\n", v.size(), lo, hi);
            for (auto& [n, k] : v) std::fprintf(stderr, "[opstat] %-14s %llu\n", k.c_str(), static_cast<unsigned long long>(n));
        }
    };
    static OpStat opstat;
    static const char* const opstat_env = std::getenv("MACKY_OPSTAT");
    if (const char* os = opstat_env; os && !opstat.hi) {
        opstat.lo = static_cast<uint32_t>(std::strtoul(os, nullptr, 0));
        if (const char* c = std::strchr(os, ':')) opstat.hi = static_cast<uint32_t>(std::strtoul(c + 1, nullptr, 0));
    }

    // MACKY_COVERAGE=dir records which code the game really runs, for the ARM64 recompiler:
    //   dir/exec.bin   one bit per image byte, set where an instruction started (OR-merged across runs)
    //   dir/edges.txt  "kind from to" for every non-sequential arrival: call, icall (indirect call),
    //                  ijmp (indirect jump), ret, br (direct jump / jcc). Indirect targets are what
    //                  static analysis cannot find on its own.
    struct Coverage {
        std::string dir;
        uint32_t base = 0, size = 0;
        std::vector<uint8_t> bits;
        // Edges in a flat open-addressing table (exact, no fingerprints): inserting an edge that is
        // already there costs one hashed probe, with no allocation. Save() sorts them into the same
        // (kind, from, to) order the old std::set gave, so edges.txt is byte-identical.
        struct Edge { uint32_t from = 0, to = 0, kind1 = 0; }; // kind1 = kind + 1, 0 = empty slot
        std::vector<Edge> table;
        size_t count = 0, mask = 0;
        // Previous interpreted EIP per thread, indexed by tid - 1001 (tids are handed out in order).
        std::vector<uint32_t> prev_vec;
        std::unordered_map<uint32_t, uint32_t> prev_far; // tids beyond kPrevDirect (never in practice)
        enum : uint32_t { kFirstTid = 1001u, kPrevDirect = 1u << 16 };
        static const char* Kind(uint8_t k) {
            static const char* n[] = {"br", "call", "icall", "ijmp", "ret"};
            return n[k < 5 ? k : 0];
        }
        uint32_t& Prev(uint32_t tid) {
            const uint32_t i = tid - kFirstTid;
            if (i >= kPrevDirect) return prev_far[tid];
            if (i >= prev_vec.size()) prev_vec.resize(std::max<size_t>(i + 1u, prev_vec.size() * 2u), 0u);
            return prev_vec[i];
        }
        static size_t Hash(uint8_t kind, uint32_t from, uint32_t to) {
            uint64_t h = (static_cast<uint64_t>(from) << 32 | to) * 0x9E3779B97F4A7C15ull;
            h ^= static_cast<uint64_t>(kind) * 0xC2B2AE3D27D4EB4Full;
            h ^= h >> 29;
            h *= 0xBF58476D1CE4E5B9ull;
            return static_cast<size_t>(h ^ (h >> 32));
        }
        void Grow() {
            std::vector<Edge> old;
            old.swap(table);
            table.assign(old.empty() ? 1024u : old.size() * 2u, Edge{});
            mask = table.size() - 1u;
            for (const Edge& e : old) {
                if (!e.kind1) continue;
                size_t i = Hash(static_cast<uint8_t>(e.kind1 - 1u), e.from, e.to) & mask;
                while (table[i].kind1) i = (i + 1u) & mask;
                table[i] = e;
            }
        }
        void AddEdge(uint8_t kind, uint32_t from, uint32_t to) {
            if ((count + 1u) * 2u > table.size()) Grow(); // load factor <= 0.5
            size_t i = Hash(kind, from, to) & mask;
            const uint32_t k1 = static_cast<uint32_t>(kind) + 1u;
            while (table[i].kind1) {
                if (table[i].kind1 == k1 && table[i].from == from && table[i].to == to) return;
                i = (i + 1u) & mask;
            }
            table[i] = Edge{from, to, k1};
            ++count;
        }
        void Load() {
            std::ifstream in(fs::path(dir) / "exec.bin", std::ios::binary);
            std::vector<uint8_t> old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (old.size() == bits.size()) bits = std::move(old);
            std::ifstream e(fs::path(dir) / "edges.txt");
            std::string k; uint32_t f = 0, to = 0;
            while (e >> k >> std::hex >> f >> to >> std::dec) {
                for (uint8_t i = 0; i < 5; ++i) if (k == Kind(i)) AddEdge(i, f, to);
            }
        }
        ~Coverage() {
            if (dir.empty()) return;
            std::error_code ec;
            fs::create_directories(dir, ec);
            std::ofstream b(fs::path(dir) / "exec.bin", std::ios::binary);
            b.write(reinterpret_cast<const char*>(bits.data()), static_cast<std::streamsize>(bits.size()));
            std::vector<std::tuple<uint8_t, uint32_t, uint32_t>> sorted;
            sorted.reserve(count);
            for (const Edge& e : table) if (e.kind1) sorted.emplace_back(static_cast<uint8_t>(e.kind1 - 1u), e.from, e.to);
            std::sort(sorted.begin(), sorted.end());
            std::ofstream e(fs::path(dir) / "edges.txt");
            for (auto& [k, f, to] : sorted) e << Kind(k) << std::hex << " " << f << " " << to << std::dec << "\n";
            uint64_t n = 0;
            for (uint8_t v : bits) n += static_cast<uint64_t>(__builtin_popcount(v));
            std::fprintf(stderr, "[coverage] %llu instruction addresses, %zu edges -> %s\n", static_cast<unsigned long long>(n), count, dir.c_str());
        }
    };
    static Coverage coverage;
    static const char* const coverage_env = std::getenv("MACKY_COVERAGE");
    if (const char* cd = coverage_env; cd && coverage.dir.empty() && pe_) {
        coverage.dir = cd;
        coverage.base = pe_->ImageBase();
        coverage.size = pe_->SizeOfImage();
        coverage.bits.assign((coverage.size + 7u) / 8u, 0);
        coverage.Load();
    }
    // A nested run starts where lifted code handed over (s.interp, an import's return): the
    // previous interpreted EIP of this thread did not jump here, so it is no arrival either.
    if (nested && !coverage.dir.empty()) {
        coverage.Prev(CurrentThreadId()) = cpu.eip;
        // ...but when lifted code CALLed this address (a function the module does not have: return
        // address on top of the stack, a `call rel32` to exactly this address right before it;
        // indirect ones are left to the lifter's vtable rule) that arrival is real and native
        // code never logs it: without it a vtable method called only from native code never
        // becomes a root (Sims2EP9 0x920380: 0.57 M handoffs per run).
        uint32_t ret = 0;
        if (cpu.eip - coverage.base < coverage.size && ReadGuestU32(cpu.regs[4], ret)) {
            uint8_t b[8]{};
            if (ReadGuestBytes(ret - 5u, b, 5) && b[0] == 0xE8) {
                int32_t rel = 0;
                std::memcpy(&rel, b + 1, 4);
                if (ret + static_cast<uint32_t>(rel) == cpu.eip) coverage.AddEdge(1, ret - 5u, cpu.eip);
            }
        }
    }

    const bool cov_on = !coverage.dir.empty(); // fixed for the whole run: one predictable branch per step
    for (uint64_t step = first_step; step < max_steps; ++step) {
        ++lifted_stats_.interp_steps;
        if (nested && (cpu.eip & 0xFFFF0000u) == kNativeReturnBase) {
            if (cpu.eip == stop_eip) { // the RET that leaves the frame lifted code handed over
                *stopped = true;
                res.halted_cleanly = true;
                res.steps_executed = step;
                return res;
            }
            // An outer run's sentinel: the frames in between were left without a RET.
            const uint32_t depth = (cpu.eip - kNativeReturnBase) >> 2;
            if ((cpu.eip & 3u) == 0 && depth >= 1u && depth < nested_depth_) {
                if (unwind_by_return_) { // back by plain returns to the RunNested that planted it
                    pending_unwind_ = PendingUnwind{PendingUnwind::kOuterSentinel, cpu.eip, step, cpu};
                    res.steps_executed = step;
                    return res;
                }
                ++lifted_stats_.outer_throws;
                throw OuterSentinelReturn{cpu.eip, cpu, step};
            }
            res.steps_executed = step;
            res.error = "Guest returned past a lifted native frame (longjmp / SEH unwind across lifted code)";
            return res;
        }
        if (nested && nested_stop_esp_ && cpu.regs[4] > nested_stop_esp_) { // the handed-over frame is gone
            *stopped = true;
            res.halted_cleanly = true;
            res.steps_executed = step;
            return res;
        }
        // ESP above the innermost native frame's return slot: the guest left that frame without
        // returning through it (an SEH catch block or __except above it took over, SecuROM's VM
        // resumed further up), so that host frame can never resume. Only ESP values inside this
        // thread's stack count: the VM also uses ESP as a scratch register (0xffa6943e...).
        if (nested && !lifted_frames_.empty() && cpu.regs[4] > lifted_frames_.back().entry_esp &&
            (seh_watch_lifted_ || IsInGuestStack(cpu.regs[4]))) {
            if (unwind_by_return_) { // back by plain returns to that frame's CallLifted
                pending_unwind_ = PendingUnwind{PendingUnwind::kAbandon, 0u, step, cpu};
                res.steps_executed = step;
                return res;
            }
            ++lifted_stats_.abandon_throws;
            throw LiftedAbandon{cpu, step};
        }
        if ((step & 4095u) == 0 && stop_requested_.load(std::memory_order_relaxed)) {
            res.halted_cleanly = true;
            res.steps_executed = step;
            return res;
        }
        if (cov_on) {
            const uint32_t off = cpu.eip - coverage.base;
            const uint32_t tid = CurrentThreadId();
            uint32_t& prev = coverage.Prev(tid);
            if (off < coverage.size) {
                coverage.bits[off >> 3] |= static_cast<uint8_t>(1u << (off & 7u));
                const uint32_t poff = prev - coverage.base;
                // eip == prev is not an arrival: a blocked import re-runs its CALL (BlockAndRetryImport),
                // which would otherwise read as "icall site -> site" and seed a bogus function root.
                if (poff < coverage.size && (cpu.eip < prev || cpu.eip - prev > 15u)) {
                    uint8_t pb[3]{};
                    ReadGuestBytes(prev, pb, sizeof(pb));
                    size_t i = (pb[0] == 0x3E || pb[0] == 0x2E || pb[0] == 0xF2 || pb[0] == 0xF3) ? 1 : 0;
                    uint8_t kind = 0;
                    if (pb[i] == 0xE8) kind = 1;
                    else if (pb[i] == 0xFF) {
                        const uint8_t r = (pb[i + 1] >> 3) & 7u;
                        kind = (r == 2 || r == 3) ? 2 : (r == 4 || r == 5) ? 3 : 0;
                    } else if (pb[i] == 0xC3 || pb[i] == 0xC2) kind = 4;
                    coverage.AddEdge(kind, prev, cpu.eip);
                }
            }
            prev = cpu.eip;
        }
        if (opstat.hi && cpu.eip >= opstat.lo && cpu.eip < opstat.hi) {
            uint8_t b[6]{};
            ReadGuestBytes(cpu.eip, b, sizeof(b));
            std::string key;
            char hex[8];
            size_t i = 0;
            while (i < 4 && (b[i] == 0x66 || b[i] == 0x67 || b[i] == 0xF2 || b[i] == 0xF3 || b[i] == 0xF0 ||
                             b[i] == 0x2E || b[i] == 0x36 || b[i] == 0x3E || b[i] == 0x26 || b[i] == 0x64 || b[i] == 0x65)) {
                std::snprintf(hex, sizeof(hex), "%02x ", b[i]); key += hex; ++i;
            }
            std::snprintf(hex, sizeof(hex), "%02x", b[i]); key += hex;
            uint8_t op = b[i];
            if (op == 0x0F && i + 1 < sizeof(b)) { std::snprintf(hex, sizeof(hex), " %02x", b[i + 1]); key += hex; op = b[i + 1]; ++i; }
            const bool group = key.find("0f") == std::string::npos &&
                (op == 0x80 || op == 0x81 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xD0 || op == 0xD1 || op == 0xD2 ||
                 op == 0xD3 || op == 0xF6 || op == 0xF7 || op == 0xFE || op == 0xFF || (op >= 0xD8 && op <= 0xDF));
            const bool group0f = key.find("0f") != std::string::npos && (op == 0xBA || op == 0xC7 || op == 0x71 || op == 0x72 || op == 0x73);
            if ((group || group0f) && i + 1 < sizeof(b)) { std::snprintf(hex, sizeof(hex), "/%u", (b[i + 1] >> 3) & 7); key += hex; }
            ++opstat.counts[key];
        }
        if (trace_count && step >= trace_from && step < trace_from + trace_count) {
            uint8_t cb[8] = {};
            ReadGuestBytes(cpu.eip, cb, sizeof(cb));
            std::fprintf(stderr, "[step] %llu eip=%08x eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x | %02x %02x %02x %02x %02x %02x %02x %02x\n",
                         static_cast<unsigned long long>(step), cpu.eip, cpu.regs[0], cpu.regs[1], cpu.regs[2], cpu.regs[3], cpu.regs[4],
                         cpu.regs[5], cpu.regs[6], cpu.regs[7], cb[0], cb[1], cb[2], cb[3], cb[4], cb[5], cb[6], cb[7]);
        }
        if (trace_env.on && trace_env.MayMatch(cpu.eip) && trace_eips.count(cpu.eip)) {
            uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
            ReadGuestU32(cpu.regs[4], s0); ReadGuestU32(cpu.regs[4] + 4, s1); ReadGuestU32(cpu.regs[4] + 8, s2); ReadGuestU32(cpu.regs[4] + 12, s3);
            std::fprintf(stderr, "[trace] tid=%u step=%llu ", CurrentThreadId(), static_cast<unsigned long long>(step));
            std::fprintf(stderr, "[trace] eip=0x%08x eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x zf=%d cf=%d sf=%d of=%d [esp]=%08x %08x %08x %08x\n",
                         cpu.eip, cpu.regs[0], cpu.regs[1], cpu.regs[2], cpu.regs[3], cpu.regs[4], cpu.regs[5], cpu.regs[6], cpu.regs[7],
                         cpu.zf, cpu.cf, cpu.sf, cpu.of, s0, s1, s2, s3);
            uint8_t code[8]{};
            ReadGuestBytes(cpu.eip, code, sizeof(code));
            std::fprintf(stderr, "  [code] %02x %02x %02x %02x %02x %02x %02x %02x\n", code[0], code[1], code[2], code[3], code[4], code[5], code[6], code[7]);
            {
                std::fprintf(stderr, "  [args]");
                for (uint32_t k = 1; k <= 8; ++k) {
                    uint32_t a = 0;
                    ReadGuestU32(cpu.regs[4] + k * 4u, a);
                    std::fprintf(stderr, " %08x", a);
                }
                std::fprintf(stderr, "\n");
                for (uint32_t k = 1; k <= 8; ++k) {
                    uint32_t a = 0;
                    uint8_t bytes[16];
                    if (!ReadGuestU32(cpu.regs[4] + k * 4u, a) || a < kNullGuardEnd || !ReadGuestBytes(a, bytes, 16)) continue;
                    std::fprintf(stderr, "  [arg%u*]", k);
                    for (uint8_t bb : bytes) std::fprintf(stderr, " %02x", bb);
                    std::fprintf(stderr, "\n");
                }
            }
            if (const char* fl = std::getenv("MACKY_TRACE_LOCALS")) { // N: dump the N dwords below ebp
                const uint32_t n = std::min<uint32_t>(64u, static_cast<uint32_t>(std::strtoul(fl, nullptr, 0)));
                std::fprintf(stderr, "  [locals]");
                for (uint32_t k = n; k >= 1; --k) {
                    uint32_t v = 0; ReadGuestU32(cpu.regs[5] - 4u * k, v);
                    std::fprintf(stderr, " -%x=%08x", 4u * k, v);
                }
                std::fprintf(stderr, "\n");
            }
            if (const char* nz = std::getenv("MACKY_TRACE_NZ")) { // "k:bytes": count non-zero bytes at argument k
                const uint32_t k = static_cast<uint32_t>(std::strtoul(nz, nullptr, 0));
                const char* colon = std::strchr(nz, ':');
                const uint32_t n = colon ? static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 0)) : 0;
                uint32_t a = 0;
                if (ReadGuestU32(cpu.regs[4] + k * 4u, a) && n && n < (64u << 20)) {
                    std::vector<uint8_t> buf(n);
                    if (ReadGuestBytes(a, buf.data(), n)) {
                        size_t cnt = 0, first = n;
                        for (size_t i = 0; i < n; ++i) if (buf[i]) { ++cnt; if (first == n) first = i; }
                        std::fprintf(stderr, "  [nz] arg%u=0x%08x %zu/%u non-zero, first at %zu\n", k, a, cnt, n, first);
                        // MACKY_TRACE_DUMP_DIR: also write those bytes to <dir>/trace_<step>.bin.
                        if (const char* dir = std::getenv("MACKY_TRACE_DUMP_DIR")) {
                            const std::string path = std::string(dir) + "/trace_" + std::to_string(step) + ".bin";
                            if (FILE* out = std::fopen(path.c_str(), "wb")) {
                                std::fwrite(buf.data(), 1, n, out);
                                std::fclose(out);
                            }
                        }
                    }
                }
            }
            {
                std::fprintf(stderr, "  [frames]");
                uint32_t fp = cpu.regs[5];
                for (int f = 0; f < 10 && fp; ++f) {
                    uint32_t next = 0, ret = 0;
                    if (!ReadGuestU32(fp, next) || !ReadGuestU32(fp + 4u, ret)) break;
                    std::fprintf(stderr, " 0x%08x", ret);
                    if (next <= fp) break;
                    fp = next;
                }
                std::fprintf(stderr, "\n");
            }
            // Stack arguments that point at text, directly or through one pointer (string views).
            for (uint32_t arg : {s1, s2, s3}) {
                for (int depth = 0; depth < 2 && arg >= kNullGuardEnd; ++depth) {
                    const std::string str = ReadGuestCString(arg, 96);
                    const bool printable = str.size() >= 3 && std::all_of(str.begin(), str.end(), [](char c) { return c >= 0x20 && c < 0x7f; });
                    if (printable) { std::fprintf(stderr, "  [str] 0x%08x%s \"%s\"\n", arg, depth ? " (via ptr)" : "", str.c_str()); break; }
                    if (!ReadGuestU32(arg, arg)) break;
                }
            }
        }
        if ((step & 0x3FFFFull) == 0 && Profiler().on) {
            SamplingProfiler& prof = Profiler();
            const uint32_t tid = CurrentThreadId();
            ++prof.total;
            ++prof.by_tid[tid];
            ++prof.by_eip[(static_cast<uint64_t>(tid) << 32) | cpu.eip];
            char buf[160];
            uint32_t top_of_stack = 0;
            ReadGuestU32(cpu.regs[4], top_of_stack); // the return address inside a frameless leaf
            int len = std::snprintf(buf, sizeof(buf), "tid=%u 0x%08x [esp]=0x%08x", tid, cpu.eip, top_of_stack);
            uint32_t fp = cpu.regs[5];
            for (int f = 0; f < 3 && fp != 0 && len < 140; ++f) {
                uint32_t next_fp = 0, ret_va = 0;
                if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
                len += std::snprintf(buf + len, sizeof(buf) - len, " <- 0x%08x", ret_va);
                if (next_fp <= fp) break;
                fp = next_fp;
            }
            ++prof.by_chain[buf];
        }
        if (step > 0 && (step & 0x1FFFFFFull) == 0) {
            std::fprintf(stderr, "[x86 progress] step=%.1fM t=%.3fs tid=%u eip=0x%08x last_import=%s\n",
                         static_cast<double>(step) / 1000000.0, static_cast<double>(PeekVirtualMicros()) / 1e6,
                         CurrentThreadId(),
                         cpu.eip,
                         recent_imports.empty() ? "-" : recent_imports.back().c_str());
        }
        if (cpu.eip == kReturnSentinel) {
            if (nested) { // thread or process exit under lifted code: the outermost native call resumes it
                res.steps_executed = step;
                return res;
            }
            if (current_thread_idx_ == 0 || process_exit_requested_) { // main thread, or ExitProcess from any thread
                res.halted_cleanly = true;
                res.exit_eax = process_exit_requested_ ? process_exit_code_ : cpu.regs[0];
                res.steps_executed = step;
                res.decrypted_code_detected = text_modified_;
                if (text_modified_) {
                    res.cache_written = WriteStaticCacheIfDecrypted(*pe_, res);
                }
                return res;
            }
            if (StartFlsThreadExitCallbacks(cpu)) continue; // FlsAlloc callbacks first (CRT frees its _tiddata here)
            threads_[current_thread_idx_].finished = true;
            threads_[current_thread_idx_].exit_code = cpu.regs[0]; // start routine's return value / ExitThread code
            if (TraceThreads()) std::fprintf(stderr, "[thread] exit tid=%u code=%u\n", threads_[current_thread_idx_].tid, cpu.regs[0]);
            ScheduleNext(cpu, step); // a finished thread is never picked again
            continue;
        }

        // Time slice or yield. Under lifted frames too: every thread has its own host stack, so a
        // spin-wait here (SecuROM's byte spinlock at 0x024a003c) lets the lock owner run.
        if (yield_requested_ || (step > 0 && (step & 4095u) == 0)) ScheduleNext(cpu, step);

        recent_eips_[recent_idx_ & 15u] = cpu.eip;
        recent_eax_[recent_idx_ & 15u] = cpu.regs[0];
        ++recent_idx_;

        // Lifted ARM64 code for this address. A nested run does not hand the address it was given
        // straight back to the module that gave it (an interpreter stub for a whole function).
        const bool at_handoff = handoff_iteration;
        handoff_iteration = false;
        // Past kMaxNativeNesting interpreter <-> lifted levels this run stays in the interpreter
        // (always valid): code that chains by jumps instead of calls would otherwise nest host
        // frames without bound and overflow the host stack.
        if (nested_depth_ < kMaxNativeNesting && MaybeLiftedEntry(cpu.eip) &&
            (!host_stack_low_ || reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - host_stack_low_ > kHostStackReserve)) {
            auto lf = lifted_fns_.find(cpu.eip);
            if (lf != lifted_fns_.end() &&
                !(at_handoff && !lifted_frames_.empty() && lifted_frames_.back().handoff_va == cpu.eip &&
                  lifted_frames_.back().fn == lf->second)) {
                // The whole function ran natively and cpu.eip is now where its RET went. The
                // coverage recorder never saw those instructions: without this it would log
                // "<first byte of the function> entry -> return address" (Sims 2: "call 40f318
                // 428a86"), and the recompiler would take that return address, in the middle of
                // the caller, as a function root.
                auto after_native = [&] {
                    if (!coverage.dir.empty()) coverage.Prev(CurrentThreadId()) = cpu.eip;
                };
                if (nested) {
                    if (CallLifted(cpu, step, lf->second)) { // failures unwind to the outermost call
                        if (pending_unwind_.kind != PendingUnwind::kNone) { // an outer sentinel: on to its RunNested
                            res.steps_executed = step;
                            return res;
                        }
                        after_native();
                        continue;
                    }
                } else {
                    try {
                        if (CallLifted(cpu, step, lf->second)) {
                            if (pending_unwind_.kind != PendingUnwind::kNone) { // no RunNested out here to take it
                                pending_unwind_.kind = PendingUnwind::kNone;
                                res.steps_executed = step;
                                res.error = "Guest returned to an outer lifted frame's sentinel with no nested run left";
                                return res;
                            }
                            after_native();
                            continue;
                        }
                    } catch (LiftedUnwind& u) {
                        ++lifted_stats_.unwind_throws;
                        cpu = u.cpu;
                        step = u.result.steps_executed;
                        if (u.resume) continue; // thread / process exit: handled at the top of the loop
                        return u.result;
                    }
                }
            }
        }

        // Check if jumped to a wrapped IAT trampoline directly (tail-call jmp [iat]). Every
        // trampoline lives in [kTrampolineBase, +kTrampolineSpan): skip the hash elsewhere.
        if (TrampSlot* tramp = FindTrampoline(cpu.eip)) {
            const std::string* tramp_name = tramp->name;
            uint32_t ret_va = 0;
            current_step_ = step;
            const uint32_t esp_before = cpu.regs[4];
            if (!Pop32(cpu, ret_va) || (import_return_va_ = ret_va, !DispatchWrappedImport(*tramp, cpu))) {
                res.steps_executed = step;
                res.error = "Failed wrapped import dispatch: " + *tramp_name;
                return res;
            }
            if (import_retry_requested_) { // blocked: undo the call, stay on the trampoline
                import_retry_requested_ = false;
                cpu.regs[4] = esp_before;
                continue; // yield_requested_: the next iteration switches threads
            }
            record_import(*tramp_name, cpu.regs[0]);
            if (cpu.eip != kReturnSentinel) FinishImportReturn(cpu, ret_va);
            continue;
        }

        uint8_t op = 0;
        if (!read8(cpu.eip, op)) {
            std::ostringstream oss;
            oss << "Invalid EIP read at 0x" << std::hex << cpu.eip << " [bt:";
            uint32_t fp = cpu.regs[5];
            for (int f = 0; f < 6 && fp != 0; ++f) {
                uint32_t next_fp = 0, ret_va = 0;
                if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
                oss << (f == 0 ? " 0x" : ", 0x") << ret_va;
                if (next_fp <= fp) break;
                fp = next_fp;
            }
            oss << "]";
            res.steps_executed = step;
            res.error = oss.str();
            return res;
        }

        uint32_t seg_base = 0;
        while (op == 0x64 || op == 0xF0 || op == 0x3E || op == 0x2E || op == 0x26 || op == 0x36 || op == 0x65) {
            if (op == 0x64) seg_base = kTebBase;
            cpu.eip += 1;
            if (!read8(cpu.eip, op)) {
                res.steps_executed = step;
                res.error = "Invalid EIP after prefix";
                return res;
            }
        }

        if (op == 0xA1) { // MOV eax, [moffs32] (e.g. fs:[0x30])
            uint32_t addr = 0;
            read32(cpu.eip + 1, addr);
            if (!ReadGuestU32(seg_base + addr, cpu.regs[0])) {
                res.steps_executed = step;
                res.error = "Read fault in MOV eax, [moffs32]";
                return res;
            }
            cpu.eip += 5;
            continue;
        } else if (op == 0xA0) { // MOV al, [moffs32]
            uint32_t addr = 0;
            read32(cpu.eip + 1, addr);
            uint8_t b = 0;
            if (!ReadGuestBytes(seg_base + addr, &b, 1)) {
                res.steps_executed = step;
                std::ostringstream oss;
                oss << "Read fault in MOV al, [moffs32] at EIP=0x" << std::hex << cpu.eip << " EA=0x" << (seg_base + addr)
                    << " seg_base=0x" << seg_base;
                res.error = oss.str();
                return res;
            }
            cpu.regs[0] = (cpu.regs[0] & 0xFFFFFF00u) | b;
            cpu.eip += 5;
            continue;
        } else if (op == 0xA2) { // MOV [moffs32], al
            uint32_t addr = 0;
            read32(cpu.eip + 1, addr);
            uint8_t b = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
            WriteGuestBytes(seg_base + addr, &b, 1);
            cpu.eip += 5;
            continue;
        } else if (op == 0xA3) { // MOV [moffs32], eax
            uint32_t addr = 0;
            read32(cpu.eip + 1, addr);
            WriteGuestU32(seg_base + addr, cpu.regs[0]);
            cpu.eip += 5;
            continue;
        }

        if (false) {
        } else if (op == 0x90) { // NOP
            cpu.eip += 1;
        } else if (op == 0xFC) { // CLD
            cpu.df = false;
            cpu.eip += 1;
        } else if (op == 0xFD) { // STD
            cpu.df = true;
            cpu.eip += 1;
        } else if (op == 0xF8) { // CLC
            cpu.cf = false;
            cpu.eip += 1;
        } else if (op == 0xF9) { // STC
            cpu.cf = true;
            cpu.eip += 1;
        } else if (op == 0xF5) { // CMC
            cpu.cf = !cpu.cf;
            cpu.eip += 1;
        } else if (op == 0x06 || op == 0x0E || op == 0x16 || op == 0x1E) { // PUSH ES/CS/SS/DS
            Push32(cpu, (op == 0x0E) ? 0x1Bu : 0x23u);
            cpu.eip += 1;
        } else if (op == 0x07 || op == 0x17 || op == 0x1F) { // POP ES/SS/DS
            uint32_t seg_val = 0;
            if (!Pop32(cpu, seg_val)) { res.steps_executed = step; res.error = "Stack underflow on POP seg"; return res; }
            cpu.eip += 1;
        } else if (op >= 0x91 && op <= 0x97) { // XCHG eax, r32
            std::swap(cpu.regs[0], cpu.regs[op - 0x90]);
            cpu.eip += 1;
        } else if (op == 0x98) { // CWDE
            cpu.regs[0] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(cpu.regs[0] & 0xFFFFu)));
            cpu.eip += 1;
        } else if (op == 0x99) { // CDQ
            cpu.regs[2] = (cpu.regs[0] & 0x80000000u) ? 0xFFFFFFFFu : 0u;
            cpu.eip += 1;
        } else if (op == 0x86 || op == 0x87) { // XCHG r/m, r
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed XCHG"; return res; }
            if (op == 0x87) {
                uint32_t rm_v = 0;
                if (m.is_reg) rm_v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, rm_v)) { res.steps_executed = step; res.error = "Read fault 0x87"; return res; }
                uint32_t r_v = cpu.regs[m.reg];
                cpu.regs[m.reg] = rm_v;
                if (m.is_reg) cpu.regs[m.rm_reg] = r_v; else WriteGuestU32(seg_base + m.ea, r_v);
            } else {
                uint8_t rm_v = 0;
                if (m.is_reg) rm_v = ReadReg8(cpu, m.rm_reg);
                else if (!ReadGuestBytes(seg_base + m.ea, &rm_v, 1)) { res.steps_executed = step; res.error = "Read fault 0x86"; return res; }
                uint8_t r_v = ReadReg8(cpu, m.reg);
                WriteReg8(cpu, m.reg, rm_v);
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, r_v); else WriteGuestBytes(seg_base + m.ea, &r_v, 1);
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0xF3 || op == 0xF2) { // REP / REPE / REPNE prefix
            const bool is_repne = (op == 0xF2);
            uint8_t op2 = 0;
            read8(cpu.eip + 1, op2);
            uint32_t count = cpu.regs[1]; // ecx
            const int32_t dir = cpu.df ? -1 : 1;
            if (op2 == 0xA4) { // rep movsb
                while (count > 0) {
                    uint8_t b = 0;
                    if (!ReadGuestBytes(cpu.regs[6], &b, 1)) break;
                    WriteGuestBytes(cpu.regs[7], &b, 1);
                    cpu.regs[6] += dir; cpu.regs[7] += dir; --count;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xA5) { // rep movsd
                while (count > 0) {
                    uint32_t d = 0;
                    if (!ReadGuestU32(cpu.regs[6], d)) break;
                    WriteGuestU32(cpu.regs[7], d);
                    cpu.regs[6] += dir * 4; cpu.regs[7] += dir * 4; --count;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xAA) { // rep stosb
                uint8_t al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
                while (count > 0) {
                    WriteGuestBytes(cpu.regs[7], &al, 1);
                    cpu.regs[7] += dir; --count;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xAB) { // rep stosd
                while (count > 0) {
                    WriteGuestU32(cpu.regs[7], cpu.regs[0]);
                    cpu.regs[7] += dir * 4; --count;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xAE) { // repe/repne scasb
                uint8_t al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
                while (count > 0) {
                    uint8_t mem_b = 0;
                    if (!ReadGuestBytes(cpu.regs[7], &mem_b, 1)) break;
                    cpu.regs[7] += dir; --count;
                    uint8_t r = static_cast<uint8_t>(al - mem_b);
                    cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x80u) != 0; cpu.cf = (al < mem_b);
                    if (is_repne ? cpu.zf : !cpu.zf) break;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xAF) { // repe/repne scasd
                while (count > 0) {
                    uint32_t mem_d = 0;
                    if (!ReadGuestU32(cpu.regs[7], mem_d)) break;
                    cpu.regs[7] += dir * 4; --count;
                    UpdateFlagsSub32(cpu, cpu.regs[0], mem_d, cpu.regs[0] - mem_d);
                    if (is_repne ? cpu.zf : !cpu.zf) break;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xA6) { // repe/repne cmpsb
                while (count > 0) {
                    uint8_t a = 0, b = 0;
                    if (!ReadGuestBytes(cpu.regs[6], &a, 1) || !ReadGuestBytes(cpu.regs[7], &b, 1)) break;
                    cpu.regs[6] += dir; cpu.regs[7] += dir; --count;
                    uint8_t r = static_cast<uint8_t>(a - b);
                    cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x80u) != 0; cpu.cf = (a < b);
                    cpu.of = (((a ^ b) & (a ^ r)) & 0x80u) != 0;
                    cpu.af = ((a ^ b ^ r) & 0x10u) != 0;
                    if (is_repne ? cpu.zf : !cpu.zf) break;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0xA7) { // repe/repne cmpsd
                while (count > 0) {
                    uint32_t a = 0, b = 0;
                    if (!ReadGuestU32(cpu.regs[6], a) || !ReadGuestU32(cpu.regs[7], b)) break;
                    cpu.regs[6] += dir * 4; cpu.regs[7] += dir * 4; --count;
                    UpdateFlagsSub32(cpu, a, b, a - b);
                    if (is_repne ? cpu.zf : !cpu.zf) break;
                }
                cpu.regs[1] = count; cpu.eip += 2;
            } else if (op2 == 0x90) { // pause (F3 90)
                cpu.eip += 2;
            } else if (!is_repne && op2 == 0x0F) { // F3 0F SSE/SSE2 (movdqu, movss, movq)
                uint8_t op3 = 0;
                read8(cpu.eip + 2, op3);
                auto m = DecodeModRm(cpu.eip + 3, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0xF3 0x0F"; return res; }
                if (op3 == 0x6F) { // movdqu xmm, xmm/m128
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x7F) { // movdqu xmm/m128, xmm
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 16);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x10) { // movss xmm, xmm/m32
                    if (m.is_reg) {
                        std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 4);
                    } else {
                        std::memset(cpu.xmm[m.reg], 0, 16);
                        ReadGuestBytes(m.ea, cpu.xmm[m.reg], 4);
                    }
                } else if (op3 == 0x11) { // movss xmm/m32, xmm
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 4);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 4);
                } else if (op3 == 0x7E) { // movq xmm, xmm/m64
                    uint8_t tmp[8]{};
                    if (m.is_reg) std::memcpy(tmp, cpu.xmm[m.rm_reg], 8);
                    else ReadGuestBytes(m.ea, tmp, 8);
                    std::memset(cpu.xmm[m.reg], 0, 16);
                    std::memcpy(cpu.xmm[m.reg], tmp, 8);
                } else if (op3 == 0x2A || op3 == 0x2C || op3 == 0x2D || op3 == 0x51 ||
                           op3 == 0x58 || op3 == 0x59 || op3 == 0x5A || op3 == 0x5C || op3 == 0x5D || op3 == 0x5E || op3 == 0x5F) {
                    if (op3 == 0x2A) { // cvtsi2ss xmm, r/m32
                        uint32_t iv = 0;
                        if (m.is_reg) iv = cpu.regs[m.rm_reg]; else ReadGuestU32(m.ea, iv);
                        float f = static_cast<float>(static_cast<int32_t>(iv));
                        std::memcpy(cpu.xmm[m.reg], &f, 4);
                    } else if (op3 == 0x2C || op3 == 0x2D) { // cvttss2si / cvtss2si r32, xmm/m32
                        float f = 0.0f;
                        if (m.is_reg) std::memcpy(&f, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(m.ea, &f, 4);
                        cpu.regs[m.reg] = static_cast<uint32_t>(SseCvtI32(f, op3 == 0x2C));
                    } else if (op3 == 0x5A) { // cvtss2sd xmm, xmm/m32
                        float f = 0.0f;
                        if (m.is_reg) std::memcpy(&f, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(m.ea, &f, 4);
                        double d = static_cast<double>(f);
                        std::memcpy(cpu.xmm[m.reg], &d, 8);
                    } else {
                        float a = 0.0f, b = 0.0f;
                        std::memcpy(&a, cpu.xmm[m.reg], 4);
                        if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(m.ea, &b, 4);
                        a = SseArith<float>(op3, a, b);
                        std::memcpy(cpu.xmm[m.reg], &a, 4);
                    }
                } else if (op3 == 0xE6) { // cvtdq2pd xmm, xmm/m64
                    int32_t iv[2]{};
                    if (m.is_reg) std::memcpy(iv, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, iv, 8);
                    double d[2] = {static_cast<double>(iv[0]), static_cast<double>(iv[1])};
                    std::memcpy(cpu.xmm[m.reg], d, 16);
                } else if (op3 == 0x70) { // pshufhw xmm, xmm/m128, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    uint16_t src[8]{}, dst[8]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 4; ++i) {
                        dst[i] = src[i];
                        dst[4 + i] = src[4 + ((imm >> (i * 2)) & 3u)];
                    }
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x5B) { // cvttps2dq xmm, xmm/m128
                    float f[4]{}; int32_t iv[4]{};
                    if (m.is_reg) std::memcpy(f, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, f, 16);
                    for (int i = 0; i < 4; ++i) iv[i] = SseCvtI32(f[i], true);
                    std::memcpy(cpu.xmm[m.reg], iv, 16);
                } else if (op3 == 0x52 || op3 == 0x53) { // rsqrtss / rcpss xmm, xmm/m32
                    float f = 0.0f;
                    if (m.is_reg) std::memcpy(&f, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(seg_base + m.ea, &f, 4);
                    f = (op3 == 0x52) ? SseRsqrt(f) : SseRcp(f);
                    std::memcpy(cpu.xmm[m.reg], &f, 4);
                } else if (op3 == 0xC2) { // cmpss xmm, xmm/m32, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    float a = 0.0f, b = 0.0f;
                    std::memcpy(&a, cpu.xmm[m.reg], 4);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(seg_base + m.ea, &b, 4);
                    const uint32_t r = macky_lifted::fcmp_pred<float>(a, b, imm) ? 0xFFFFFFFFu : 0u;
                    std::memcpy(cpu.xmm[m.reg], &r, 4);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x12 || op3 == 0x16) { // movsldup / movshdup xmm, xmm/m128 (SSE3)
                    uint32_t src[4]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, src, 16);
                    const int o = (op3 == 0x16) ? 1 : 0;
                    const uint32_t dst[4] = {src[o], src[o], src[2 + o], src[2 + o]};
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                } else if (op3 == 0xD6 && m.is_reg) { // movq2dq xmm, mm
                    std::memset(cpu.xmm[m.reg], 0, 16);
                    std::memcpy(cpu.xmm[m.reg], &cpu.mm[m.rm_reg], 8);
                } else {
                    std::ostringstream oss;
                    oss << "Unsupported 0xF3 0x0F 0x" << std::hex << static_cast<int>(op3) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
                cpu.eip += 3 + m.insn_len;
            } else if (is_repne && op2 == 0x0F) { // F2 0F SSE2 scalar double
                uint8_t op3 = 0;
                read8(cpu.eip + 2, op3);
                auto m = DecodeModRm(cpu.eip + 3, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0xF2 0x0F"; return res; }
                if (op3 == 0x10) { // movsd xmm, xmm/m64
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 8);
                    else { std::memset(cpu.xmm[m.reg], 0, 16); ReadGuestBytes(m.ea, cpu.xmm[m.reg], 8); }
                } else if (op3 == 0x11) { // movsd xmm/m64, xmm
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 8);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 8);
                } else if (op3 == 0xF0) { // lddqu xmm, m128
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x2A) { // cvtsi2sd xmm, r/m32
                    uint32_t iv = 0;
                    if (m.is_reg) iv = cpu.regs[m.rm_reg]; else ReadGuestU32(m.ea, iv);
                    double d = static_cast<double>(static_cast<int32_t>(iv));
                    std::memcpy(cpu.xmm[m.reg], &d, 8);
                } else if (op3 == 0x2C || op3 == 0x2D) { // cvttsd2si / cvtsd2si r32, xmm/m64
                    double d = 0.0;
                    if (m.is_reg) std::memcpy(&d, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &d, 8);
                    cpu.regs[m.reg] = static_cast<uint32_t>(SseCvtI32(d, op3 == 0x2C));
                } else if (op3 == 0x5A) { // cvtsd2ss xmm, xmm/m64
                    double d = 0.0;
                    if (m.is_reg) std::memcpy(&d, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &d, 8);
                    float f = static_cast<float>(d);
                    std::memcpy(cpu.xmm[m.reg], &f, 4);
                } else if (op3 == 0x2E || op3 == 0x2F) { // ucomisd / comisd
                    double a = 0.0, b = 0.0;
                    std::memcpy(&a, cpu.xmm[m.reg], 8);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &b, 8);
                    if (std::isnan(a) || std::isnan(b)) { cpu.zf = true; cpu.cf = true; cpu.pf = true; }
                    else if (a < b) { cpu.zf = false; cpu.cf = true; cpu.pf = false; }
                    else if (a > b) { cpu.zf = false; cpu.cf = false; cpu.pf = false; }
                    else { cpu.zf = true; cpu.cf = false; cpu.pf = false; }
                    cpu.of = false;
                } else if (op3 == 0x51 || op3 == 0x58 || op3 == 0x59 || op3 == 0x5C || op3 == 0x5D || op3 == 0x5E || op3 == 0x5F) {
                    double a = 0.0, b = 0.0;
                    std::memcpy(&a, cpu.xmm[m.reg], 8);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &b, 8);
                    a = SseArith<double>(op3, a, b);
                    std::memcpy(cpu.xmm[m.reg], &a, 8);
                } else if (op3 == 0xE6) { // cvtpd2dq xmm, xmm/m128
                    double d[2]{};
                    if (m.is_reg) std::memcpy(d, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, d, 16);
                    int32_t iv[4] = {SseCvtI32(d[0], false), SseCvtI32(d[1], false), 0, 0};
                    std::memcpy(cpu.xmm[m.reg], iv, 16);
                } else if (op3 == 0x70) { // pshuflw xmm, xmm/m128, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    uint16_t src[8]{}, dst[8]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 4; ++i) {
                        dst[i] = src[(imm >> (i * 2)) & 3u];
                        dst[4 + i] = src[4 + i];
                    }
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0xC2) { // cmpsd xmm, xmm/m64, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    double a = 0.0, b = 0.0;
                    std::memcpy(&a, cpu.xmm[m.reg], 8);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(seg_base + m.ea, &b, 8);
                    const uint64_t r = macky_lifted::fcmp_pred<double>(a, b, imm) ? ~0ull : 0ull;
                    std::memcpy(cpu.xmm[m.reg], &r, 8);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x12) { // movddup xmm, xmm/m64 (SSE3)
                    uint64_t q = 0;
                    if (m.is_reg) std::memcpy(&q, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(seg_base + m.ea, &q, 8);
                    std::memcpy(cpu.xmm[m.reg], &q, 8);
                    std::memcpy(cpu.xmm[m.reg] + 8, &q, 8);
                } else if (op3 == 0x7C || op3 == 0x7D || op3 == 0xD0) { // haddps / hsubps / addsubps (SSE3)
                    float a[4]{}, b[4]{}, r[4]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    if (op3 == 0xD0) {
                        r[0] = SseArith<float>(0x5C, a[0], b[0]); r[1] = SseArith<float>(0x58, a[1], b[1]);
                        r[2] = SseArith<float>(0x5C, a[2], b[2]); r[3] = SseArith<float>(0x58, a[3], b[3]);
                    } else {
                        const uint8_t f = (op3 == 0x7C) ? 0x58 : 0x5C;
                        r[0] = SseArith<float>(f, a[0], a[1]); r[1] = SseArith<float>(f, a[2], a[3]);
                        r[2] = SseArith<float>(f, b[0], b[1]); r[3] = SseArith<float>(f, b[2], b[3]);
                    }
                    std::memcpy(cpu.xmm[m.reg], r, 16);
                } else if (op3 == 0xD6 && m.is_reg) { // movdq2q mm, xmm
                    std::memcpy(&cpu.mm[m.reg], cpu.xmm[m.rm_reg], 8);
                } else {
                    std::ostringstream oss;
                    oss << "Unsupported 0xF2 0x0F 0x" << std::hex << static_cast<int>(op3) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
                cpu.eip += 3 + m.insn_len;
            } else {
                std::ostringstream oss;
                oss << "Unsupported REP 0x" << std::hex << static_cast<int>(op) << " 0x" << static_cast<int>(op2) << " at 0x" << cpu.eip;
                res.steps_executed = step; res.error = oss.str(); return res;
            }
        } else if (op == 0xA4) { // movsb
            const int32_t dir = cpu.df ? -1 : 1;
            uint8_t b = 0;
            ReadGuestBytes(cpu.regs[6], &b, 1);
            WriteGuestBytes(cpu.regs[7], &b, 1);
            cpu.regs[6] += dir; cpu.regs[7] += dir; cpu.eip += 1;
        } else if (op == 0xA5) { // movsd
            const int32_t dir = cpu.df ? -1 : 1;
            uint32_t d = 0;
            ReadGuestU32(cpu.regs[6], d);
            WriteGuestU32(cpu.regs[7], d);
            cpu.regs[6] += dir * 4; cpu.regs[7] += dir * 4; cpu.eip += 1;
        } else if (op == 0xAA) { // stosb
            const int32_t dir = cpu.df ? -1 : 1;
            uint8_t al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
            WriteGuestBytes(cpu.regs[7], &al, 1);
            cpu.regs[7] += dir; cpu.eip += 1;
        } else if (op == 0xAB) { // stosd
            const int32_t dir = cpu.df ? -1 : 1;
            WriteGuestU32(cpu.regs[7], cpu.regs[0]);
            cpu.regs[7] += dir * 4; cpu.eip += 1;
        } else if (op == 0xAC) { // lodsb
            const int32_t dir = cpu.df ? -1 : 1;
            uint8_t b = 0;
            ReadGuestBytes(cpu.regs[6], &b, 1);
            cpu.regs[0] = (cpu.regs[0] & 0xFFFFFF00u) | b;
            cpu.regs[6] += dir; cpu.eip += 1;
        } else if (op == 0xAD) { // lodsd
            const int32_t dir = cpu.df ? -1 : 1;
            uint32_t d = 0;
            ReadGuestU32(cpu.regs[6], d);
            cpu.regs[0] = d;
            cpu.regs[6] += dir * 4; cpu.eip += 1;
        } else if (op == 0xC3) { // RET
            uint32_t ret_va = 0;
            if (!Pop32(cpu, ret_va)) {
                res.error = "Stack underflow on RET";
                return res;
            }
            cpu.eip = ret_va;
        } else if (op >= 0x50 && op <= 0x57) { // PUSH r32
            Push32(cpu, cpu.regs[op - 0x50]);
            cpu.eip += 1;
        } else if (op >= 0x58 && op <= 0x5F) { // POP r32
            uint32_t v = 0;
            Pop32(cpu, v);
            cpu.regs[op - 0x58] = v;
            cpu.eip += 1;
        } else if (op == 0x66) { // 16-bit operand-size prefix (MOV/CMP/ADD/SUB)
            uint8_t op2 = 0;
            read8(cpu.eip + 1, op2);
            if (op2 == 0x66) {
                cpu.eip += 1;
                continue;
            } else if (op2 == 0x89 || op2 == 0x8B) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66"; return res; }
                if (op2 == 0x89) {
                    uint16_t v = static_cast<uint16_t>(cpu.regs[m.reg] & 0xFFFFu);
                    if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | v;
                    else if (!WriteGuestBytes(m.ea, &v, 2)) { res.steps_executed = step; res.error = "Write fault 0x66 0x89"; return res; }
                } else {
                    uint16_t v = 0;
                    if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                    else if (!ReadGuestBytes(m.ea, &v, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 0x8B"; return res; }
                    cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | v;
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xC7) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || m.reg != 0) { res.steps_executed = step; res.error = "Unsupported 0x66 0xC7"; return res; }
                uint16_t imm16 = 0;
                ReadGuestBytes(cpu.eip + 2 + m.insn_len, &imm16, 2);
                if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | imm16;
                else WriteGuestBytes(m.ea, &imm16, 2);
                cpu.eip += 2 + m.insn_len + 2;
            } else if (op2 == 0x39 || op2 == 0x3B) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 cmp"; return res; }
                uint16_t rm_v = 0;
                if (m.is_reg) rm_v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else ReadGuestBytes(m.ea, &rm_v, 2);
                uint16_t r_v = static_cast<uint16_t>(cpu.regs[m.reg] & 0xFFFFu);
                uint16_t a = (op2 == 0x3B) ? r_v : rm_v;
                uint16_t b = (op2 == 0x3B) ? rm_v : r_v;
                uint16_t r = static_cast<uint16_t>(a - b);
                cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x8000u) != 0; cpu.cf = (a < b);
                cpu.of = (((a ^ b) & (a ^ r)) & 0x8000u) != 0;
                cpu.af = ((a ^ b ^ r) & 0x10u) != 0;
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x83 || op2 == 0x81) { // 16-bit ADD/OR/AND/SUB/XOR/CMP r/m16, imm8/imm16
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 0x81/83"; return res; }
                uint16_t imm = 0;
                uint32_t imm_sz = (op2 == 0x83) ? 1u : 2u;
                if (op2 == 0x83) { uint8_t i8 = 0; read8(cpu.eip + 2 + m.insn_len, i8); imm = static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(i8))); }
                else { ReadGuestBytes(cpu.eip + 2 + m.insn_len, &imm, 2); }
                uint16_t a = 0;
                if (m.is_reg) a = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else ReadGuestBytes(seg_base + m.ea, &a, 2);
                const uint16_t out_v = static_cast<uint16_t>(Alu(cpu, m.reg, a, imm, 16));
                const bool wb = m.reg != 7;
                if (wb) {
                    if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | out_v;
                    else WriteGuestBytes(seg_base + m.ea, &out_v, 2);
                }
                cpu.eip += 2 + m.insn_len + imm_sz;
            } else if (op2 == 0xC1 || op2 == 0xD1 || op2 == 0xD3) { // 16-bit group 2
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 shift"; return res; }
                uint8_t cnt = 1;
                uint32_t extra = 0;
                if (op2 == 0xC1) { read8(cpu.eip + 2 + m.insn_len, cnt); extra = 1; }
                else if (op2 == 0xD3) cnt = static_cast<uint8_t>(cpu.regs[1] & 0xFFu);
                uint16_t v = 0;
                if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else ReadGuestBytes(seg_base + m.ea, &v, 2);
                const uint16_t out_v = static_cast<uint16_t>(Group2(cpu, m.reg, v, cnt, 16));
                if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | out_v;
                else WriteGuestBytes(seg_base + m.ea, &out_v, 2);
                cpu.eip += 2 + m.insn_len + extra;
            } else if (op2 < 0x40 && ((op2 & 7u) == 1u || (op2 & 7u) == 3u || (op2 & 7u) == 5u) &&
                       ((op2 >> 3) == 2u || (op2 >> 3) == 3u)) { // 16-bit ADC/SBB (r/m16,r16 | r16,r/m16 | ax,imm16)
                const uint32_t sub = op2 >> 3;
                if ((op2 & 7u) == 5u) {
                    uint16_t imm = 0;
                    ReadGuestBytes(cpu.eip + 2, &imm, 2);
                    const uint32_t r = Alu(cpu, sub, cpu.regs[0], imm, 16);
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | r;
                    cpu.eip += 4;
                } else {
                    auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                    if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 adc/sbb"; return res; }
                    uint16_t rm_v = 0;
                    if (m.is_reg) rm_v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                    else ReadGuestBytes(seg_base + m.ea, &rm_v, 2);
                    const uint16_t r_v = static_cast<uint16_t>(cpu.regs[m.reg] & 0xFFFFu);
                    if ((op2 & 7u) == 1u) {
                        const uint16_t r = static_cast<uint16_t>(Alu(cpu, sub, rm_v, r_v, 16));
                        if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | r;
                        else WriteGuestBytes(seg_base + m.ea, &r, 2);
                    } else {
                        const uint32_t r = Alu(cpu, sub, r_v, rm_v, 16);
                        cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | r;
                    }
                    cpu.eip += 2 + m.insn_len;
                }
            } else if (op2 == 0x0F) { // 0x66 0x0F SSE2 (pxor 0xEF, movdqa 0x6F/0x7F)
                uint8_t op3 = 0;
                read8(cpu.eip + 2, op3);
                auto m = DecodeModRm(cpu.eip + 3, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 0x0F"; return res; }
                if (op3 == 0xEF) { // pxor xmm, xmm/m128
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 16; ++i) cpu.xmm[m.reg][i] ^= src[i];
                } else if (op3 == 0x6F) { // movdqa xmm, xmm/m128
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x7F) { // movdqa xmm/m128, xmm
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 16);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x12) { // movlpd xmm, m64
                    ReadGuestBytes(m.ea, cpu.xmm[m.reg], 8);
                } else if (op3 == 0x13 || op3 == 0xD6) { // movlpd m64, xmm | movq m64/xmm, xmm
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 8);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 8);
                } else if (op3 == 0x6E) { // movd xmm, r/m32
                    uint32_t v = 0;
                    if (m.is_reg) v = cpu.regs[m.rm_reg];
                    else ReadGuestU32(m.ea, v);
                    std::memset(cpu.xmm[m.reg], 0, 16);
                    std::memcpy(cpu.xmm[m.reg], &v, 4);
                } else if (op3 == 0x7E) { // movd r/m32, xmm
                    uint32_t v = 0;
                    std::memcpy(&v, cpu.xmm[m.reg], 4);
                    if (m.is_reg) cpu.regs[m.rm_reg] = v;
                    else WriteGuestU32(m.ea, v);
                } else if (op3 == 0x70) { // pshufd xmm1, xmm2/m128, imm8
                    uint8_t src[16] = {};
                    if (m.is_reg) {
                        std::memcpy(src, cpu.xmm[m.rm_reg], 16);
                    } else {
                        ReadGuestBytes(m.ea, src, 16);
                    }
                    uint8_t imm = 0;
                    read8(cpu.eip + 3 + m.insn_len, imm);
                    uint8_t dst[16] = {};
                    for (int i = 0; i < 4; ++i) {
                        uint8_t sel = (imm >> (i * 2)) & 0x03;
                        std::memcpy(dst + i * 4, src + sel * 4, 4);
                    }
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x2E || op3 == 0x2F) { // ucomisd / comisd
                    double a = 0.0, b = 0.0;
                    std::memcpy(&a, cpu.xmm[m.reg], 8);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &b, 8);
                    if (std::isnan(a) || std::isnan(b)) { cpu.zf = true; cpu.cf = true; cpu.pf = true; }
                    else if (a < b) { cpu.zf = false; cpu.cf = true; cpu.pf = false; }
                    else if (a > b) { cpu.zf = false; cpu.cf = false; cpu.pf = false; }
                    else { cpu.zf = true; cpu.cf = false; cpu.pf = false; }
                    cpu.of = false;
                } else if (op3 >= 0x54 && op3 <= 0x57) { // andpd / andnpd / orpd / xorpd
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 16; ++i) {
                        if (op3 == 0x54) cpu.xmm[m.reg][i] &= src[i];
                        else if (op3 == 0x55) cpu.xmm[m.reg][i] = static_cast<uint8_t>(~cpu.xmm[m.reg][i] & src[i]);
                        else if (op3 == 0x56) cpu.xmm[m.reg][i] |= src[i];
                        else cpu.xmm[m.reg][i] ^= src[i];
                    }
                } else if (op3 == 0x28 || op3 == 0x10) { // movapd / movupd load
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x29 || op3 == 0x11) { // movapd / movupd store
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 16);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x18 || op3 == 0x1F) { // multi-byte NOP / prefetch
                    // no-op
                } else if (op3 == 0x5A) { // cvtpd2ps xmm, xmm/m128
                    double d[2]{};
                    if (m.is_reg) std::memcpy(d, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, d, 16);
                    float f[4] = {static_cast<float>(d[0]), static_cast<float>(d[1]), 0.0f, 0.0f};
                    std::memcpy(cpu.xmm[m.reg], f, 16);
                } else if (op3 == 0xE6) { // cvttpd2dq xmm, xmm/m128
                    double d[2]{};
                    if (m.is_reg) std::memcpy(d, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, d, 16);
                    int32_t iv[4] = {SseCvtI32(d[0], true), SseCvtI32(d[1], true), 0, 0};
                    std::memcpy(cpu.xmm[m.reg], iv, 16);
                } else if (op3 == 0x51 || op3 == 0x58 || op3 == 0x59 || op3 == 0x5C || op3 == 0x5D || op3 == 0x5E || op3 == 0x5F) {
                    double a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    for (int i = 0; i < 2; ++i) {
                        a[i] = SseArith<double>(op3, a[i], b[i]);
                    }
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else if (op3 == 0x74 || op3 == 0x75 || op3 == 0x76) { // pcmpeqb/w/d
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    if (op3 == 0x74) {
                        for (int i = 0; i < 16; ++i) cpu.xmm[m.reg][i] = (cpu.xmm[m.reg][i] == src[i]) ? 0xFFu : 0x00u;
                    } else if (op3 == 0x75) {
                        uint16_t a[8]{}, b[8]{};
                        std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 8; ++i) a[i] = (a[i] == b[i]) ? 0xFFFFu : 0x0000u;
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    } else {
                        uint32_t a[4]{}, b[4]{};
                        std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 4; ++i) a[i] = (a[i] == b[i]) ? 0xFFFFFFFFu : 0x00000000u;
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    }
                } else if (op3 == 0xD7) { // pmovmskb r32, xmm
                    uint32_t mask = 0;
                    for (int i = 0; i < 16; ++i) {
                        if (cpu.xmm[m.rm_reg][i] & 0x80u) mask |= (1u << i);
                    }
                    cpu.regs[m.reg] = mask;
                } else if (op3 == 0xDB || op3 == 0xDF || op3 == 0xEB) { // pand / pandn / por
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 16; ++i) {
                        if (op3 == 0xDB) cpu.xmm[m.reg][i] &= src[i];
                        else if (op3 == 0xDF) cpu.xmm[m.reg][i] = static_cast<uint8_t>(~cpu.xmm[m.reg][i] & src[i]);
                        else cpu.xmm[m.reg][i] |= src[i];
                    }
                } else if (op3 == 0x60 || op3 == 0x61 || op3 == 0x62 || op3 == 0x68 || op3 == 0x69 || op3 == 0x6A) { // punpck*
                    uint8_t src[16]{}, dst[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    if (op3 == 0x60 || op3 == 0x68) {
                        int off = (op3 == 0x68) ? 8 : 0;
                        for (int i = 0; i < 8; ++i) { dst[i * 2] = cpu.xmm[m.reg][off + i]; dst[i * 2 + 1] = src[off + i]; }
                    } else if (op3 == 0x61 || op3 == 0x69) {
                        int off = (op3 == 0x69) ? 8 : 0;
                        for (int i = 0; i < 4; ++i) {
                            std::memcpy(dst + i * 4, cpu.xmm[m.reg] + off + i * 2, 2);
                            std::memcpy(dst + i * 4 + 2, src + off + i * 2, 2);
                        }
                    } else {
                        int off = (op3 == 0x6A) ? 8 : 0;
                        for (int i = 0; i < 2; ++i) {
                            std::memcpy(dst + i * 8, cpu.xmm[m.reg] + off + i * 4, 4);
                            std::memcpy(dst + i * 8 + 4, src + off + i * 4, 4);
                        }
                    }
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                } else if (op3 == 0x73) { // psrlq/psllq/psrldq/pslldq xmm, imm8
                    uint8_t imm = 0;
                    read8(cpu.eip + 3 + m.insn_len, imm);
                    if (m.reg == 3) { // psrldq
                        uint8_t dst[16]{};
                        if (imm < 16) std::memcpy(dst, cpu.xmm[m.rm_reg] + imm, 16 - imm);
                        std::memcpy(cpu.xmm[m.rm_reg], dst, 16);
                    } else if (m.reg == 7) { // pslldq
                        uint8_t dst[16]{};
                        if (imm < 16) std::memcpy(dst + imm, cpu.xmm[m.rm_reg], 16 - imm);
                        std::memcpy(cpu.xmm[m.rm_reg], dst, 16);
                    } else if (m.reg == 2 || m.reg == 6) { // psrlq / psllq
                        uint64_t q[2]{};
                        std::memcpy(q, cpu.xmm[m.rm_reg], 16);
                        if (imm >= 64) { q[0] = 0; q[1] = 0; }
                        else if (m.reg == 2) { q[0] >>= imm; q[1] >>= imm; }
                        else { q[0] <<= imm; q[1] <<= imm; }
                        std::memcpy(cpu.xmm[m.rm_reg], q, 16);
                    }
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x1F || op3 == 0x18) { // 66 0F 1F multi-byte NOP / prefetch
                } else if (op3 == 0x70) { // pshufd xmm, xmm/m128, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    uint32_t src[4]{}, dst[4]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 4; ++i) dst[i] = src[(imm >> (i * 2)) & 3u];
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x71 || op3 == 0x72) { // psrl/psra/psll w/d xmm, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    if (op3 == 0x71) {
                        uint16_t v[8]{}; std::memcpy(v, cpu.xmm[m.rm_reg], 16);
                        for (int i = 0; i < 8; ++i) {
                            if (m.reg == 2) v[i] = (imm >= 16) ? 0 : static_cast<uint16_t>(v[i] >> imm);
                            else if (m.reg == 4) v[i] = static_cast<uint16_t>(static_cast<int16_t>(v[i]) >> std::min<uint8_t>(imm, 15));
                            else if (m.reg == 6) v[i] = (imm >= 16) ? 0 : static_cast<uint16_t>(v[i] << imm);
                        }
                        std::memcpy(cpu.xmm[m.rm_reg], v, 16);
                    } else {
                        uint32_t v[4]{}; std::memcpy(v, cpu.xmm[m.rm_reg], 16);
                        for (int i = 0; i < 4; ++i) {
                            if (m.reg == 2) v[i] = (imm >= 32) ? 0 : (v[i] >> imm);
                            else if (m.reg == 4) v[i] = static_cast<uint32_t>(static_cast<int32_t>(v[i]) >> std::min<uint8_t>(imm, 31));
                            else if (m.reg == 6) v[i] = (imm >= 32) ? 0 : (v[i] << imm);
                        }
                        std::memcpy(cpu.xmm[m.rm_reg], v, 16);
                    }
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0xFC || op3 == 0xF8) { // paddb / psubb
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 16; ++i) {
                        cpu.xmm[m.reg][i] = (op3 == 0xFC) ? static_cast<uint8_t>(cpu.xmm[m.reg][i] + src[i])
                                                          : static_cast<uint8_t>(cpu.xmm[m.reg][i] - src[i]);
                    }
                } else if (op3 == 0xFD || op3 == 0xF9 || op3 == 0xD5) { // paddw / psubw / pmullw
                    uint16_t a[8]{}, b[8]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    for (int i = 0; i < 8; ++i) {
                        if (op3 == 0xFD) a[i] = static_cast<uint16_t>(a[i] + b[i]);
                        else if (op3 == 0xF9) a[i] = static_cast<uint16_t>(a[i] - b[i]);
                        else a[i] = static_cast<uint16_t>(a[i] * b[i]);
                    }
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else if (op3 == 0xFE || op3 == 0xFA) { // paddd / psubd
                    uint32_t a[4]{}, b[4]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    for (int i = 0; i < 4; ++i) a[i] = (op3 == 0xFE) ? (a[i] + b[i]) : (a[i] - b[i]);
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else if (op3 == 0xD4 || op3 == 0xFB || op3 == 0xF4) { // paddq / psubq / pmuludq
                    uint64_t a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    if (op3 == 0xF4) {
                        uint32_t a32[4]{}, b32[4]{};
                        std::memcpy(a32, a, 16); std::memcpy(b32, b, 16);
                        a[0] = static_cast<uint64_t>(a32[0]) * b32[0];
                        a[1] = static_cast<uint64_t>(a32[2]) * b32[2];
                    } else {
                        for (int i = 0; i < 2; ++i) a[i] = (op3 == 0xD4) ? (a[i] + b[i]) : (a[i] - b[i]);
                    }
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else if (op3 == 0x64 || op3 == 0x65 || op3 == 0x66) { // pcmpgtb/w/d
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    if (op3 == 0x64) {
                        for (int i = 0; i < 16; ++i)
                            cpu.xmm[m.reg][i] = (static_cast<int8_t>(cpu.xmm[m.reg][i]) > static_cast<int8_t>(src[i])) ? 0xFFu : 0x00u;
                    } else if (op3 == 0x65) {
                        int16_t a[8]{}, b[8]{}; std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 8; ++i) a[i] = (a[i] > b[i]) ? -1 : 0;
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    } else {
                        int32_t a[4]{}, b[4]{}; std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 4; ++i) a[i] = (a[i] > b[i]) ? -1 : 0;
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    }
                } else if (op3 == 0xD1 || op3 == 0xE1 || op3 == 0xF1 ||
                           op3 == 0xD2 || op3 == 0xE2 || op3 == 0xF2 ||
                           op3 == 0xD3 || op3 == 0xF3) { // psrl/psra/psll w/d/q xmm, xmm/m128
                    uint64_t cnt = 0;
                    if (m.is_reg) std::memcpy(&cnt, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, &cnt, 8);
                    if (op3 == 0xD1 || op3 == 0xE1 || op3 == 0xF1) {
                        uint16_t v[8]{}; std::memcpy(v, cpu.xmm[m.reg], 16);
                        for (int i = 0; i < 8; ++i) {
                            if (op3 == 0xD1) v[i] = (cnt >= 16) ? 0 : static_cast<uint16_t>(v[i] >> cnt);
                            else if (op3 == 0xE1) v[i] = static_cast<uint16_t>(static_cast<int16_t>(v[i]) >> std::min<uint64_t>(cnt, 15));
                            else v[i] = (cnt >= 16) ? 0 : static_cast<uint16_t>(v[i] << cnt);
                        }
                        std::memcpy(cpu.xmm[m.reg], v, 16);
                    } else if (op3 == 0xD2 || op3 == 0xE2 || op3 == 0xF2) {
                        uint32_t v[4]{}; std::memcpy(v, cpu.xmm[m.reg], 16);
                        for (int i = 0; i < 4; ++i) {
                            if (op3 == 0xD2) v[i] = (cnt >= 32) ? 0 : (v[i] >> cnt);
                            else if (op3 == 0xE2) v[i] = static_cast<uint32_t>(static_cast<int32_t>(v[i]) >> std::min<uint64_t>(cnt, 31));
                            else v[i] = (cnt >= 32) ? 0 : (v[i] << cnt);
                        }
                        std::memcpy(cpu.xmm[m.reg], v, 16);
                    } else {
                        uint64_t v[2]{}; std::memcpy(v, cpu.xmm[m.reg], 16);
                        for (int i = 0; i < 2; ++i) {
                            if (cnt >= 64) v[i] = 0;
                            else if (op3 == 0xD3) v[i] >>= cnt;
                            else v[i] <<= cnt;
                        }
                        std::memcpy(cpu.xmm[m.reg], v, 16);
                    }
                } else if (op3 == 0x63 || op3 == 0x67 || op3 == 0x6B) { // packsswb / packuswb / packssdw
                    uint8_t src[16]{}, dst[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    if (op3 == 0x63 || op3 == 0x67) {
                        int16_t a[8]{}, b[8]{};
                        std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 8; ++i) {
                            if (op3 == 0x63) {
                                dst[i] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp<int16_t>(a[i], -128, 127)));
                                dst[8 + i] = static_cast<uint8_t>(static_cast<int8_t>(std::clamp<int16_t>(b[i], -128, 127)));
                            } else {
                                dst[i] = static_cast<uint8_t>(std::clamp<int16_t>(a[i], 0, 255));
                                dst[8 + i] = static_cast<uint8_t>(std::clamp<int16_t>(b[i], 0, 255));
                            }
                        }
                    } else {
                        int32_t a[4]{}, b[4]{};
                        int16_t out16[8]{};
                        std::memcpy(a, cpu.xmm[m.reg], 16); std::memcpy(b, src, 16);
                        for (int i = 0; i < 4; ++i) {
                            out16[i] = static_cast<int16_t>(std::clamp<int32_t>(a[i], -32768, 32767));
                            out16[4 + i] = static_cast<int16_t>(std::clamp<int32_t>(b[i], -32768, 32767));
                        }
                        std::memcpy(dst, out16, 16);
                    }
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                } else if (op3 == 0x6C || op3 == 0x6D) { // punpcklqdq / punpckhqdq
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, src, 16);
                    if (op3 == 0x6C) {
                        std::memcpy(cpu.xmm[m.reg] + 8, src, 8);
                    } else {
                        std::memmove(cpu.xmm[m.reg], cpu.xmm[m.reg] + 8, 8);
                        std::memcpy(cpu.xmm[m.reg] + 8, src + 8, 8);
                    }
                } else if (op3 == 0xC4 || op3 == 0xC5) { // pinsrw / pextrw
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    if (op3 == 0xC4) {
                        uint16_t w = 0;
                        if (m.is_reg) w = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                        else ReadGuestBytes(m.ea, &w, 2);
                        std::memcpy(cpu.xmm[m.reg] + (imm & 7u) * 2u, &w, 2);
                    } else {
                        uint16_t w = 0;
                        std::memcpy(&w, cpu.xmm[m.rm_reg] + (imm & 7u) * 2u, 2);
                        cpu.regs[m.reg] = static_cast<uint32_t>(w);
                    }
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0xB6 || op3 == 0xBE) { // movzx / movsx r16, r/m8
                    uint8_t v = 0;
                    if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
                    else if (!ReadGuestBytes(seg_base + m.ea, &v, 1)) { res.steps_executed = step; res.error = "Read fault 0x66 0x0F B6/BE"; return res; }
                    uint16_t w = (op3 == 0xBE) ? static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(v))) : static_cast<uint16_t>(v);
                    cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | w;
                } else if (op3 == 0xAF) { // imul r16, r/m16
                    uint16_t rhs = 0;
                    if (m.is_reg) rhs = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                    else ReadGuestBytes(seg_base + m.ea, &rhs, 2);
                    int32_t prod = static_cast<int32_t>(static_cast<int16_t>(cpu.regs[m.reg] & 0xFFFFu)) * static_cast<int32_t>(static_cast<int16_t>(rhs));
                    uint16_t out16 = static_cast<uint16_t>(prod & 0xFFFF);
                    cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | out16;
                    cpu.cf = cpu.of = (prod != static_cast<int32_t>(static_cast<int16_t>(out16)));
                } else if (op3 >= 0x40 && op3 <= 0x4F) { // cmovcc r16, r/m16
                    uint16_t v = 0;
                    if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                    else ReadGuestBytes(seg_base + m.ea, &v, 2);
                    if (EvalJcc(op3, cpu)) cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | v;
                } else if (op3 == 0x14 || op3 == 0x15) { // unpcklpd / unpckhpd xmm, xmm/m128
                    // Sims2EP9.exe 0xe698cd: 66 0F 14 FF unpcklpd xmm7, xmm7 (CRT SSE2 pow/exp kernel).
                    uint64_t a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    const int h = (op3 == 0x15) ? 1 : 0;
                    const uint64_t r[2] = {a[h], b[h]};
                    std::memcpy(cpu.xmm[m.reg], r, 16);
                } else if (op3 == 0x16) { // movhpd xmm, m64
                    if (!m.is_reg) ReadGuestBytes(seg_base + m.ea, cpu.xmm[m.reg] + 8, 8);
                } else if (op3 == 0x17) { // movhpd m64, xmm
                    if (!m.is_reg) WriteGuestBytes(seg_base + m.ea, cpu.xmm[m.reg] + 8, 8);
                } else if (op3 == 0x2B || op3 == 0xE7) { // movntpd / movntdq m128, xmm
                    if (!m.is_reg) WriteGuestBytes(seg_base + m.ea, cpu.xmm[m.reg], 16);
                } else if (op3 == 0x50) { // movmskpd r32, xmm
                    const uint32_t mask = ((cpu.xmm[m.rm_reg][7] >> 7) & 1u) | (((cpu.xmm[m.rm_reg][15] >> 7) & 1u) << 1);
                    cpu.regs[m.reg] = mask;
                } else if (op3 == 0x5B) { // cvtps2dq xmm, xmm/m128
                    float f[4]{}; int32_t iv[4]{};
                    if (m.is_reg) std::memcpy(f, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, f, 16);
                    for (int i = 0; i < 4; ++i) iv[i] = SseCvtI32(f[i], false);
                    std::memcpy(cpu.xmm[m.reg], iv, 16);
                } else if (op3 == 0x2A) { // cvtpi2pd xmm, mm/m64
                    int32_t iv[2]{};
                    if (m.is_reg) std::memcpy(iv, &cpu.mm[m.rm_reg], 8); else ReadGuestBytes(seg_base + m.ea, iv, 8);
                    const double d[2] = {static_cast<double>(iv[0]), static_cast<double>(iv[1])};
                    std::memcpy(cpu.xmm[m.reg], d, 16);
                } else if (op3 == 0x2C || op3 == 0x2D) { // cvttpd2pi / cvtpd2pi mm, xmm/m128
                    double d[2]{};
                    if (m.is_reg) std::memcpy(d, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, d, 16);
                    const int32_t iv[2] = {SseCvtI32(d[0], op3 == 0x2C), SseCvtI32(d[1], op3 == 0x2C)};
                    std::memcpy(&cpu.mm[m.reg], iv, 8);
                } else if (op3 == 0xC2) { // cmppd xmm, xmm/m128, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    double a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    uint64_t r[2];
                    for (int i = 0; i < 2; ++i) r[i] = macky_lifted::fcmp_pred<double>(a[i], b[i], imm) ? ~0ull : 0ull;
                    std::memcpy(cpu.xmm[m.reg], r, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0xC6) { // shufpd xmm, xmm/m128, imm8
                    uint8_t imm = 0; read8(cpu.eip + 3 + m.insn_len, imm);
                    uint64_t a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    const uint64_t r[2] = {a[imm & 1u], b[(imm >> 1) & 1u]};
                    std::memcpy(cpu.xmm[m.reg], r, 16);
                    cpu.eip += 3 + m.insn_len + 1;
                    continue;
                } else if (op3 == 0x7C || op3 == 0x7D || op3 == 0xD0) { // haddpd / hsubpd / addsubpd (SSE3)
                    double a[2]{}, b[2]{}, r[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    if (op3 == 0xD0) {
                        r[0] = SseArith<double>(0x5C, a[0], b[0]); r[1] = SseArith<double>(0x58, a[1], b[1]);
                    } else {
                        const uint8_t f = (op3 == 0x7C) ? 0x58 : 0x5C;
                        r[0] = SseArith<double>(f, a[0], a[1]); r[1] = SseArith<double>(f, b[0], b[1]);
                    }
                    std::memcpy(cpu.xmm[m.reg], r, 16);
                } else if (op3 == 0xF7 && m.is_reg) { // maskmovdqu xmm1, xmm2 -> ds:[edi]
                    for (int i = 0; i < 16; ++i) {
                        if (cpu.xmm[m.rm_reg][i] & 0x80u) WriteGuestBytes(seg_base + cpu.regs[7] + i, &cpu.xmm[m.reg][i], 1);
                    }
                } else if (SseIntHalfwise(op3)) { // remaining lane-wise packed integer ops (pminub, pavgb, paddus*, pmaddwd, psadbw, ...)
                    uint64_t a[2]{}, b[2]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    for (int i = 0; i < 2; ++i) mmx::Binary(op3, a[i], b[i], a[i]);
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else {
                    std::ostringstream oss;
                    oss << "Unsupported 0x66 0x0F 0x" << std::hex << static_cast<int>(op3) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
                cpu.eip += 3 + m.insn_len;
            } else if (op2 == 0xA1) { // MOV ax, [moffs32]
                uint32_t addr = 0; read32(cpu.eip + 2, addr);
                uint16_t v = 0; ReadGuestBytes(seg_base + addr, &v, 2);
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | v;
                cpu.eip += 6;
            } else if (op2 == 0xA3) { // MOV [moffs32], ax
                uint32_t addr = 0; read32(cpu.eip + 2, addr);
                uint16_t v = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                WriteGuestBytes(seg_base + addr, &v, 2);
                cpu.eip += 6;
            } else if (op2 == 0xA5) { // MOVSW
                const int32_t dir = cpu.df ? -1 : 1;
                uint16_t v = 0; ReadGuestBytes(cpu.regs[6], &v, 2);
                WriteGuestBytes(cpu.regs[7], &v, 2);
                cpu.regs[6] += dir * 2; cpu.regs[7] += dir * 2; cpu.eip += 2;
            } else if (op2 == 0xAB) { // STOSW
                const int32_t dir = cpu.df ? -1 : 1;
                uint16_t v = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                WriteGuestBytes(cpu.regs[7], &v, 2);
                cpu.regs[7] += dir * 2; cpu.eip += 2;
            } else if (op2 == 0x90) { // 2-byte NOP (66 90)
                cpu.eip += 2;
            } else if (op2 == 0x98) { // CBW
                int16_t v = static_cast<int16_t>(static_cast<int8_t>(cpu.regs[0] & 0xFFu));
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | static_cast<uint16_t>(v);
                cpu.eip += 2;
            } else if (op2 == 0x99) { // CWD
                uint16_t dx = (cpu.regs[0] & 0x8000u) ? 0xFFFFu : 0u;
                cpu.regs[2] = (cpu.regs[2] & 0xFFFF0000u) | dx;
                cpu.eip += 2;
            } else if (op2 == 0xF3) { // 0x66 0xF3 REP 16-bit string op
                uint8_t op3 = 0;
                read8(cpu.eip + 2, op3);
                uint32_t count = cpu.regs[1];
                const int32_t dir = cpu.df ? -1 : 1;
                if (op3 == 0xA5) { // rep movsw
                    while (count > 0) {
                        uint16_t w = 0;
                        if (!ReadGuestBytes(cpu.regs[6], &w, 2)) break;
                        WriteGuestBytes(cpu.regs[7], &w, 2);
                        cpu.regs[6] += dir * 2; cpu.regs[7] += dir * 2; --count;
                    }
                    cpu.regs[1] = count; cpu.eip += 3;
                } else if (op3 == 0xAB) { // rep stosw
                    uint16_t ax = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                    while (count > 0) {
                        WriteGuestBytes(cpu.regs[7], &ax, 2);
                        cpu.regs[7] += dir * 2; --count;
                    }
                    cpu.regs[1] = count; cpu.eip += 3;
                } else if (op3 == 0xA4) { // rep movsb
                    while (count > 0) {
                        uint8_t b = 0;
                        if (!ReadGuestBytes(cpu.regs[6], &b, 1)) break;
                        WriteGuestBytes(cpu.regs[7], &b, 1);
                        cpu.regs[6] += dir; cpu.regs[7] += dir; --count;
                    }
                    cpu.regs[1] = count; cpu.eip += 3;
                } else if (op3 == 0xAA) { // rep stosb
                    uint8_t al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
                    while (count > 0) {
                        WriteGuestBytes(cpu.regs[7], &al, 1);
                        cpu.regs[7] += dir; --count;
                    }
                    cpu.regs[1] = count; cpu.eip += 3;
                } else if (op3 == 0xA7 || op3 == 0xAF) { // repe cmpsw / repe scasw
                    const uint16_t ax = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                    while (count > 0) {
                        uint16_t a = ax, b = 0;
                        if (op3 == 0xA7 && !ReadGuestBytes(cpu.regs[6], &a, 2)) break;
                        if (!ReadGuestBytes(cpu.regs[7], &b, 2)) break;
                        if (op3 == 0xA7) cpu.regs[6] += dir * 2;
                        cpu.regs[7] += dir * 2; --count;
                        const uint16_t r = static_cast<uint16_t>(a - b);
                        cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x8000u) != 0; cpu.cf = (a < b);
                        cpu.of = (((a ^ b) & (a ^ r)) & 0x8000u) != 0;
                        cpu.af = ((a ^ b ^ r) & 0x10u) != 0;
                        if (!cpu.zf) break;
                    }
                    cpu.regs[1] = count; cpu.eip += 3;
                } else if (op3 == 0x90) { // pause
                    cpu.eip += 3;
                } else {
                    std::ostringstream oss;
                    oss << "Unsupported 0x66 0xF3 0x" << std::hex << static_cast<int>(op3) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
            } else if (op2 == 0x05 || op2 == 0x0D || op2 == 0x25 || op2 == 0x2D || op2 == 0x35 || op2 == 0x3D || op2 == 0xA9) { // ALU/TEST ax, imm16
                uint16_t imm16 = 0;
                ReadGuestBytes(cpu.eip + 2, &imm16, 2);
                const uint16_t a = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                uint16_t out_v = a;
                bool wb = true;
                if (op2 == 0xA9) { const uint16_t t = a & imm16; cpu.zf = (t == 0); cpu.pf = EvenParity(t); cpu.sf = (t & 0x8000u) != 0; cpu.cf = false; cpu.of = false; wb = false; }
                else { out_v = static_cast<uint16_t>(Alu(cpu, static_cast<uint32_t>(op2 >> 3), a, imm16, 16)); wb = op2 != 0x3D; }
                if (wb) cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | out_v;
                cpu.eip += 4;
            } else if (op2 == 0x01 || op2 == 0x03 || op2 == 0x09 || op2 == 0x0B || op2 == 0x21 || op2 == 0x23 ||
                       op2 == 0x29 || op2 == 0x2B || op2 == 0x31 || op2 == 0x33 || op2 == 0x39 || op2 == 0x3B || op2 == 0x85) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 ALU"; return res; }
                uint16_t rm_v = 0;
                if (m.is_reg) rm_v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else ReadGuestBytes(seg_base + m.ea, &rm_v, 2);
                uint16_t r_v = static_cast<uint16_t>(cpu.regs[m.reg] & 0xFFFFu);
                const bool to_reg = (op2 == 0x03 || op2 == 0x0B || op2 == 0x23 || op2 == 0x2B || op2 == 0x33 || op2 == 0x3B);
                uint16_t a = to_reg ? r_v : rm_v;
                uint16_t b = to_reg ? rm_v : r_v;
                uint16_t out_v = 0;
                bool wb = true;
                if (op2 == 0x85) {
                    uint16_t t = rm_v & r_v;
                    cpu.zf = (t == 0); cpu.pf = EvenParity(t); cpu.sf = (t & 0x8000u) != 0; cpu.cf = false; cpu.of = false; wb = false;
                } else if (op2 == 0x01 || op2 == 0x03) {
                    uint32_t s = static_cast<uint32_t>(a) + b;
                    out_v = static_cast<uint16_t>(s);
                    cpu.cf = (s >> 16) != 0; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0;
                    cpu.of = (((a ^ out_v) & (b ^ out_v)) & 0x8000u) != 0;
                    cpu.af = ((a ^ b ^ out_v) & 0x10u) != 0;
                } else if (op2 == 0x09 || op2 == 0x0B) {
                    out_v = a | b; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0; cpu.cf = false; cpu.of = false;
                } else if (op2 == 0x21 || op2 == 0x23) {
                    out_v = a & b; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0; cpu.cf = false; cpu.of = false;
                } else if (op2 == 0x31 || op2 == 0x33) {
                    out_v = a ^ b; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0; cpu.cf = false; cpu.of = false;
                } else {
                    out_v = static_cast<uint16_t>(a - b);
                    cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0; cpu.cf = (a < b);
                    cpu.of = (((a ^ b) & (a ^ out_v)) & 0x8000u) != 0;
                    cpu.af = ((a ^ b ^ out_v) & 0x10u) != 0;
                    if (op2 == 0x39 || op2 == 0x3B) wb = false;
                }
                if (wb) {
                    if (to_reg) cpu.regs[m.reg] = (cpu.regs[m.reg] & 0xFFFF0000u) | out_v;
                    else if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | out_v;
                    else WriteGuestBytes(seg_base + m.ea, &out_v, 2);
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 >= 0x40 && op2 <= 0x4F) { // 16-bit INC/DEC r16
                uint8_t r = static_cast<uint8_t>(op2 & 7u);
                uint16_t v = static_cast<uint16_t>(cpu.regs[r] & 0xFFFFu);
                bool is_inc = (op2 < 0x48);
                uint16_t out_v = is_inc ? static_cast<uint16_t>(v + 1u) : static_cast<uint16_t>(v - 1u);
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x8000u) != 0;
                cpu.of = is_inc ? (v == 0x7FFFu) : (v == 0x8000u);
                cpu.af = ((v ^ out_v) & 0x10u) != 0;
                cpu.regs[r] = (cpu.regs[r] & 0xFFFF0000u) | out_v;
                cpu.eip += 2;
            } else if (op2 == 0xFF) { // 16-bit INC /0, DEC /1, PUSH /6
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 0xFF"; return res; }
                uint16_t v = 0;
                if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else if (!ReadGuestBytes(seg_base + m.ea, &v, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 0xFF"; return res; }
                if (m.reg == 0 || m.reg == 1) {
                    uint16_t r = (m.reg == 0) ? static_cast<uint16_t>(v + 1u) : static_cast<uint16_t>(v - 1u);
                    cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x8000u) != 0;
                    cpu.of = (m.reg == 0) ? (v == 0x7FFFu) : (v == 0x8000u);
                    cpu.af = ((v ^ r) & 0x10u) != 0;
                    if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | r;
                    else WriteGuestBytes(seg_base + m.ea, &r, 2);
                } else if (m.reg == 6) {
                    cpu.regs[4] -= 2u;
                    WriteGuestBytes(cpu.regs[4], &v, 2);
                } else {
                    res.steps_executed = step; res.error = "Unsupported 0x66 0xFF subop"; return res;
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x9C) { // PUSHF (16-bit)
                const uint16_t fl = static_cast<uint16_t>(0x0002u | (cpu.cf ? 1u : 0u) | (cpu.pf ? 4u : 0u) | (cpu.zf ? 0x40u : 0u) |
                                                          (cpu.sf ? 0x80u : 0u) | (cpu.df ? 0x400u : 0u) | (cpu.of ? 0x800u : 0u) | 0x200u |
                                                          (cpu.af ? 0x10u : 0u));
                cpu.regs[4] -= 2;
                if (!WriteGuestBytes(cpu.regs[4], &fl, 2)) { res.steps_executed = step; res.error = "Write fault 0x66 0x9C"; return res; }
                cpu.eip += 2;
            } else if (op2 == 0x9D) { // POPF (16-bit)
                uint16_t fl = 0;
                if (!ReadGuestBytes(cpu.regs[4], &fl, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 0x9D"; return res; }
                cpu.regs[4] += 2;
                cpu.cf = (fl & 1u) != 0; cpu.pf = (fl & 4u) != 0; cpu.zf = (fl & 0x40u) != 0; cpu.sf = (fl & 0x80u) != 0;
                cpu.df = (fl & 0x400u) != 0; cpu.of = (fl & 0x800u) != 0; cpu.af = (fl & 0x10u) != 0;
                cpu.eip += 2;
            } else if (op2 >= 0xB8 && op2 <= 0xBF) { // MOV r16, imm16
                uint16_t imm16 = 0;
                if (!ReadGuestBytes(cpu.eip + 2, &imm16, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 0xB8"; return res; }
                const uint8_t reg = static_cast<uint8_t>(op2 - 0xB8u);
                cpu.regs[reg] = (cpu.regs[reg] & 0xFFFF0000u) | imm16;
                cpu.eip += 4;
            } else if (op2 >= 0x50 && op2 <= 0x57) { // PUSH r16
                const uint16_t v = static_cast<uint16_t>(cpu.regs[op2 - 0x50u] & 0xFFFFu);
                cpu.regs[4] -= 2;
                if (!WriteGuestBytes(cpu.regs[4], &v, 2)) { res.steps_executed = step; res.error = "Write fault 0x66 PUSH r16"; return res; }
                cpu.eip += 2;
            } else if (op2 >= 0x58 && op2 <= 0x5F) { // POP r16
                uint16_t v = 0;
                if (!ReadGuestBytes(cpu.regs[4], &v, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 POP r16"; return res; }
                cpu.regs[4] += 2;
                const uint8_t reg = static_cast<uint8_t>(op2 - 0x58u);
                cpu.regs[reg] = (cpu.regs[reg] & 0xFFFF0000u) | v;
                cpu.eip += 2;
            } else if (op2 >= 0x91 && op2 <= 0x97) { // XCHG ax, r16
                const uint8_t reg = static_cast<uint8_t>(op2 - 0x90u);
                const uint16_t ax = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                const uint16_t r16 = static_cast<uint16_t>(cpu.regs[reg] & 0xFFFFu);
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | r16;
                cpu.regs[reg] = (cpu.regs[reg] & 0xFFFF0000u) | ax;
                cpu.eip += 2;
            } else if (op2 == 0xF7) { // Group 3 16-bit TEST/NOT/NEG/MUL/IMUL/DIV/IDIV
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x66 0xF7"; return res; }
                uint16_t v = 0;
                if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                else if (!ReadGuestBytes(seg_base + m.ea, &v, 2)) { res.steps_executed = step; res.error = "Read fault 0x66 0xF7"; return res; }
                uint32_t extra = 0;
                if (m.reg == 0 || m.reg == 1) {
                    uint16_t imm16 = 0; ReadGuestBytes(cpu.eip + 2 + m.insn_len, &imm16, 2);
                    const uint16_t r = v & imm16;
                    cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x8000u) != 0; cpu.cf = false; cpu.of = false;
                    extra = 2;
                } else if (m.reg == 2) {
                    const uint16_t r = static_cast<uint16_t>(~v);
                    if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | r;
                    else WriteGuestBytes(seg_base + m.ea, &r, 2);
                } else if (m.reg == 3) {
                    cpu.cf = (v != 0);
                    cpu.of = (v == 0x8000u);
                    cpu.af = (v & 0xFu) != 0; // 0 - v borrows from bit 4 unless the low nibble is 0
                    const uint16_t r = static_cast<uint16_t>(0u - v);
                    cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x8000u) != 0;
                    if (m.is_reg) cpu.regs[m.rm_reg] = (cpu.regs[m.rm_reg] & 0xFFFF0000u) | r;
                    else WriteGuestBytes(seg_base + m.ea, &r, 2);
                } else if (m.reg == 4) {
                    const uint32_t prod = static_cast<uint32_t>(cpu.regs[0] & 0xFFFFu) * v;
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | (prod & 0xFFFFu);
                    cpu.regs[2] = (cpu.regs[2] & 0xFFFF0000u) | ((prod >> 16) & 0xFFFFu);
                    cpu.cf = cpu.of = ((prod >> 16) != 0);
                } else if (m.reg == 5) {
                    const int32_t prod = static_cast<int32_t>(static_cast<int16_t>(cpu.regs[0] & 0xFFFFu)) * static_cast<int16_t>(v);
                    const uint16_t lo = static_cast<uint16_t>(prod & 0xFFFF);
                    const uint16_t hi = static_cast<uint16_t>((prod >> 16) & 0xFFFF);
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | lo;
                    cpu.regs[2] = (cpu.regs[2] & 0xFFFF0000u) | hi;
                    cpu.cf = cpu.of = (static_cast<int32_t>(static_cast<int16_t>(lo)) != prod);
                } else if (m.reg == 6 && v != 0) {
                    const uint32_t dvd = ((cpu.regs[2] & 0xFFFFu) << 16) | (cpu.regs[0] & 0xFFFFu);
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | ((dvd / v) & 0xFFFFu);
                    cpu.regs[2] = (cpu.regs[2] & 0xFFFF0000u) | ((dvd % v) & 0xFFFFu);
                } else if (m.reg == 7 && v != 0) {
                    const int32_t dvd = static_cast<int32_t>(((cpu.regs[2] & 0xFFFFu) << 16) | (cpu.regs[0] & 0xFFFFu));
                    const int16_t dv = static_cast<int16_t>(v);
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | (static_cast<uint16_t>(dvd / dv));
                    cpu.regs[2] = (cpu.regs[2] & 0xFFFF0000u) | (static_cast<uint16_t>(dvd % dv));
                }
                cpu.eip += 2 + m.insn_len + extra;
            } else {
                std::ostringstream oss;
                oss << "Unsupported 0x66 0x" << std::hex << static_cast<int>(op2) << " at 0x" << cpu.eip;
                res.steps_executed = step; res.error = oss.str(); return res;
            }
        } else if (op == 0x69 || op == 0x6B) { // IMUL r32, r/m32, imm32/imm8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed IMUL"; return res; }
            uint32_t v = 0;
            if (m.is_reg) v = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Read fault IMUL"; return res; }
            int32_t imm = 0;
            uint32_t imm_sz = (op == 0x6B) ? 1u : 4u;
            if (op == 0x6B) { uint8_t i8 = 0; read8(cpu.eip + 1 + m.insn_len, i8); imm = static_cast<int8_t>(i8); }
            else { ReadGuestBytes(cpu.eip + 1 + m.insn_len, &imm, 4); }
            int64_t prod = static_cast<int64_t>(static_cast<int32_t>(v)) * static_cast<int64_t>(imm);
            cpu.regs[m.reg] = static_cast<uint32_t>(prod & 0xFFFFFFFFll);
            cpu.cf = cpu.of = prod != static_cast<int32_t>(prod);
            cpu.eip += 1 + m.insn_len + imm_sz;
        } else if (op == 0x6A) { // PUSH imm8
            uint8_t imm8 = 0;
            read8(cpu.eip + 1, imm8);
            Push32(cpu, static_cast<uint32_t>(static_cast<int8_t>(imm8)));
            cpu.eip += 2;
        } else if (op == 0x68) { // PUSH imm32
            uint32_t imm32 = 0;
            read32(cpu.eip + 1, imm32);
            Push32(cpu, imm32);
            cpu.eip += 5;
        } else if (op >= 0xB0 && op <= 0xB7) { // MOV r8, imm8
            uint8_t imm8 = 0;
            read8(cpu.eip + 1, imm8);
            WriteReg8(cpu, op - 0xB0, imm8);
            cpu.eip += 2;
        } else if (op == 0xC6) { // MOV r/m8, imm8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok || m.reg != 0) { res.steps_executed = step; res.error = "Unsupported 0xC6"; return res; }
            uint8_t imm8 = 0;
            read8(cpu.eip + 1 + m.insn_len, imm8);
            if (m.is_reg) WriteReg8(cpu, m.rm_reg, imm8);
            else if (!WriteGuestBytes(m.ea, &imm8, 1)) { res.steps_executed = step; res.error = "Write fault 0xC6"; return res; }
            cpu.eip += 1 + m.insn_len + 1;
        } else if (op == 0x00 || op == 0x02 || op == 0x08 || op == 0x0A || op == 0x10 || op == 0x12 ||
                   op == 0x18 || op == 0x1A || op == 0x20 || op == 0x22 ||
                   op == 0x28 || op == 0x2A || op == 0x30 || op == 0x32 || op == 0x38 || op == 0x3A || op == 0x84) { // 8-bit ALU
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 8-bit ALU"; return res; }
            uint8_t rm_v = 0;
            if (m.is_reg) rm_v = ReadReg8(cpu, m.rm_reg);
            else if (!ReadGuestBytes(seg_base + m.ea, &rm_v, 1)) {
                std::ostringstream oss;
                oss << "Read fault 8-bit ALU at EIP=0x" << std::hex << cpu.eip << " EA=0x" << (seg_base + m.ea) << " [calls:";
                for (const auto& ci : recent_imports.List()) oss << " " << ci;
                oss << "]";
                res.steps_executed = step; res.error = oss.str(); return res;
            }
            uint8_t r_v = ReadReg8(cpu, m.reg);
            const bool to_reg = (op == 0x02 || op == 0x0A || op == 0x12 || op == 0x1A || op == 0x22 || op == 0x2A || op == 0x32 || op == 0x3A);
            uint8_t a = to_reg ? r_v : rm_v;
            uint8_t b = to_reg ? rm_v : r_v;
            uint8_t out_v = 0;
            bool write_back = true;
            if (op == 0x84) {
                cpu.zf = ((rm_v & r_v) == 0); cpu.pf = EvenParity(rm_v & r_v);
                cpu.sf = ((rm_v & r_v) & 0x80u) != 0;
                cpu.cf = false; cpu.of = false;
                write_back = false;
            } else if (op == 0x00 || op == 0x02 || op == 0x10 || op == 0x12) {
                uint16_t carry = (op == 0x10 || op == 0x12) && cpu.cf ? 1u : 0u;
                uint16_t sum = static_cast<uint16_t>(a) + b + carry;
                out_v = static_cast<uint8_t>(sum);
                cpu.cf = (sum >> 8) != 0; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0;
                cpu.of = (((a ^ out_v) & (b ^ out_v)) & 0x80u) != 0;
                cpu.af = ((a ^ b ^ out_v) & 0x10u) != 0;
            } else if (op == 0x08 || op == 0x0A) {
                out_v = a | b;
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else if (op == 0x20 || op == 0x22) {
                out_v = a & b;
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else if (op == 0x30 || op == 0x32) {
                out_v = a ^ b;
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else { // 0x18/0x1A SBB, 0x28/0x2A SUB, 0x38/0x3A CMP
                uint16_t borrow = (op == 0x18 || op == 0x1A) && cpu.cf ? 1u : 0u;
                out_v = static_cast<uint8_t>(static_cast<uint16_t>(a) - b - borrow);
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0;
                cpu.cf = (static_cast<uint16_t>(a) < static_cast<uint16_t>(b) + borrow);
                cpu.of = (((a ^ b) & (a ^ out_v)) & 0x80u) != 0;
                cpu.af = ((a ^ b ^ out_v) & 0x10u) != 0;
                if (op == 0x38 || op == 0x3A) write_back = false;
            }
            if (write_back) {
                if (to_reg) WriteReg8(cpu, m.reg, out_v);
                else if (m.is_reg) WriteReg8(cpu, m.rm_reg, out_v);
                else WriteGuestBytes(seg_base + m.ea, &out_v, 1);
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0x04 || op == 0x0C || op == 0x14 || op == 0x1C || op == 0x24 || op == 0x2C || op == 0x34 || op == 0x3C || op == 0xA8) { // ALU/TEST al, imm8
            uint8_t imm8 = 0;
            read8(cpu.eip + 1, imm8);
            uint8_t al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
            uint8_t out_v = al;
            bool wb = true;
            if (op == 0xA8) {
                uint8_t r = al & imm8;
                cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x80u) != 0; cpu.cf = false; cpu.of = false; wb = false;
            } else if (op == 0x04 || op == 0x14) {
                uint16_t carry = (op == 0x14 && cpu.cf) ? 1u : 0u;
                uint16_t s = static_cast<uint16_t>(al) + imm8 + carry;
                out_v = static_cast<uint8_t>(s);
                cpu.cf = (s >> 8) != 0; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0;
                cpu.of = (((al ^ out_v) & (imm8 ^ out_v)) & 0x80u) != 0;
                cpu.af = ((al ^ imm8 ^ out_v) & 0x10u) != 0;
            } else if (op == 0x0C) {
                out_v = al | imm8; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else if (op == 0x24) {
                out_v = al & imm8; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else if (op == 0x34) {
                out_v = al ^ imm8; cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else { // 0x1C SBB, 0x2C SUB, 0x3C CMP
                uint16_t borrow = (op == 0x1C && cpu.cf) ? 1u : 0u;
                out_v = static_cast<uint8_t>(static_cast<uint16_t>(al) - imm8 - borrow);
                cpu.zf = (out_v == 0); cpu.pf = EvenParity(out_v); cpu.sf = (out_v & 0x80u) != 0;
                cpu.cf = (static_cast<uint16_t>(al) < static_cast<uint16_t>(imm8) + borrow);
                cpu.of = (((al ^ imm8) & (al ^ out_v)) & 0x80u) != 0;
                cpu.af = ((al ^ imm8 ^ out_v) & 0x10u) != 0;
                if (op == 0x3C) wb = false;
            }
            if (wb) cpu.regs[0] = (cpu.regs[0] & 0xFFFFFF00u) | out_v;
            cpu.eip += 2;
        } else if (op >= 0xB8 && op <= 0xBF) { // MOV r32, imm32
            uint32_t imm32 = 0;
            read32(cpu.eip + 1, imm32);
            cpu.regs[op - 0xB8] = imm32;
            cpu.eip += 5;
        } else if (op >= 0x40 && op <= 0x47) { // INC r32
            const uint32_t r = op - 0x40;
            const bool old_cf = cpu.cf; // INC leaves CF alone
            cpu.regs[r] = Alu(cpu, 0, cpu.regs[r], 1, 32);
            cpu.cf = old_cf;
            cpu.eip += 1;
        } else if (op >= 0x48 && op <= 0x4F) { // DEC r32
            const uint32_t r = op - 0x48;
            const bool old_cf = cpu.cf; // DEC leaves CF alone
            cpu.regs[r] = Alu(cpu, 5, cpu.regs[r], 1, 32);
            cpu.cf = old_cf;
            cpu.eip += 1;
        } else if (op == 0x88 || op == 0x8A) { // MOV r/m8, r8 | MOV r8, r/m8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x88/0x8A"; return res; }
            if (op == 0x88) {
                uint8_t v = ReadReg8(cpu, m.reg);
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, v);
                else if (!WriteGuestBytes(m.ea, &v, 1)) {
                    std::ostringstream oss;
                    oss << "Write fault 0x88 at EIP=0x" << std::hex << cpu.eip << " EA=0x" << m.ea;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
            } else {
                uint8_t v = 0;
                if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
                else if (!ReadGuestBytes(m.ea, &v, 1)) {
                    std::ostringstream oss;
                    oss << "Read fault 0x8A at EIP=0x" << std::hex << cpu.eip << " EA=0x" << m.ea;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
                WriteReg8(cpu, m.reg, v);
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0xC1 || op == 0xD3 || op == 0xD1) { // group 2 r/m32, imm8/cl/1
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed shift"; return res; }
            uint8_t cnt = 1;
            uint32_t extra = 0;
            if (op == 0xC1) { read8(cpu.eip + 1 + m.insn_len, cnt); extra = 1; }
            else if (op == 0xD3) { cnt = static_cast<uint8_t>(cpu.regs[1] & 0xFFu); }
            uint32_t v = 0;
            if (m.is_reg) v = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Read fault shift"; return res; }
            const uint32_t out_v = Group2(cpu, m.reg, v, cnt, 32);
            if (m.is_reg) cpu.regs[m.rm_reg] = out_v;
            else WriteGuestU32(seg_base + m.ea, out_v);
            cpu.eip += 1 + m.insn_len + extra;
        } else if (op == 0xC0 || op == 0xD2 || op == 0xD0) { // group 2 r/m8, imm8/cl/1
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed shift8"; return res; }
            uint8_t cnt = 1;
            uint32_t extra = 0;
            if (op == 0xC0) { read8(cpu.eip + 1 + m.insn_len, cnt); extra = 1; }
            else if (op == 0xD2) { cnt = static_cast<uint8_t>(cpu.regs[1] & 0xFFu); }
            uint8_t v = 0;
            if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
            else if (!ReadGuestBytes(seg_base + m.ea, &v, 1)) { res.steps_executed = step; res.error = "Read fault shift8"; return res; }
            const uint8_t out_v = static_cast<uint8_t>(Group2(cpu, m.reg, v, cnt, 8));
            if (m.is_reg) WriteReg8(cpu, m.rm_reg, out_v);
            else WriteGuestBytes(seg_base + m.ea, &out_v, 1);
            cpu.eip += 1 + m.insn_len + extra;
        } else if (op == 0xF6) { // TEST/NOT/NEG/MUL/IMUL/DIV/IDIV r/m8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0xF6"; return res; }
            uint8_t v = 0;
            if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
            else if (!ReadGuestBytes(m.ea, &v, 1)) { res.steps_executed = step; res.error = "Read fault 0xF6"; return res; }
            uint32_t extra = 0;
            if (m.reg == 0 || m.reg == 1) {
                uint8_t imm8 = 0;
                read8(cpu.eip + 1 + m.insn_len, imm8);
                extra = 1;
                uint8_t r = v & imm8;
                cpu.zf = (r == 0); cpu.pf = EvenParity(r); cpu.sf = (r & 0x80u) != 0; cpu.cf = false; cpu.of = false;
            } else if (m.reg == 2) {
                uint8_t nv = static_cast<uint8_t>(~v);
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, nv); else WriteGuestBytes(m.ea, &nv, 1);
            } else if (m.reg == 3) {
                uint8_t nv = static_cast<uint8_t>(-static_cast<int8_t>(v));
                cpu.cf = (v != 0); cpu.zf = (nv == 0); cpu.pf = EvenParity(nv); cpu.sf = (nv & 0x80u) != 0; cpu.of = (v == 0x80u); cpu.af = (v & 0xFu) != 0;
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, nv); else WriteGuestBytes(m.ea, &nv, 1);
            } else if (m.reg == 4) {
                uint16_t p = static_cast<uint16_t>(cpu.regs[0] & 0xFFu) * static_cast<uint16_t>(v);
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | p;
                cpu.cf = cpu.of = ((p >> 8) != 0);
            } else if (m.reg == 5) {
                int16_t p = static_cast<int16_t>(static_cast<int8_t>(cpu.regs[0] & 0xFFu)) * static_cast<int16_t>(static_cast<int8_t>(v));
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | static_cast<uint16_t>(p);
                cpu.cf = cpu.of = (p != static_cast<int8_t>(p));
            } else if (m.reg == 6 && v != 0) {
                uint16_t ax = static_cast<uint16_t>(cpu.regs[0] & 0xFFFFu);
                uint8_t q = static_cast<uint8_t>(ax / v), r = static_cast<uint8_t>(ax % v);
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | (static_cast<uint16_t>(r) << 8) | q;
            } else if (m.reg == 7 && v != 0) {
                int16_t ax = static_cast<int16_t>(cpu.regs[0] & 0xFFFFu);
                int8_t sv = static_cast<int8_t>(v);
                uint8_t q = static_cast<uint8_t>(static_cast<int8_t>(ax / sv));
                uint8_t r = static_cast<uint8_t>(static_cast<int8_t>(ax % sv));
                cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | (static_cast<uint16_t>(r) << 8) | q;
            } else {
                res.steps_executed = step; res.error = "Unsupported 0xF6 subop"; return res;
            }
            cpu.eip += 1 + m.insn_len + extra;
        } else if (op == 0xF7) { // TEST/NOT/NEG/MUL/DIV r/m32
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0xF7"; return res; }
            uint32_t v = 0;
            if (m.is_reg) v = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(m.ea, v)) { res.steps_executed = step; res.error = "Read fault 0xF7"; return res; }
            uint32_t extra = 0;
            if (m.reg == 0 || m.reg == 1) {
                uint32_t imm32 = 0;
                read32(cpu.eip + 1 + m.insn_len, imm32);
                extra = 4;
                UpdateFlagsLogic32(cpu, v & imm32);
            } else if (m.reg == 2) {
                uint32_t nv = ~v;
                if (m.is_reg) cpu.regs[m.rm_reg] = nv; else WriteGuestU32(m.ea, nv);
            } else if (m.reg == 3) {
                uint32_t nv = static_cast<uint32_t>(-static_cast<int32_t>(v));
                UpdateFlagsSub32(cpu, 0, v, nv);
                if (m.is_reg) cpu.regs[m.rm_reg] = nv; else WriteGuestU32(m.ea, nv);
            } else if (m.reg == 4) {
                uint64_t p = static_cast<uint64_t>(cpu.regs[0]) * static_cast<uint64_t>(v);
                cpu.regs[0] = static_cast<uint32_t>(p & 0xFFFFFFFFu);
                cpu.regs[2] = static_cast<uint32_t>(p >> 32);
                cpu.cf = cpu.of = cpu.regs[2] != 0;
            } else if (m.reg == 5) {
                int64_t p = static_cast<int64_t>(static_cast<int32_t>(cpu.regs[0])) * static_cast<int64_t>(static_cast<int32_t>(v));
                cpu.regs[0] = static_cast<uint32_t>(static_cast<uint64_t>(p) & 0xFFFFFFFFu);
                cpu.regs[2] = static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32);
                cpu.cf = cpu.of = p != static_cast<int32_t>(p);
            } else if (m.reg == 6 && v != 0) {
                uint64_t num = (static_cast<uint64_t>(cpu.regs[2]) << 32) | cpu.regs[0];
                cpu.regs[0] = static_cast<uint32_t>(num / v);
                cpu.regs[2] = static_cast<uint32_t>(num % v);
            } else if (m.reg == 7 && v != 0) {
                int64_t num = (static_cast<int64_t>(static_cast<int32_t>(cpu.regs[2])) << 32) | cpu.regs[0];
                int32_t sv = static_cast<int32_t>(v);
                cpu.regs[0] = static_cast<uint32_t>(static_cast<int32_t>(num / sv));
                cpu.regs[2] = static_cast<uint32_t>(static_cast<int32_t>(num % sv));
            } else {
                res.steps_executed = step; res.error = "Unsupported 0xF7 subop"; return res;
            }
            cpu.eip += 1 + m.insn_len + extra;
        } else if (op == 0x8F) { // POP r/m32 (/0)
            uint32_t v = 0;
            if (!Pop32(cpu, v)) { res.steps_executed = step; res.error = "Stack underflow on 0x8F"; return res; }
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok || m.reg != 0) { res.steps_executed = step; res.error = "ModRM decode failed 0x8F"; return res; }
            if (m.is_reg) cpu.regs[m.rm_reg] = v;
            else WriteGuestU32(seg_base + m.ea, v);
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0x89 || op == 0x8B || op == 0x8D) { // MOV r/m32,r32 | MOV r32,r/m32 | LEA r32,m
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.error = "ModRM decode failed"; return res; }
            if (op == 0x89) {
                if (m.is_reg) cpu.regs[m.rm_reg] = cpu.regs[m.reg];
                else if (!WriteGuestU32(seg_base + m.ea, cpu.regs[m.reg])) {
                    std::ostringstream oss;
                    oss << "Write fault in MOV 0x89 EIP=0x" << std::hex << cpu.eip << " EA=0x" << (seg_base + m.ea) << " imp=";
                    for (const auto& ri : recent_imports.List()) oss << ri << ",";
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
            } else if (op == 0x8B) {
                if (m.is_reg) cpu.regs[m.reg] = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, cpu.regs[m.reg])) {
                    std::ostringstream oss;
                    oss << "Read fault in MOV 0x8B EIP=0x" << std::hex << cpu.eip << " EA=0x" << (seg_base + m.ea)
                        << " eax=0x" << cpu.regs[0] << " ecx=0x" << cpu.regs[1] << " edx=0x" << cpu.regs[2]
                        << " ebx=0x" << cpu.regs[3] << " esp=0x" << cpu.regs[4] << " ebp=0x" << cpu.regs[5]
                        << " esi=0x" << cpu.regs[6] << " edi=0x" << cpu.regs[7] << " imp=";
                    for (const auto& ri : recent_imports.List()) oss << ri << ",";
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
            } else { // 0x8D LEA
                if (m.is_reg) { res.error = "Invalid LEA reg"; return res; }
                cpu.regs[m.reg] = m.ea;
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0xC7) { // MOV r/m32, imm32
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok || m.reg != 0) { res.error = "Unsupported 0xC7"; return res; }
            uint32_t imm32 = 0;
            if (!read32(cpu.eip + 1 + m.insn_len, imm32)) { res.error = "Read fault 0xC7"; return res; }
            if (m.is_reg) cpu.regs[m.rm_reg] = imm32;
            else if (!WriteGuestU32(m.ea, imm32)) { res.error = "Write fault 0xC7"; return res; }
            cpu.eip += 1 + m.insn_len + 4;
        } else if (op == 0xC9) { // LEAVE
            cpu.regs[4] = cpu.regs[5];
            Pop32(cpu, cpu.regs[5]);
            cpu.eip += 1;
        } else if (op == 0xC2) { // RET imm16
            uint16_t imm16 = 0;
            ReadGuestBytes(cpu.eip + 1, &imm16, 2);
            uint32_t ret_va = 0;
            if (!Pop32(cpu, ret_va)) { res.error = "Stack underflow on RET imm16"; return res; }
            cpu.regs[4] += imm16;
            cpu.eip = ret_va;
        } else if (op == 0x80) { // ADD/OR/AND/SUB/XOR/CMP byte [r/m8], imm8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x80"; return res; }
            uint8_t imm = 0, a = 0;
            read8(cpu.eip + 1 + m.insn_len, imm);
            if (m.is_reg) a = ReadReg8(cpu, m.rm_reg);
            else if (!ReadGuestBytes(seg_base + m.ea, &a, 1)) { res.steps_executed = step; res.error = "Read fault 0x80"; return res; }
            const uint8_t out_v = static_cast<uint8_t>(Alu(cpu, m.reg, a, imm, 8));
            const bool wb = m.reg != 7;
            if (wb) {
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, out_v);
                else WriteGuestBytes(seg_base + m.ea, &out_v, 1);
            }
            cpu.eip += 1 + m.insn_len + 1;
        } else if (op == 0x05 || op == 0x0D || op == 0x15 || op == 0x1D || op == 0x25 || op == 0x2D || op == 0x35 || op == 0x3D || op == 0xA9) { // ALU/TEST eax, imm32
            uint32_t imm32 = 0;
            read32(cpu.eip + 1, imm32);
            if (op == 0xA9) UpdateFlagsLogic32(cpu, cpu.regs[0] & imm32);
            else {
                const uint32_t r = Alu(cpu, static_cast<uint32_t>(op >> 3), cpu.regs[0], imm32, 32);
                if (op != 0x3D) cpu.regs[0] = r;
            }
            cpu.eip += 5;
        } else if (op == 0x31 || op == 0x33 || op == 0x29 || op == 0x2B || op == 0x11 || op == 0x13 || op == 0x19 || op == 0x1B || op == 0x01 || op == 0x03 || op == 0x09 || op == 0x0B || op == 0x21 || op == 0x23 || op == 0x39 || op == 0x3B || op == 0x85) {
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed ALU"; return res; }
            uint32_t rm_val = 0;
            if (m.is_reg) rm_val = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(seg_base + m.ea, rm_val)) {
                std::ostringstream oss;
                oss << "Read fault ALU at 0x" << std::hex << cpu.eip << " ea=0x" << (seg_base + m.ea) << " [bt:";
                uint32_t fp = cpu.regs[5];
                for (int f = 0; f < 6 && fp != 0; ++f) {
                    uint32_t next_fp = 0, ret_va = 0;
                    if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
                    oss << (f == 0 ? " 0x" : ", 0x") << ret_va;
                    if (next_fp <= fp) break;
                    fp = next_fp;
                }
                oss << "]";
                res.steps_executed = step;
                res.error = oss.str();
                return res;
            }
            const uint32_t reg_val = cpu.regs[m.reg];
            uint32_t out_val = 0;
            bool write_back = true;
            bool to_reg = (op == 0x33 || op == 0x2B || op == 0x13 || op == 0x1B || op == 0x03 || op == 0x0B || op == 0x23 || op == 0x3B);
            if (op == 0x31 || op == 0x33) { out_val = rm_val ^ reg_val; UpdateFlagsLogic32(cpu, out_val); }
            else if (op == 0x01 || op == 0x03) {
                const uint64_t sum = static_cast<uint64_t>(rm_val) + reg_val;
                out_val = static_cast<uint32_t>(sum);
                cpu.cf = (sum >> 32) != 0;
                cpu.zf = (out_val == 0); cpu.pf = EvenParity(out_val);
                cpu.sf = (out_val & 0x80000000u) != 0;
                cpu.of = (((rm_val ^ out_val) & (reg_val ^ out_val)) >> 31) != 0;
                cpu.af = ((rm_val ^ reg_val ^ out_val) & 0x10u) != 0;
            }
            else if (op == 0x11 || op == 0x13) {
                uint32_t a = to_reg ? reg_val : rm_val, b = to_reg ? rm_val : reg_val;
                uint64_t sum = static_cast<uint64_t>(a) + b + (cpu.cf ? 1ull : 0ull);
                out_val = static_cast<uint32_t>(sum);
                cpu.cf = (sum >> 32) != 0; cpu.zf = (out_val == 0); cpu.pf = EvenParity(out_val); cpu.sf = (out_val & 0x80000000u) != 0;
                cpu.of = (((a ^ out_val) & (b ^ out_val)) >> 31) != 0;
                cpu.af = ((a ^ b ^ out_val) & 0x10u) != 0;
            }
            else if (op == 0x19 || op == 0x1B) {
                uint32_t a = to_reg ? reg_val : rm_val, b = to_reg ? rm_val : reg_val;
                uint64_t borrow = cpu.cf ? 1ull : 0ull;
                out_val = static_cast<uint32_t>(static_cast<uint64_t>(a) - b - borrow);
                cpu.cf = (static_cast<uint64_t>(a) < static_cast<uint64_t>(b) + borrow);
                cpu.zf = (out_val == 0); cpu.pf = EvenParity(out_val); cpu.sf = (out_val & 0x80000000u) != 0;
                cpu.of = (((a ^ b) & (a ^ out_val)) >> 31) != 0;
                cpu.af = ((a ^ b ^ out_val) & 0x10u) != 0;
            }
            else if (op == 0x09 || op == 0x0B) { out_val = rm_val | reg_val; UpdateFlagsLogic32(cpu, out_val); }
            else if (op == 0x21 || op == 0x23) { out_val = rm_val & reg_val; UpdateFlagsLogic32(cpu, out_val); }
            else if (op == 0x29 || op == 0x2B) {
                uint32_t a = to_reg ? reg_val : rm_val, b = to_reg ? rm_val : reg_val;
                out_val = a - b; UpdateFlagsSub32(cpu, a, b, out_val);
            } else if (op == 0x39 || op == 0x3B) {
                uint32_t a = to_reg ? reg_val : rm_val, b = to_reg ? rm_val : reg_val;
                UpdateFlagsSub32(cpu, a, b, a - b); write_back = false;
            } else { // 0x85 TEST
                UpdateFlagsLogic32(cpu, rm_val & reg_val); write_back = false;
            }
            if (write_back) {
                if (to_reg) cpu.regs[m.reg] = out_val;
                else if (m.is_reg) cpu.regs[m.rm_reg] = out_val;
                else WriteGuestU32(seg_base + m.ea, out_val);
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0x83 || op == 0x81) { // ADD/OR/AND/SUB/XOR/CMP r/m32, imm8/imm32
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.error = "ModRM decode failed 0x81/0x83"; return res; }
            uint32_t imm = 0;
            uint32_t imm_sz = (op == 0x83) ? 1u : 4u;
            if (op == 0x83) { uint8_t i8 = 0; read8(cpu.eip + 1 + m.insn_len, i8); imm = static_cast<uint32_t>(static_cast<int8_t>(i8)); }
            else { read32(cpu.eip + 1 + m.insn_len, imm); }
            uint32_t a = 0;
            if (m.is_reg) a = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(seg_base + m.ea, a)) { res.error = "Read fault 0x81/0x83"; return res; }
            const uint32_t out_val = Alu(cpu, m.reg, a, imm, 32);
            if (m.reg != 7) {
                if (m.is_reg) cpu.regs[m.rm_reg] = out_val;
                else WriteGuestU32(seg_base + m.ea, out_val);
            }
            cpu.eip += 1 + m.insn_len + imm_sz;
        } else if (op == 0x0F) { // Two-byte opcodes: Jcc rel32 (0x80..0x8F), MOVZX (0xB6/0xB7)
            uint8_t op2 = 0;
            read8(cpu.eip + 1, op2);
            if (op2 >= 0x80 && op2 <= 0x8F) {
                uint32_t rel32 = 0;
                read32(cpu.eip + 2, rel32);
                if (EvalJcc(op2, cpu)) {
                    cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 6) + static_cast<int32_t>(rel32));
                } else {
                    cpu.eip += 6;
                }
            } else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed MOVZX/MOVSX"; return res; }
                if (op2 == 0xB6 || op2 == 0xBE) {
                    uint8_t v = 0;
                    if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
                    else if (!ReadGuestBytes(m.ea, &v, 1)) { res.steps_executed = step; res.error = "Read fault MOVZX/SX8"; return res; }
                    cpu.regs[m.reg] = (op2 == 0xBE) ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v))) : static_cast<uint32_t>(v);
                } else {
                    uint16_t v = 0;
                    if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg] & 0xFFFFu);
                    else if (!ReadGuestBytes(m.ea, &v, 2)) { res.steps_executed = step; res.error = "Read fault MOVZX/SX16"; return res; }
                    cpu.regs[m.reg] = (op2 == 0xBF) ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v))) : static_cast<uint32_t>(v);
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xBA || op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB) { // BT/BTS/BTR/BTC
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed BT"; return res; }
                uint32_t bit = 0;
                uint32_t extra = 0;
                uint32_t mode = m.reg;
                uint32_t bt_ea = seg_base + m.ea;
                if (op2 == 0xBA) {
                    uint8_t b = 0; read8(cpu.eip + 2 + m.insn_len, b);
                    bit = b & 31u; extra = 1;
                } else {
                    const uint32_t off = cpu.regs[m.reg];
                    bit = off & 31u;
                    // Memory form with a register bit offset addresses a bit string: the
                    // signed offset selects the dword (EA + 4*(off>>5)). MSVC strspn/strcspn
                    // build a 256-bit char map with BTS/BT, so 'i' (0x69) aliased '\t' without this.
                    if (!m.is_reg) bt_ea += static_cast<uint32_t>((static_cast<int32_t>(off) >> 5) * 4);
                    mode = (op2 == 0xA3) ? 4u : (op2 == 0xAB ? 5u : (op2 == 0xB3 ? 6u : 7u));
                }
                uint32_t v = 0;
                if (m.is_reg) v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(bt_ea, v)) { res.steps_executed = step; res.error = "Read fault BT"; return res; }
                cpu.cf = ((v >> bit) & 1u) != 0;
                if (mode == 5) v |= (1u << bit);
                else if (mode == 6) v &= ~(1u << bit);
                else if (mode == 7) v ^= (1u << bit);
                if (mode >= 5) {
                    if (m.is_reg) cpu.regs[m.rm_reg] = v; else WriteGuestU32(bt_ea, v);
                }
                cpu.eip += 2 + m.insn_len + extra;
            } else if (op2 == 0xAF) { // IMUL r32, r/m32
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed IMUL2"; return res; }
                uint32_t v = 0;
                if (m.is_reg) v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Read fault IMUL2"; return res; }
                int64_t prod = static_cast<int64_t>(static_cast<int32_t>(cpu.regs[m.reg])) * static_cast<int64_t>(static_cast<int32_t>(v));
                cpu.regs[m.reg] = static_cast<uint32_t>(prod & 0xFFFFFFFFll);
                cpu.cf = cpu.of = prod != static_cast<int32_t>(prod);
                cpu.eip += 2 + m.insn_len;
            } else if (op2 >= 0xC8 && op2 <= 0xCF) { // BSWAP r32
                uint32_t& r = cpu.regs[op2 - 0xC8];
                r = ((r & 0x000000FFu) << 24) | ((r & 0x0000FF00u) << 8) | ((r & 0x00FF0000u) >> 8) | ((r & 0xFF000000u) >> 24);
                cpu.eip += 2;
            } else if (op2 == 0xBC || op2 == 0xBD) { // BSF / BSR r32, r/m32
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed BSF/BSR"; return res; }
                uint32_t v = 0;
                if (m.is_reg) v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Read fault BSF/BSR"; return res; }
                cpu.zf = (v == 0); cpu.pf = EvenParity(v);
                if (v != 0) {
                    cpu.regs[m.reg] = (op2 == 0xBC) ? static_cast<uint32_t>(__builtin_ctz(v)) : static_cast<uint32_t>(31 - __builtin_clz(v));
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xC1 || op2 == 0xB1) { // XADD / CMPXCHG r/m32, r32
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed XADD/CMPXCHG"; return res; }
                uint32_t rm_v = 0;
                if (m.is_reg) rm_v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, rm_v)) { res.steps_executed = step; res.error = "Read fault XADD/CMPXCHG"; return res; }
                if (op2 == 0xC1) {
                    const uint32_t sum = Alu(cpu, 0, rm_v, cpu.regs[m.reg], 32);
                    cpu.regs[m.reg] = rm_v;
                    if (m.is_reg) cpu.regs[m.rm_reg] = sum; else WriteGuestU32(seg_base + m.ea, sum);
                } else {
                    UpdateFlagsSub32(cpu, cpu.regs[0], rm_v, cpu.regs[0] - rm_v);
                    if (cpu.regs[0] == rm_v) {
                        if (m.is_reg) cpu.regs[m.rm_reg] = cpu.regs[m.reg]; else WriteGuestU32(seg_base + m.ea, cpu.regs[m.reg]);
                    } else {
                        cpu.regs[0] = rm_v;
                    }
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) { // SHLD / SHRD r/m32, r32, imm8/CL
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed SHLD/SHRD"; return res; }
                uint8_t cnt = 0;
                uint32_t extra = 0;
                if (op2 == 0xA4 || op2 == 0xAC) { read8(cpu.eip + 2 + m.insn_len, cnt); extra = 1; }
                else { cnt = static_cast<uint8_t>(cpu.regs[1] & 0x1Fu); }
                cnt &= 0x1Fu;
                uint32_t dst_v = 0;
                if (m.is_reg) dst_v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(seg_base + m.ea, dst_v)) { res.steps_executed = step; res.error = "Read fault SHLD/SHRD"; return res; }
                if (cnt > 0) {
                    const uint32_t src_v = cpu.regs[m.reg];
                    bool new_cf = false;
                    uint32_t out_v = dst_v;
                    if (op2 == 0xA4 || op2 == 0xA5) { // SHLD
                        new_cf = ((dst_v >> (32 - cnt)) & 1u) != 0;
                        out_v = (dst_v << cnt) | (src_v >> (32 - cnt));
                    } else { // SHRD
                        new_cf = ((dst_v >> (cnt - 1)) & 1u) != 0;
                        out_v = (dst_v >> cnt) | (src_v << (32 - cnt));
                    }
                    UpdateFlagsLogic32(cpu, out_v);
                    cpu.cf = new_cf;
                    cpu.of = ((out_v ^ dst_v) & 0x80000000u) != 0; // sign change (defined for a count of 1)
                    if (m.is_reg) cpu.regs[m.rm_reg] = out_v;
                    else WriteGuestU32(seg_base + m.ea, out_v);
                }
                cpu.eip += 2 + m.insn_len + extra;
            } else if (op2 == 0xA2) { // CPUID
                const uint32_t leaf = cpu.regs[0];
                if (leaf == 0) {
                    cpu.regs[0] = 1; // max basic leaf
                    cpu.regs[3] = 0x756e6547u; // "Genu" (ebx)
                    cpu.regs[2] = 0x49656e69u; // "ineI" (edx)
                    cpu.regs[1] = 0x6c65746eu; // "ntel" (ecx)
                } else if (leaf == 1) {
                    cpu.regs[0] = 0x000006F2u;
                    cpu.regs[3] = 0x00010800u;
                    cpu.regs[1] = 0x00000001u; // SSE3
                    cpu.regs[2] = 0x07808001u; // FPU + CMOV + MMX + SSE + SSE2
                    static const bool no_sse = std::getenv("MACKY_CPUID_NO_SSE") != nullptr; // diagnostics: force x87/MMX paths
                    if (no_sse) { cpu.regs[1] = 0; cpu.regs[2] &= ~0x06000000u; }
                    static const bool no_simd = std::getenv("MACKY_CPUID_NO_SIMD") != nullptr; // also hide MMX
                    if (no_simd) { cpu.regs[1] = 0; cpu.regs[2] &= ~0x06800000u; }
                } else {
                    cpu.regs[0] = 0; cpu.regs[1] = 0; cpu.regs[2] = 0; cpu.regs[3] = 0;
                }
                cpu.eip += 2;
            } else if (op2 == 0x31) { // RDTSC
                static uint64_t tsc = 1000000000ull;
                tsc += 100ull;
                cpu.regs[0] = static_cast<uint32_t>(tsc & 0xFFFFFFFFu);
                cpu.regs[2] = static_cast<uint32_t>(tsc >> 32);
                cpu.eip += 2;
            } else if (op2 >= 0x40 && op2 <= 0x4F) { // CMOVcc
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed CMOVcc"; return res; }
                uint32_t v = 0;
                if (m.is_reg) v = cpu.regs[m.rm_reg];
                else if (!ReadGuestU32(m.ea, v)) { res.steps_executed = step; res.error = "Read fault CMOVcc"; return res; }
                if (EvalJcc(op2, cpu)) cpu.regs[m.reg] = v;
                cpu.eip += 2 + m.insn_len;
            } else if (op2 >= 0x90 && op2 <= 0x9F) { // SETcc
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed SETcc"; return res; }
                uint8_t b = EvalJcc(op2, cpu) ? 1u : 0u;
                if (m.is_reg) WriteReg8(cpu, m.rm_reg, b);
                else WriteGuestBytes(m.ea, &b, 1);
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x54 || op2 == 0x55 || op2 == 0x56 || op2 == 0x57 || op2 == 0x28 || op2 == 0x29 ||
                       op2 == 0x10 || op2 == 0x11 || op2 == 0x12 || op2 == 0x13 || op2 == 0x14 || op2 == 0x15 ||
                       op2 == 0x16 || op2 == 0x17 || op2 == 0x2E || op2 == 0x2F || op2 == 0x51 ||
                       op2 == 0x58 || op2 == 0x59 || op2 == 0x5A || op2 == 0x5C || op2 == 0x5D ||
                       op2 == 0x5E || op2 == 0x5F) {
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed SSE"; return res; }
                if (op2 >= 0x54 && op2 <= 0x57) { // andps / andnps / orps / xorps
                    uint8_t src[16]{};
                    if (m.is_reg) std::memcpy(src, cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, src, 16);
                    for (int i = 0; i < 16; ++i) {
                        if (op2 == 0x54) cpu.xmm[m.reg][i] &= src[i];
                        else if (op2 == 0x55) cpu.xmm[m.reg][i] = static_cast<uint8_t>(~cpu.xmm[m.reg][i] & src[i]);
                        else if (op2 == 0x56) cpu.xmm[m.reg][i] |= src[i];
                        else cpu.xmm[m.reg][i] ^= src[i];
                    }
                } else if (op2 == 0x12) { // movhlps / movlps load
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg] + 8, 8);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 8);
                } else if (op2 == 0x13) { // movlps store
                    if (!m.is_reg) WriteGuestBytes(m.ea, cpu.xmm[m.reg], 8);
                } else if (op2 == 0x16) { // movlhps / movhps load
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg] + 8, cpu.xmm[m.rm_reg], 8);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg] + 8, 8);
                } else if (op2 == 0x17) { // movhps store
                    if (!m.is_reg) WriteGuestBytes(m.ea, cpu.xmm[m.reg] + 8, 8);
                } else if (op2 == 0x14 || op2 == 0x15) { // unpcklps / unpckhps
                    uint32_t a[4]{}, b[4]{}, dst[4]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    int off = (op2 == 0x15) ? 2 : 0;
                    dst[0] = a[off]; dst[1] = b[off]; dst[2] = a[off + 1]; dst[3] = b[off + 1];
                    std::memcpy(cpu.xmm[m.reg], dst, 16);
                } else if (op2 == 0x5A) { // cvtps2pd xmm, xmm/m64
                    float f[2]{};
                    if (m.is_reg) std::memcpy(f, cpu.xmm[m.rm_reg], 8); else ReadGuestBytes(m.ea, f, 8);
                    double d[2] = {static_cast<double>(f[0]), static_cast<double>(f[1])};
                    std::memcpy(cpu.xmm[m.reg], d, 16);
                } else if (op2 == 0x2E || op2 == 0x2F) { // ucomiss / comiss
                    float a = 0.0f, b = 0.0f;
                    std::memcpy(&a, cpu.xmm[m.reg], 4);
                    if (m.is_reg) std::memcpy(&b, cpu.xmm[m.rm_reg], 4); else ReadGuestBytes(m.ea, &b, 4);
                    if (std::isnan(a) || std::isnan(b)) { cpu.zf = true; cpu.cf = true; cpu.pf = true; }
                    else if (a < b) { cpu.zf = false; cpu.cf = true; cpu.pf = false; }
                    else if (a > b) { cpu.zf = false; cpu.cf = false; cpu.pf = false; }
                    else { cpu.zf = true; cpu.cf = false; cpu.pf = false; }
                    cpu.of = false;
                } else if (op2 == 0x51 || op2 == 0x58 || op2 == 0x59 || op2 == 0x5C || op2 == 0x5D || op2 == 0x5E || op2 == 0x5F) {
                    float a[4]{}, b[4]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                    for (int i = 0; i < 4; ++i) {
                        a[i] = SseArith<float>(op2, a[i], b[i]);
                    }
                    std::memcpy(cpu.xmm[m.reg], a, 16);
                } else if (op2 == 0x28 || op2 == 0x10) { // movaps / movups load
                    if (m.is_reg) std::memcpy(cpu.xmm[m.reg], cpu.xmm[m.rm_reg], 16);
                    else ReadGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                } else { // movaps / movups store
                    if (m.is_reg) std::memcpy(cpu.xmm[m.rm_reg], cpu.xmm[m.reg], 16);
                    else WriteGuestBytes(m.ea, cpu.xmm[m.reg], 16);
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x50 || op2 == 0x52 || op2 == 0x53 || op2 == 0x5B || op2 == 0xC2 ||
                       op2 == 0x2B || op2 == 0xC3) { // movmskps / rsqrtps / rcpps / cvtdq2ps / cmpps / movntps / movnti
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed SSE 0x0F"; return res; }
                uint32_t extra = 0;
                if (op2 == 0x50) { // movmskps r32, xmm
                    uint32_t mask = 0;
                    for (int i = 0; i < 4; ++i) mask |= ((cpu.xmm[m.rm_reg][i * 4 + 3] >> 7) & 1u) << i;
                    cpu.regs[m.reg] = mask;
                } else if (op2 == 0x2B) { // movntps m128, xmm
                    if (!m.is_reg) WriteGuestBytes(seg_base + m.ea, cpu.xmm[m.reg], 16);
                } else if (op2 == 0xC3) { // movnti m32, r32
                    if (!m.is_reg) WriteGuestU32(seg_base + m.ea, cpu.regs[m.reg]);
                } else {
                    float a[4]{}, b[4]{};
                    std::memcpy(a, cpu.xmm[m.reg], 16);
                    if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(seg_base + m.ea, b, 16);
                    if (op2 == 0x52 || op2 == 0x53) {
                        for (int i = 0; i < 4; ++i) a[i] = (op2 == 0x52) ? SseRsqrt(b[i]) : SseRcp(b[i]);
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    } else if (op2 == 0x5B) { // cvtdq2ps
                        int32_t iv[4]{}; std::memcpy(iv, b, 16);
                        for (int i = 0; i < 4; ++i) a[i] = static_cast<float>(iv[i]);
                        std::memcpy(cpu.xmm[m.reg], a, 16);
                    } else { // cmpps imm8
                        uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                        uint32_t r[4];
                        for (int i = 0; i < 4; ++i) r[i] = macky_lifted::fcmp_pred<float>(a[i], b[i], imm) ? 0xFFFFFFFFu : 0u;
                        std::memcpy(cpu.xmm[m.reg], r, 16);
                        extra = 1;
                    }
                }
                cpu.eip += 2 + m.insn_len + extra;
            } else if (op2 == 0x2A) { // CVTPI2PS xmm, mm/m64: two int32 -> two floats (upper half kept)
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0x2A"; return res; }
                int32_t iv[2]{};
                if (m.is_reg) std::memcpy(iv, &cpu.mm[m.rm_reg], 8);
                else if (!ReadGuestBytes(seg_base + m.ea, iv, 8)) { res.steps_executed = step; res.error = "Read fault CVTPI2PS"; return res; }
                const float f[2] = {static_cast<float>(iv[0]), static_cast<float>(iv[1])};
                std::memcpy(cpu.xmm[m.reg], f, 8);
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x2C || op2 == 0x2D) { // CVTTPS2PI / CVTPS2PI mm, xmm/m64
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0x2C/2D"; return res; }
                float f[2]{};
                if (m.is_reg) std::memcpy(f, cpu.xmm[m.rm_reg], 8);
                else if (!ReadGuestBytes(seg_base + m.ea, f, 8)) { res.steps_executed = step; res.error = "Read fault CVTPS2PI"; return res; }
                int32_t iv[2];
                for (int i = 0; i < 2; ++i) {
                    const double v = (op2 == 0x2C) ? std::trunc(f[i]) : std::nearbyint(f[i]);
                    iv[i] = (v >= -2147483648.0 && v < 2147483648.0) ? static_cast<int32_t>(v) : INT32_MIN; // integer indefinite
                }
                std::memcpy(&cpu.mm[m.reg], iv, 8);
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x6E || op2 == 0x7E) { // MOVD mm, r/m32 | MOVD r/m32, mm
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed MOVD mm"; return res; }
                if (op2 == 0x6E) {
                    uint32_t v = 0;
                    if (m.is_reg) v = cpu.regs[m.rm_reg];
                    else if (!ReadGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Read fault MOVD mm"; return res; }
                    cpu.mm[m.reg] = v;
                } else {
                    const uint32_t v = static_cast<uint32_t>(cpu.mm[m.reg]);
                    if (m.is_reg) cpu.regs[m.rm_reg] = v;
                    else if (!WriteGuestU32(seg_base + m.ea, v)) { res.steps_executed = step; res.error = "Write fault MOVD mm"; return res; }
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x6F || op2 == 0x7F) { // MOVQ mm, mm/m64 | MOVQ mm/m64, mm
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed MOVQ mm"; return res; }
                if (op2 == 0x6F) {
                    if (m.is_reg) cpu.mm[m.reg] = cpu.mm[m.rm_reg];
                    else if (!ReadGuestBytes(seg_base + m.ea, &cpu.mm[m.reg], 8)) { res.steps_executed = step; res.error = "Read fault MOVQ mm"; return res; }
                } else {
                    if (m.is_reg) cpu.mm[m.rm_reg] = cpu.mm[m.reg];
                    else if (!WriteGuestBytes(seg_base + m.ea, &cpu.mm[m.reg], 8)) { res.steps_executed = step; res.error = "Write fault MOVQ mm"; return res; }
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xC6) { // SHUFPS xmm1, xmm2/m128, imm8
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0xC6"; return res; }
                float a[4]{}, b[4]{}, dst[4]{};
                std::memcpy(a, cpu.xmm[m.reg], 16);
                if (m.is_reg) std::memcpy(b, cpu.xmm[m.rm_reg], 16); else ReadGuestBytes(m.ea, b, 16);
                uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                dst[0] = a[imm & 3];
                dst[1] = a[(imm >> 2) & 3];
                dst[2] = b[(imm >> 4) & 3];
                dst[3] = b[(imm >> 6) & 3];
                std::memcpy(cpu.xmm[m.reg], dst, 16);
                cpu.eip += 2 + m.insn_len + 1;
            } else if (op2 == 0xC7) { // CMPXCHG8B m64 (/1)
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0xC7"; return res; }
                uint32_t lo = 0, hi = 0;
                ReadGuestU32(seg_base + m.ea, lo);
                ReadGuestU32(seg_base + m.ea + 4, hi);
                if (lo == cpu.regs[0] && hi == cpu.regs[2]) {
                    cpu.zf = true;
                    WriteGuestU32(seg_base + m.ea, cpu.regs[3]);     // ebx
                    WriteGuestU32(seg_base + m.ea + 4, cpu.regs[1]); // ecx
                } else {
                    cpu.zf = false;
                    cpu.regs[0] = lo;
                    cpu.regs[2] = hi;
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x18 || op2 == 0x1F || op2 == 0x0D) { // PREFETCH / Multi-byte NOP / 0F 0D PREFETCH(W) hint
                // 0F 0D: a cache hint with no architectural effect (Sims2EP9 0x6c5b7d, 0x6d4ef0, 0x6d5459).
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0x1F"; return res; }
                cpu.eip += 2 + m.insn_len;
            } else if (mmx::IsBinary(op2)) {
                // MMX packed integer op: mm, mm/m64
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed MMX"; return res; }
                uint64_t src = 0;
                if (m.is_reg) src = cpu.mm[m.rm_reg];
                else if (!ReadGuestBytes(seg_base + m.ea, &src, 8)) { res.steps_executed = step; res.error = "Read fault MMX"; return res; }
                uint64_t out = 0;
                if (!mmx::Binary(op2, cpu.mm[m.reg], src, out)) {
                    std::ostringstream oss; oss << "Unsupported MMX 0x0F 0x" << std::hex << int(op2) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
                cpu.mm[m.reg] = out;
                cpu.eip += 2 + m.insn_len;
            } else if (op2 >= 0x71 && op2 <= 0x73) { // PSxx mm, imm8 (/2 srl, /4 sra, /6 sll; 0x73 only /2 /6)
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || !m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed MMX shift imm"; return res; }
                uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                uint64_t& r = cpu.mm[m.rm_reg];
                const uint8_t sub = static_cast<uint8_t>(m.reg);
                const bool ok = mmx::ShiftImm(op2, sub, r, imm);
                if (!ok) { res.steps_executed = step; res.error = "Unsupported MMX shift /" + std::to_string(sub); return res; }
                cpu.eip += 2 + m.insn_len + 1;
            } else if (op2 == 0x70) { // PSHUFW mm, mm/m64, imm8
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed PSHUFW"; return res; }
                uint64_t src = 0;
                if (m.is_reg) src = cpu.mm[m.rm_reg];
                else if (!ReadGuestBytes(seg_base + m.ea, &src, 8)) { res.steps_executed = step; res.error = "Read fault PSHUFW"; return res; }
                uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                cpu.mm[m.reg] = mmx::Pshufw(src, imm);
                cpu.eip += 2 + m.insn_len + 1;
            } else if (op2 == 0xC4) { // PINSRW mm, r32/m16, imm8
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed PINSRW mm"; return res; }
                uint16_t v = 0;
                if (m.is_reg) v = static_cast<uint16_t>(cpu.regs[m.rm_reg]);
                else if (!ReadGuestBytes(seg_base + m.ea, &v, 2)) { res.steps_executed = step; res.error = "Read fault PINSRW mm"; return res; }
                uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                const unsigned sh = (imm & 3u) * 16u;
                cpu.mm[m.reg] = (cpu.mm[m.reg] & ~(0xFFFFull << sh)) | (uint64_t(v) << sh);
                cpu.eip += 2 + m.insn_len + 1;
            } else if (op2 == 0xC5) { // PEXTRW r32, mm, imm8
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || !m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed PEXTRW mm"; return res; }
                uint8_t imm = 0; read8(cpu.eip + 2 + m.insn_len, imm);
                cpu.regs[m.reg] = static_cast<uint32_t>((cpu.mm[m.rm_reg] >> ((imm & 3u) * 16u)) & 0xFFFFu);
                cpu.eip += 2 + m.insn_len + 1;
            } else if (op2 == 0xD7) { // PMOVMSKB r32, mm
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || !m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed PMOVMSKB mm"; return res; }
                uint32_t mask = 0;
                for (int i = 0; i < 8; ++i) if ((cpu.mm[m.rm_reg] >> (8 * i + 7)) & 1u) mask |= 1u << i;
                cpu.regs[m.reg] = mask;
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xE7) { // MOVNTQ m64, mm
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed MOVNTQ"; return res; }
                if (!WriteGuestBytes(seg_base + m.ea, &cpu.mm[m.reg], 8)) { res.steps_executed = step; res.error = "Write fault MOVNTQ"; return res; }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0xF7) { // MASKMOVQ mm1, mm2: bytes of mm1 where mm2's top bit is set, to ds:[edi]
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok || !m.is_reg) { res.steps_executed = step; res.error = "ModRM decode failed MASKMOVQ"; return res; }
                for (int i = 0; i < 8; ++i) {
                    if ((cpu.mm[m.rm_reg] >> (8 * i + 7)) & 1u) {
                        const uint8_t b = static_cast<uint8_t>(cpu.mm[m.reg] >> (8 * i));
                        WriteGuestBytes(seg_base + cpu.regs[7] + i, &b, 1);
                    }
                }
                cpu.eip += 2 + m.insn_len;
            } else if (op2 == 0x77) { // EMMS
                cpu.eip += 2;
            } else if (op2 == 0xAE) { // LDMXCSR / STMXCSR / fences
                auto m = DecodeModRm(cpu.eip + 2, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
                if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0x0F 0xAE"; return res; }
                if (!m.is_reg && m.reg == 3) { // STMXCSR m32
                    WriteGuestU32(seg_base + m.ea, 0x1F80u);
                }
                cpu.eip += 2 + m.insn_len;
            } else {
                std::ostringstream oss;
                oss << "Unsupported 0x0F 0x" << std::hex << static_cast<int>(op2) << " at 0x" << cpu.eip;
                res.steps_executed = step;
                res.error = oss.str();
                return res;
            }
        } else if (op == 0xD7) { // XLAT / XLATB: AL = [seg:EBX + AL]
            uint8_t val = 0;
            if (!read8(seg_base + cpu.regs[3] + (cpu.regs[0] & 0xFFu), val)) { res.steps_executed = step; res.error = "Read fault in XLAT"; return res; }
            cpu.regs[0] = (cpu.regs[0] & ~0xFFu) | val;
            cpu.eip += 1;
        } else if (op >= 0xD8 && op <= 0xDF) { // x87 FPU
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed x87"; return res; }
            auto st = [&](int idx) -> double& { return cpu.st[(cpu.top + idx) & 7]; };
            auto fpu_push = [&](double v) {
                cpu.top = (cpu.top - 1) & 7;
                cpu.st[cpu.top] = v;
                cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.top & 7) << 11));
            };
            auto fpu_pop = [&]() {
                cpu.top = (cpu.top + 1) & 7;
                cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.top & 7) << 11));
            };
            // Rounding by the control word's RC field (FIST/FISTP/FRNDINT): 0 nearest-even,
            // 1 down, 2 up, 3 toward zero. MSVC's x87 (int)f sets RC=3 with FLDCW around FISTP.
            auto fpu_round = [&](double v) -> double {
                switch ((cpu.fpu_cw >> 10) & 3u) {
                    case 1: return std::floor(v);
                    case 2: return std::ceil(v);
                    case 3: return std::trunc(v);
                    default: return std::nearbyint(v);
                }
            };
            // Integer store with the x87 "integer indefinite" for NaN or out-of-range values.
            auto fpu_to_int = [&](double v, int bits) -> int64_t {
                const double r = fpu_round(v);
                const double lim = std::ldexp(1.0, bits - 1);
                if (std::isnan(r) || r >= lim || r < -lim) return bits == 64 ? INT64_MIN : -(int64_t{1} << (bits - 1));
                return static_cast<int64_t>(r);
            };
            auto fpu_trunc_int = [&](double v, int bits) -> int64_t { // FISTTP: always toward zero
                const double r = std::trunc(v);
                const double lim = std::ldexp(1.0, bits - 1);
                if (std::isnan(r) || r >= lim || r < -lim) return bits == 64 ? INT64_MIN : -(int64_t{1} << (bits - 1));
                return static_cast<int64_t>(r);
            };
            auto fpu_cmp = [&](double a, double b, bool eflags) {
                if (std::isnan(a) || std::isnan(b)) {
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x4500u) | 0x4500u);
                    if (eflags) { cpu.zf = true; cpu.cf = true; cpu.pf = true; }
                } else if (a < b) {
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x4500u) | 0x0100u);
                    if (eflags) { cpu.zf = false; cpu.cf = true; cpu.pf = false; }
                } else if (a > b) {
                    cpu.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x4500u);
                    if (eflags) { cpu.zf = false; cpu.cf = false; cpu.pf = false; }
                } else {
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x4500u) | 0x4000u);
                    if (eflags) { cpu.zf = true; cpu.cf = false; cpu.pf = false; }
                }
            };
            auto read_f32 = [&](uint32_t ea) { float f = 0.0f; ReadGuestBytes(ea, &f, 4); return static_cast<double>(f); };
            auto read_f64 = [&](uint32_t ea) { double d = 0.0; ReadGuestBytes(ea, &d, 8); return d; };
            auto read_f80 = [&](uint32_t ea) -> double {
                uint8_t b[10]{};
                ReadGuestBytes(ea, b, 10);
                uint64_t mant = 0;
                std::memcpy(&mant, b, 8);
                uint16_t se = static_cast<uint16_t>(b[8]) | (static_cast<uint16_t>(b[9]) << 8);
                int sign = (se & 0x8000u) ? -1 : 1;
                int exp = se & 0x7FFFu;
                if (exp == 0 && mant == 0) return sign < 0 ? -0.0 : 0.0;
                if (exp == 0x7FFFu) {
                    // Integer bit set and fraction 0 is +/-infinity; anything else is a NaN.
                    if ((mant & 0x7FFFFFFFFFFFFFFFull) == 0) return sign * std::numeric_limits<double>::infinity();
                    return std::numeric_limits<double>::quiet_NaN();
                }
                double val = std::ldexp(static_cast<double>(mant), (exp == 0 ? 1 : exp) - 16383 - 63);
                return sign * val;
            };
            auto write_f80 = [&](uint32_t ea, double d) {
                uint8_t b[10]{};
                if (std::isnan(d) || std::isinf(d)) {
                    // Infinity: integer bit only. NaN: the x87 "real indefinite" QNaN pattern.
                    const uint64_t mant = std::isinf(d) ? 0x8000000000000000ull : 0xC000000000000000ull;
                    const uint16_t se = static_cast<uint16_t>((std::signbit(d) ? 0x8000u : 0u) | 0x7FFFu);
                    std::memcpy(b, &mant, 8);
                    b[8] = static_cast<uint8_t>(se & 0xFFu);
                    b[9] = static_cast<uint8_t>(se >> 8);
                } else if (d == 0.0) {
                    if (std::signbit(d)) b[9] = 0x80u; // -0.0 keeps its sign
                } else {
                    bool neg = std::signbit(d);
                    double ad = std::fabs(d);
                    int exp = 0;
                    double frac = std::frexp(ad, &exp);
                    uint64_t mant = static_cast<uint64_t>(frac * (1ULL << 63) * 2.0);
                    uint16_t se = static_cast<uint16_t>((neg ? 0x8000u : 0u) | static_cast<uint16_t>(exp + 16382));
                    std::memcpy(b, &mant, 8);
                    b[8] = static_cast<uint8_t>(se & 0xFFu);
                    b[9] = static_cast<uint8_t>(se >> 8);
                }
                WriteGuestBytes(ea, b, 10);
            };
            // 32-bit protected-mode FPU environment (FNSTENV/FLDENV, first 28 bytes of FNSAVE):
            // +0 FCW, +4 FSW, +8 FTW, +12 FIP, +16 FCS|opcode, +20 FDP, +24 FDS (each in a dword).
            // Sims2EP9's CRT writes C0/C1/C3 this way (0xe6dab3: FNSTENV, AND [esp+4],0xBCFF,
            // OR [esp+4],eax, FLDENV) and saves the whole FPU around a helper call (0xe5ebcd:
            // FNSAVE [ecx+8] ... FRSTOR [ecx+8]).
            // The interpreter does not track empty slots, the last instruction or the last operand:
            // FTW is derived from each register's value (00 valid, 01 zero, 10 special) and
            // FIP/FCS/FDP/FDS are stored as 0; FLDENV/FRSTOR ignore them on the way back.
            auto store_env = [&](uint32_t ea) {
                uint32_t env[7]{};
                env[0] = 0xFFFF0000u | cpu.fpu_cw;
                cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.top & 7) << 11));
                env[1] = 0xFFFF0000u | cpu.fpu_sw;
                uint32_t tw = 0;
                for (int phys = 0; phys < 8; ++phys) {
                    const double v = cpu.st[phys];
                    const uint32_t tag = (std::isnan(v) || std::isinf(v) || std::fpclassify(v) == FP_SUBNORMAL) ? 2u : (v == 0.0 ? 1u : 0u);
                    tw |= tag << (phys * 2);
                }
                env[2] = 0xFFFF0000u | tw;
                WriteGuestBytes(ea, env, sizeof(env));
            };
            auto load_env = [&](uint32_t ea) {
                uint32_t env[7]{};
                ReadGuestBytes(ea, env, sizeof(env));
                cpu.fpu_cw = static_cast<uint16_t>(env[0]);
                cpu.fpu_sw = static_cast<uint16_t>(env[1]);
                cpu.top = (cpu.fpu_sw >> 11) & 7;
            };
            const uint8_t modrm_byte = [&]() { uint8_t x = 0; read8(cpu.eip + 1, x); return x; }();
            const int rm_i = modrm_byte & 7;

            if (op == 0xD8) {
                double rhs = m.is_reg ? st(rm_i) : read_f32(seg_base + m.ea);
                switch (m.reg) {
                    case 0: st(0) += rhs; break;
                    case 1: st(0) *= rhs; break;
                    case 2: fpu_cmp(st(0), rhs, false); break;
                    case 3: fpu_cmp(st(0), rhs, false); fpu_pop(); break;
                    case 4: st(0) -= rhs; break;
                    case 5: st(0) = rhs - st(0); break;
                    case 6: st(0) /= rhs; break;
                    case 7: st(0) = rhs / st(0); break;
                }
            } else if (op == 0xD9) {
                if (!m.is_reg) {
                    switch (m.reg) {
                        case 0: fpu_push(read_f32(seg_base + m.ea)); break;
                        case 2: { float f = static_cast<float>(st(0)); WriteGuestBytes(seg_base + m.ea, &f, 4); break; }
                        case 3: { float f = static_cast<float>(st(0)); WriteGuestBytes(seg_base + m.ea, &f, 4); fpu_pop(); break; }
                        case 4: load_env(seg_base + m.ea); break;                         // FLDENV m28
                        case 5: ReadGuestBytes(seg_base + m.ea, &cpu.fpu_cw, 2); break;
                        case 6: store_env(seg_base + m.ea); cpu.fpu_cw |= 0x003Fu; break; // FNSTENV m28: then masks all exceptions
                        case 7: WriteGuestBytes(seg_base + m.ea, &cpu.fpu_cw, 2); break;
                        default: { std::ostringstream oss; oss << "Unsupported x87 0xD9 mem /" << m.reg << " at 0x" << std::hex << cpu.eip; res.steps_executed = step; res.error = oss.str(); return res; }
                    }
                } else if (modrm_byte >= 0xC0 && modrm_byte <= 0xC7) {
                    fpu_push(st(rm_i));
                } else if (modrm_byte >= 0xC8 && modrm_byte <= 0xCF) {
                    std::swap(st(0), st(rm_i));
                } else if (modrm_byte == 0xD0) {
                    // fnop
                } else if (modrm_byte == 0xE0) { st(0) = -st(0);
                } else if (modrm_byte == 0xE1) { st(0) = std::fabs(st(0));
                } else if (modrm_byte == 0xE4) { fpu_cmp(st(0), 0.0, false);
                } else if (modrm_byte == 0xE5) { // FXAM
                    const double v = st(0);
                    uint16_t cc = 0x0400u; // normal: C3=0 C2=1 C0=0
                    if (std::isnan(v)) cc = 0x0100u;
                    else if (std::isinf(v)) cc = 0x0500u;
                    else if (v == 0.0) cc = 0x4000u;
                    else if (std::fpclassify(v) == FP_SUBNORMAL) cc = 0x4400u;
                    if (std::signbit(v)) cc |= 0x0200u; // C1 = sign
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x4700u) | cc);
                } else if (modrm_byte == 0xE8) { fpu_push(1.0);
                } else if (modrm_byte == 0xE9) { fpu_push(std::log2(10.0));
                } else if (modrm_byte == 0xEA) { fpu_push(std::log2(std::exp(1.0)));
                } else if (modrm_byte == 0xEB) { fpu_push(3.14159265358979323846);
                } else if (modrm_byte == 0xEC) { fpu_push(std::log10(2.0));
                } else if (modrm_byte == 0xED) { fpu_push(std::log(2.0));
                } else if (modrm_byte == 0xEE) { fpu_push(0.0);
                } else if (modrm_byte == 0xF0) { st(0) = std::exp2(st(0)) - 1.0;
                } else if (modrm_byte == 0xF1) { double r = st(1) * std::log2(st(0)); fpu_pop(); st(0) = r;
                } else if (modrm_byte == 0xF2) { st(0) = std::tan(st(0)); fpu_push(1.0); cpu.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x0400u);
                } else if (modrm_byte == 0xF3) { double r = std::atan2(st(1), st(0)); fpu_pop(); st(0) = r;
                } else if (modrm_byte == 0xF4) { // FXTRACT
                    const double v = st(0);
                    if (v == 0.0) {
                        st(0) = -std::numeric_limits<double>::infinity();
                        fpu_push(v);
                    } else if (std::isinf(v) || std::isnan(v)) {
                        st(0) = std::fabs(v);
                        fpu_push(v);
                    } else {
                        int e = 0;
                        const double mval = std::frexp(v, &e);
                        st(0) = static_cast<double>(e - 1);
                        fpu_push(mval * 2.0);
                    }
                } else if (modrm_byte == 0xF5 || modrm_byte == 0xF8) { // FPREM1 (IEEE) / FPREM (trunc)
                    const bool ieee = (modrm_byte == 0xF5);
                    const double a = st(0), b = st(1);
                    const double q = ieee ? std::nearbyint(a / b) : std::trunc(a / b);
                    st(0) = ieee ? std::remainder(a, b) : std::fmod(a, b);
                    const double qm = std::fmod(std::fabs(q), 8.0);
                    const unsigned qi = (qm == qm) ? static_cast<unsigned>(qm) : 0u;
                    uint16_t cc = 0;
                    if ((qi >> 1) & 1u) cc |= 0x4000u; // C3 = Q1
                    if ((qi >> 2) & 1u) cc |= 0x0100u; // C0 = Q2
                    if (qi & 1u)        cc |= 0x0200u; // C1 = Q0
                    // C2 = 0 (complete reduction)
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x4700u) | cc);
                } else if (modrm_byte == 0xF6) { // FDECSTP
                    cpu.top = (cpu.top - 1) & 7;
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.top & 7u) << 11));
                } else if (modrm_byte == 0xF7) { // FINCSTP
                    cpu.top = (cpu.top + 1) & 7;
                    cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.top & 7u) << 11));
                } else if (modrm_byte == 0xF9) { // FYL2XP1
                    double r = st(1) * std::log2(st(0) + 1.0); fpu_pop(); st(0) = r;
                } else if (modrm_byte == 0xFA) { st(0) = (st(0) < 0) ? -std::numeric_limits<double>::quiet_NaN() : std::sqrt(st(0));
                } else if (modrm_byte == 0xFB) { double a = st(0); st(0) = std::sin(a); fpu_push(std::cos(a)); cpu.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x0400u);
                } else if (modrm_byte == 0xFC) { st(0) = fpu_round(st(0));
                } else if (modrm_byte == 0xFD) {
                    double e = std::trunc(st(1));
                    if (e > 100000.0) e = 100000.0;
                    if (e < -100000.0) e = -100000.0;
                    st(0) = std::ldexp(st(0), static_cast<int>(e));
                } else if (modrm_byte == 0xFE) { st(0) = std::sin(st(0)); cpu.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x0400u);
                } else if (modrm_byte == 0xFF) { st(0) = std::cos(st(0)); cpu.fpu_sw = static_cast<uint16_t>(cpu.fpu_sw & ~0x0400u);
                } else {
                    std::ostringstream oss; oss << "Unsupported x87 0xD9 0x" << std::hex << static_cast<int>(modrm_byte) << " at 0x" << cpu.eip;
                    res.steps_executed = step; res.error = oss.str(); return res;
                }
            } else if (op == 0xDA) {
                if (!m.is_reg) {
                    int32_t iv = 0; ReadGuestBytes(seg_base + m.ea, &iv, 4);
                    double rhs = static_cast<double>(iv);
                    switch (m.reg) {
                        case 0: st(0) += rhs; break;
                        case 1: st(0) *= rhs; break;
                        case 2: fpu_cmp(st(0), rhs, false); break;
                        case 3: fpu_cmp(st(0), rhs, false); fpu_pop(); break;
                        case 4: st(0) -= rhs; break;
                        case 5: st(0) = rhs - st(0); break;
                        case 6: st(0) /= rhs; break;
                        case 7: st(0) = rhs / st(0); break;
                    }
                } else if (modrm_byte == 0xE9) {
                    fpu_cmp(st(0), st(1), false); fpu_pop(); fpu_pop();
                } else {
                    bool cond = false;
                    if (m.reg == 0) cond = cpu.cf;
                    else if (m.reg == 1) cond = cpu.zf;
                    else if (m.reg == 2) cond = cpu.cf || cpu.zf;
                    else if (m.reg == 3) cond = cpu.pf;
                    if (cond) st(0) = st(rm_i);
                }
            } else if (op == 0xDB) {
                if (!m.is_reg) {
                    switch (m.reg) {
                        case 0: { int32_t iv = 0; ReadGuestBytes(seg_base + m.ea, &iv, 4); fpu_push(static_cast<double>(iv)); break; }
                        case 1: { int32_t iv = static_cast<int32_t>(fpu_trunc_int(st(0), 32)); WriteGuestBytes(seg_base + m.ea, &iv, 4); fpu_pop(); break; }
                        case 2: { int32_t iv = static_cast<int32_t>(fpu_to_int(st(0), 32)); WriteGuestBytes(seg_base + m.ea, &iv, 4); break; }
                        case 3: { int32_t iv = static_cast<int32_t>(fpu_to_int(st(0), 32)); WriteGuestBytes(seg_base + m.ea, &iv, 4); fpu_pop(); break; }
                        case 5: fpu_push(read_f80(seg_base + m.ea)); break;
                        case 7: write_f80(seg_base + m.ea, st(0)); fpu_pop(); break;
                        default: { std::ostringstream oss; oss << "Unsupported x87 0xDB mem /" << m.reg << " at 0x" << std::hex << cpu.eip; res.steps_executed = step; res.error = oss.str(); return res; }
                    }
                } else if (modrm_byte == 0xE3) {
                    cpu.top = 0; cpu.fpu_cw = 0x037Fu; cpu.fpu_sw = 0;
                    for (int i = 0; i < 8; ++i) cpu.st[i] = 0.0;
                } else if (modrm_byte == 0xE2) {
                    cpu.fpu_sw &= 0x7F00u;
                } else if (modrm_byte >= 0xE8 && modrm_byte <= 0xF7) {
                    fpu_cmp(st(0), st(rm_i), true);
                } else {
                    bool cond = false;
                    if (m.reg == 0) cond = !cpu.cf;
                    else if (m.reg == 1) cond = !cpu.zf;
                    else if (m.reg == 2) cond = !cpu.cf && !cpu.zf;
                    else if (m.reg == 3) cond = !cpu.pf;
                    if (cond) st(0) = st(rm_i);
                }
            } else if (op == 0xDC) {
                if (!m.is_reg) {
                    double rhs = read_f64(seg_base + m.ea);
                    switch (m.reg) {
                        case 0: st(0) += rhs; break;
                        case 1: st(0) *= rhs; break;
                        case 2: fpu_cmp(st(0), rhs, false); break;
                        case 3: fpu_cmp(st(0), rhs, false); fpu_pop(); break;
                        case 4: st(0) -= rhs; break;
                        case 5: st(0) = rhs - st(0); break;
                        case 6: st(0) /= rhs; break;
                        case 7: st(0) = rhs / st(0); break;
                    }
                } else {
                    switch (m.reg) {
                        case 0: st(rm_i) += st(0); break;
                        case 1: st(rm_i) *= st(0); break;
                        case 4: st(rm_i) = st(0) - st(rm_i); break;
                        case 5: st(rm_i) -= st(0); break;
                        case 6: st(rm_i) = st(0) / st(rm_i); break;
                        case 7: st(rm_i) /= st(0); break;
                    }
                }
            } else if (op == 0xDD) {
                if (!m.is_reg) {
                    switch (m.reg) {
                        case 0: fpu_push(read_f64(seg_base + m.ea)); break;
                        case 1: { int64_t iv = fpu_trunc_int(st(0), 64); WriteGuestBytes(seg_base + m.ea, &iv, 8); fpu_pop(); break; }
                        case 2: { double d = st(0); WriteGuestBytes(seg_base + m.ea, &d, 8); break; }
                        case 3: { double d = st(0); WriteGuestBytes(seg_base + m.ea, &d, 8); fpu_pop(); break; }
                        case 4: { // FRSTOR m108: environment, then ST(0)..ST(7) as 80-bit reals
                            load_env(seg_base + m.ea);
                            for (int i = 0; i < 8; ++i) st(i) = read_f80(seg_base + m.ea + 28u + 10u * static_cast<uint32_t>(i));
                            break;
                        }
                        case 6: { // FNSAVE m108: same layout, then FNINIT
                            store_env(seg_base + m.ea);
                            for (int i = 0; i < 8; ++i) write_f80(seg_base + m.ea + 28u + 10u * static_cast<uint32_t>(i), st(i));
                            cpu.top = 0; cpu.fpu_cw = 0x037Fu; cpu.fpu_sw = 0;
                            for (int i = 0; i < 8; ++i) cpu.st[i] = 0.0;
                            break;
                        }
                        case 7: WriteGuestBytes(seg_base + m.ea, &cpu.fpu_sw, 2); break;
                        default: { std::ostringstream oss; oss << "Unsupported x87 0xDD mem /" << m.reg << " at 0x" << std::hex << cpu.eip; res.steps_executed = step; res.error = oss.str(); return res; }
                    }
                } else {
                    if (m.reg == 2) st(rm_i) = st(0);
                    else if (m.reg == 3) { st(rm_i) = st(0); fpu_pop(); }
                    else if (m.reg == 4) fpu_cmp(st(0), st(rm_i), false);
                    else if (m.reg == 5) { fpu_cmp(st(0), st(rm_i), false); fpu_pop(); }
                }
            } else if (op == 0xDE) {
                if (!m.is_reg) {
                    int16_t iv = 0; ReadGuestBytes(seg_base + m.ea, &iv, 2);
                    double rhs = static_cast<double>(iv);
                    switch (m.reg) {
                        case 0: st(0) += rhs; break;
                        case 1: st(0) *= rhs; break;
                        case 2: fpu_cmp(st(0), rhs, false); break;
                        case 3: fpu_cmp(st(0), rhs, false); fpu_pop(); break;
                        case 4: st(0) -= rhs; break;
                        case 5: st(0) = rhs - st(0); break;
                        case 6: st(0) /= rhs; break;
                        case 7: st(0) = rhs / st(0); break;
                    }
                } else if (modrm_byte == 0xD9) {
                    fpu_cmp(st(0), st(1), false); fpu_pop(); fpu_pop();
                } else {
                    switch (m.reg) {
                        case 0: st(rm_i) += st(0); fpu_pop(); break;
                        case 1: st(rm_i) *= st(0); fpu_pop(); break;
                        case 4: st(rm_i) = st(0) - st(rm_i); fpu_pop(); break;
                        case 5: st(rm_i) -= st(0); fpu_pop(); break;
                        case 6: st(rm_i) = st(0) / st(rm_i); fpu_pop(); break;
                        case 7: st(rm_i) /= st(0); fpu_pop(); break;
                    }
                }
            } else if (op == 0xDF) {
                if (!m.is_reg) {
                    switch (m.reg) {
                        case 0: { int16_t iv = 0; ReadGuestBytes(seg_base + m.ea, &iv, 2); fpu_push(static_cast<double>(iv)); break; }
                        case 2: { int16_t iv = static_cast<int16_t>(fpu_to_int(st(0), 16)); WriteGuestBytes(seg_base + m.ea, &iv, 2); break; }
                        case 3: { int16_t iv = static_cast<int16_t>(fpu_to_int(st(0), 16)); WriteGuestBytes(seg_base + m.ea, &iv, 2); fpu_pop(); break; }
                        case 5: { int64_t iv = 0; ReadGuestBytes(seg_base + m.ea, &iv, 8); fpu_push(static_cast<double>(iv)); break; }
                        case 7: { int64_t iv = fpu_to_int(st(0), 64); WriteGuestBytes(seg_base + m.ea, &iv, 8); fpu_pop(); break; }
                        default: { std::ostringstream oss; oss << "Unsupported x87 0xDF mem /" << m.reg << " at 0x" << std::hex << cpu.eip; res.steps_executed = step; res.error = oss.str(); return res; }
                    }
                } else if (modrm_byte == 0xE0) {
                    cpu.regs[0] = (cpu.regs[0] & 0xFFFF0000u) | cpu.fpu_sw;
                } else if (modrm_byte >= 0xE8 && modrm_byte <= 0xF7) {
                    fpu_cmp(st(0), st(rm_i), true); fpu_pop();
                }
            }
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0x9B) { // WAIT / FWAIT
            cpu.eip += 1;
        } else if (op == 0x9C) { // PUSHFD
            uint32_t eflags = 0x00000202u | (cpu.cf ? 1u : 0u) | (cpu.pf ? 4u : 0u) | (cpu.zf ? 0x40u : 0u) |
                              (cpu.sf ? 0x80u : 0u) | (cpu.df ? 0x400u : 0u) | (cpu.of ? 0x800u : 0u) |
                              (cpu.af ? 0x10u : 0u) | cpu.eflags_extra;
            Push32(cpu, eflags);
            cpu.eip += 1;
        } else if (op == 0x9D) { // POPFD
            uint32_t eflags = 0;
            if (!Pop32(cpu, eflags)) { res.error = "Stack underflow on POPFD"; return res; }
            cpu.cf = (eflags & 1u) != 0;
            cpu.pf = (eflags & 4u) != 0;
            cpu.zf = (eflags & 0x40u) != 0;
            cpu.sf = (eflags & 0x80u) != 0;
            cpu.df = (eflags & 0x400u) != 0;
            cpu.of = (eflags & 0x800u) != 0;
            cpu.af = (eflags & 0x10u) != 0;
            cpu.eflags_extra = eflags & 0x00240000u;
            cpu.eip += 1;
        } else if (op == 0x60) { // PUSHAD
            uint32_t orig_esp = cpu.regs[4];
            Push32(cpu, cpu.regs[0]);
            Push32(cpu, cpu.regs[1]);
            Push32(cpu, cpu.regs[2]);
            Push32(cpu, cpu.regs[3]);
            Push32(cpu, orig_esp);
            Push32(cpu, cpu.regs[5]);
            Push32(cpu, cpu.regs[6]);
            Push32(cpu, cpu.regs[7]);
            cpu.eip += 1;
        } else if (op == 0x61) { // POPAD
            uint32_t dummy_esp = 0;
            Pop32(cpu, cpu.regs[7]);
            Pop32(cpu, cpu.regs[6]);
            Pop32(cpu, cpu.regs[5]);
            Pop32(cpu, dummy_esp);
            Pop32(cpu, cpu.regs[3]);
            Pop32(cpu, cpu.regs[2]);
            Pop32(cpu, cpu.regs[1]);
            Pop32(cpu, cpu.regs[0]);
            cpu.eip += 1;
        } else if (op == 0x9E) { // SAHF
            uint8_t ah = static_cast<uint8_t>((cpu.regs[0] >> 8) & 0xFFu);
            cpu.sf = (ah & 0x80u) != 0;
            cpu.zf = (ah & 0x40u) != 0;
            cpu.pf = (ah & 0x04u) != 0;
            cpu.af = (ah & 0x10u) != 0;
            cpu.cf = (ah & 0x01u) != 0;
            cpu.eip += 1;
        } else if (op == 0x9F) { // LAHF
            uint8_t ah = 0x02u | (cpu.sf ? 0x80u : 0u) | (cpu.zf ? 0x40u : 0u) | (cpu.pf ? 0x04u : 0u) | (cpu.cf ? 0x01u : 0u) |
                         (cpu.af ? 0x10u : 0u);
            cpu.regs[0] = (cpu.regs[0] & 0xFFFF00FFu) | (static_cast<uint32_t>(ah) << 8);
            cpu.eip += 1;
        } else if (op == 0xE3) { // JECXZ rel8
            uint8_t rel8 = 0;
            read8(cpu.eip + 1, rel8);
            if (cpu.regs[1] == 0u) {
                cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 2) + static_cast<int8_t>(rel8));
            } else {
                cpu.eip += 2;
            }
        } else if (op >= 0xE0 && op <= 0xE2) { // LOOPNZ/LOOPZ/LOOP rel8
            uint8_t rel8 = 0;
            read8(cpu.eip + 1, rel8);
            cpu.regs[1] -= 1u;
            const bool take = (cpu.regs[1] != 0u) && (op == 0xE2 || (op == 0xE1 && cpu.zf) || (op == 0xE0 && !cpu.zf));
            if (take) {
                cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 2) + static_cast<int8_t>(rel8));
            } else {
                cpu.eip += 2;
            }
        } else if (op == 0xEB) { // JMP rel8
            uint8_t rel8 = 0;
            read8(cpu.eip + 1, rel8);
            cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 2) + static_cast<int8_t>(rel8));
        } else if (op == 0xE9) { // JMP rel32
            uint32_t rel32 = 0;
            read32(cpu.eip + 1, rel32);
            cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 5) + static_cast<int32_t>(rel32));
        } else if (op >= 0x70 && op <= 0x7F) { // Jcc rel8
            uint8_t rel8 = 0;
            read8(cpu.eip + 1, rel8);
            if (EvalJcc(op, cpu)) {
                cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 2) + static_cast<int8_t>(rel8));
            } else {
                cpu.eip += 2;
            }
        } else if (op == 0xE8) { // CALL rel32
            uint32_t rel32 = 0;
            read32(cpu.eip + 1, rel32);
            Push32(cpu, cpu.eip + 5);
            cpu.eip = static_cast<uint32_t>(static_cast<int32_t>(cpu.eip + 5) + static_cast<int32_t>(rel32));
        } else if (op == 0xFE) { // INC /0, DEC /1 r/m8
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok || (m.reg != 0 && m.reg != 1)) {
                res.steps_executed = step; res.error = "Unsupported 0xFE subop /" + std::to_string(m.reg); return res;
            }
            const uint32_t eff_ea = seg_base + m.ea;
            uint8_t v = 0;
            if (m.is_reg) v = ReadReg8(cpu, m.rm_reg);
            else if (!ReadGuestBytes(eff_ea, &v, 1)) { res.steps_executed = step; res.error = "Read fault 0xFE"; return res; }
            uint8_t r = (m.reg == 0) ? static_cast<uint8_t>(v + 1u) : static_cast<uint8_t>(v - 1u);
            cpu.zf = (r == 0); cpu.pf = EvenParity(r);
            cpu.sf = (r & 0x80u) != 0;
            cpu.of = (m.reg == 0) ? (v == 0x7Fu) : (v == 0x80u);
            cpu.af = ((v ^ r) & 0x10u) != 0;
            if (m.is_reg) WriteReg8(cpu, m.rm_reg, r);
            else WriteGuestBytes(eff_ea, &r, 1);
            cpu.eip += 1 + m.insn_len;
        } else if (op == 0xFF) { // INC /0, DEC /1, CALL /2, JMP /4, PUSH /6
            auto m = DecodeModRm(cpu.eip + 1, cpu, [&](uint32_t va, void* dst, size_t sz) { return ReadGuestBytes(va, dst, sz); });
            if (!m.ok) { res.steps_executed = step; res.error = "ModRM decode failed 0xFF"; return res; }
            uint32_t val = 0;
            const uint32_t eff_ea = seg_base + m.ea;
            if (m.is_reg) val = cpu.regs[m.rm_reg];
            else if (!ReadGuestU32(eff_ea, val)) {
                std::ostringstream oss;
                oss << "Read fault 0xFF at EIP=0x" << std::hex << cpu.eip << " EA=0x" << eff_ea << " ctx=";
                for (int b = -24; b < 12; ++b) {
                    uint8_t xb = 0; ReadGuestBytes(cpu.eip + b, &xb, 1);
                    oss << std::setw(2) << std::setfill('0') << static_cast<int>(xb);
                }
                oss << " eax=" << cpu.regs[0] << " ecx=" << cpu.regs[1] << " [calls:";
                for (const auto& ci : recent_imports.List()) oss << " " << ci;
                oss << "]";
                res.steps_executed = step; res.error = oss.str(); return res;
            }
            const uint32_t next_eip = cpu.eip + 1 + m.insn_len;

            if (m.reg == 0) { // INC r/m32
                const bool old_cf = cpu.cf;
                val += 1;
                UpdateFlagsLogic32(cpu, val);
                cpu.cf = old_cf;
                cpu.of = (val == 0x80000000u);
                cpu.af = ((val ^ (val - 1u)) & 0x10u) != 0;
                if (m.is_reg) cpu.regs[m.rm_reg] = val; else WriteGuestU32(eff_ea, val);
                cpu.eip = next_eip;
            } else if (m.reg == 1) { // DEC r/m32
                const bool old_cf = cpu.cf;
                uint32_t old = val;
                val -= 1;
                UpdateFlagsSub32(cpu, old, 1, val);
                cpu.cf = old_cf;
                cpu.of = (old == 0x80000000u);
                if (m.is_reg) cpu.regs[m.rm_reg] = val; else WriteGuestU32(eff_ea, val);
                cpu.eip = next_eip;
            } else if (m.reg == 2) { // CALL r/m32
                if (TrampSlot* tramp = FindTrampoline(val)) {
                    const std::string* tramp_name = tramp->name;
                    current_step_ = step;
                    const uint32_t esp_before = cpu.regs[4];
                    import_return_va_ = next_eip;
                    if (!DispatchWrappedImport(*tramp, cpu)) {
                        res.steps_executed = step;
                        res.error = "Unsupported wrapped import: " + *tramp_name;
                        return res;
                    }
                    if (import_retry_requested_) { // blocked: undo, re-execute this CALL later
                        import_retry_requested_ = false;
                        cpu.regs[4] = esp_before;
                        continue; // yield_requested_: the next iteration switches threads
                    }
                    record_import(*tramp_name, cpu.regs[0]);
                    if (cpu.eip != kReturnSentinel) FinishImportReturn(cpu, next_eip);
                } else {
                    Push32(cpu, next_eip);
                    cpu.eip = val;
                }
            } else if (m.reg == 4) { // JMP r/m32
                cpu.eip = val;
            } else if (m.reg == 6) { // PUSH r/m32
                Push32(cpu, val);
                cpu.eip = next_eip;
            } else {
                res.steps_executed = step;
                res.error = "Unsupported 0xFF subop /" + std::to_string(m.reg);
                return res;
            }
        } else {
            std::ostringstream oss;
            oss << "Unsupported x86 opcode 0x" << std::hex << static_cast<int>(op) << " at 0x" << cpu.eip;
            uint32_t fp = cpu.regs[5];
            oss << " [bt:";
            for (int f = 0; f < 6 && fp != 0; ++f) {
                uint32_t next_fp = 0, ret_va = 0;
                if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
                oss << (f == 0 ? " 0x" : ", 0x") << ret_va;
                if (next_fp <= fp) break;
                fp = next_fp;
            }
            oss << "]";
            res.steps_executed = step;
            res.error = oss.str();
            return res;
        }
    }

    res.steps_executed = max_steps;
    res.decrypted_code_detected = text_modified_;
    if (text_modified_) {
        res.cache_written = WriteStaticCacheIfDecrypted(*pe_, res);
    }
    std::ostringstream oss;
    oss << "Exceeded max hybrid execution steps (last EIPs:";
    for (size_t i = 0; i < 4; ++i) {
        oss << " 0x" << std::hex << recent_eips_[(recent_idx_ - 1 - i) & 15u];
    }
    oss << ") [bt:";
    uint32_t fp = cpu.regs[5];
    for (int f = 0; f < 6 && fp != 0; ++f) {
        uint32_t next_fp = 0, ret_va = 0;
        if (!ReadGuestU32(fp, next_fp) || !ReadGuestU32(fp + 4u, ret_va)) break;
        oss << (f == 0 ? " 0x" : ", 0x") << ret_va;
        if (next_fp <= fp) break;
        fp = next_fp;
    }
    oss << "] [threads:";
    for (size_t i = 0; i < threads_.size(); ++i) {
        const HybridCpuState& tc = (i == current_thread_idx_) ? cpu : threads_[i].cpu;
        uint32_t ret0 = 0;
        ReadGuestU32(tc.regs[4], ret0);
        oss << " " << std::dec << threads_[i].tid << "@0x" << std::hex << tc.eip << "(ret 0x" << ret0 << ")"
            << (threads_[i].finished ? "F" : "") << (threads_[i].suspended ? "S" : "");
    }
    oss << "] [imports:";
    const std::vector<std::string> recent = recent_imports.List();
    for (size_t i = 0; i < recent.size(); ++i) {
        oss << (i == 0 ? " " : ", ") << recent[i];
    }
    oss << "]";
    res.error = oss.str();
    return res;
}

} // namespace macky
