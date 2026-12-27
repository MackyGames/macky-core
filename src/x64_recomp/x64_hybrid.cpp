#include "x64_guest_atomics.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_exceptions.hpp"
#include "macky/x64_recomp/x64_random.hpp"
#include "macky/x64_recomp/x64_shims_bcrypt.hpp"
#include "macky/x64_recomp/x64_shims_crypt32.hpp"
#include "macky/x64_recomp/x64_shims_sspi.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <unordered_set>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>

#include <pthread/qos.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace macky {

namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string ImportKey(const std::string& dll, const std::string& function) {
    return Lower(dll) + "!" + function;
}

constexpr uint64_t Mask(int size) { return size == 8 ? ~0ull : ((1ull << (size * 8)) - 1); }
constexpr uint64_t SignBit(int size) { return 1ull << (size * 8 - 1); }

int64_t SignExtend(uint64_t v, int size) {
    switch (size) {
        case 1: return static_cast<int8_t>(v);
        case 2: return static_cast<int16_t>(v);
        case 4: return static_cast<int32_t>(v);
        default: return static_cast<int64_t>(v);
    }
}

bool Parity(uint64_t v) { return (__builtin_popcount(static_cast<uint32_t>(v & 0xFF)) & 1) == 0; }

} // namespace

const char* X64StopReasonName(X64StopReason reason) {
    switch (reason) {
        case X64StopReason::None: return "None";
        case X64StopReason::Returned: return "Returned";
        case X64StopReason::UnsupportedImport: return "UnsupportedImport";
        case X64StopReason::UnsupportedInstruction: return "UnsupportedInstruction";
        case X64StopReason::MemoryFault: return "MemoryFault";
        case X64StopReason::Breakpoint: return "Breakpoint";
        case X64StopReason::DivideError: return "DivideError";
        case X64StopReason::UnhandledException: return "UnhandledException";
        case X64StopReason::ShimFailed: return "ShimFailed";
        case X64StopReason::ExitRequested: return "ExitRequested";
        case X64StopReason::Syscall: return "Syscall";
        case X64StopReason::StepLimit: return "StepLimit";
        case X64StopReason::Deadlock: return "Deadlock";
        case X64StopReason::HostStop: return "HostStop";
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------
// X64GuestMemory

bool X64GuestMemory::Map(uint64_t base, uint64_t size, const std::string& name) {
    if (size == 0 || base + size < base) return false;
    for (const Segment& s : segs_) {
        if (base < s.base + s.size && s.base < base + size) return false; // overlap
    }
    Segment seg;
    seg.base = base;
    seg.size = size;
    seg.name = name;
    seg.bytes.reset(static_cast<uint8_t*>(std::calloc(1, size)));
    if (!seg.bytes) return false;
    segs_.push_back(std::move(seg));
    std::sort(segs_.begin(), segs_.end(), [](const Segment& a, const Segment& b) { return a.base < b.base; });
    last_ = 0;
    return true;
}

bool X64GuestMemory::Unmap(uint64_t base, bool windows_dropped) {
    auto it = std::find_if(segs_.begin(), segs_.end(), [&](const Segment& s) { return s.base == base; });
    if (it == segs_.end()) return false;
    segs_.erase(it);
    last_ = 0;
    if (!windows_dropped) ++epoch_;
    return true;
}

void X64GuestMemory::Clear() {
    segs_.clear();
    last_ = 0;
    ++epoch_;
}

const X64GuestMemory::Segment* X64GuestMemory::Find(uint64_t va, size_t size) const {
    auto fits = [&](const Segment& s) { return va >= s.base && va - s.base <= s.size && size <= s.size - (va - s.base); };
    if (last_ < segs_.size() && fits(segs_[last_])) return &segs_[last_];
    // segs_ is sorted by base and never overlaps: the only candidate is the last segment starting at or below va
    // (a linear scan here was most of the interpreter's time once a game had thousands of allocations).
    auto it = std::upper_bound(segs_.begin(), segs_.end(), va, [](uint64_t v, const Segment& s) { return v < s.base; });
    if (it == segs_.begin()) return nullptr;
    --it;
    if (!fits(*it)) return nullptr;
    last_ = static_cast<size_t>(it - segs_.begin());
    return &*it;
}

bool X64GuestMemory::Read(uint64_t va, void* dst, size_t size) const {
    if (size == 0) return true;
    if (const Segment* s = Find(va, size)) {
        GuestLoad(s->bytes.get() + (va - s->base), dst, size);
        return true;
    }
    // Straddles two adjacent segments (or is unmapped): byte by byte.
    auto* out = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < size; ++i) {
        const Segment* b = Find(va + i, 1);
        if (!b) return false;
        out[i] = b->bytes.get()[va + i - b->base];
    }
    return true;
}

bool X64GuestMemory::Write(uint64_t va, const void* src, size_t size) {
    if (size == 0) return true;
    if (const Segment* s = Find(va, size)) {
        GuestStore(s->bytes.get() + (va - s->base), src, size);
        return true;
    }
    for (size_t i = 0; i < size; ++i) {
        if (!Find(va + i, 1)) return false; // all or nothing
    }
    const auto* in = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < size; ++i) {
        const Segment* b = Find(va + i, 1);
        b->bytes.get()[va + i - b->base] = in[i];
    }
    return true;
}

bool X64GuestMemory::IsMapped(uint64_t va, size_t size) const {
    for (size_t i = 0; i < size;) {
        const Segment* s = Find(va + i, 1);
        if (!s) return false;
        i += static_cast<size_t>(s->base + s->size - (va + i));
    }
    return true;
}

uint8_t* X64GuestMemory::Translate(uint64_t va, size_t size) {
    const Segment* s = Find(va, size);
    return s ? s->bytes.get() + (va - s->base) : nullptr;
}

const uint8_t* X64GuestMemory::Translate(uint64_t va, size_t size) const {
    const Segment* s = Find(va, size);
    return s ? s->bytes.get() + (va - s->base) : nullptr;
}

bool X64GuestMemory::SegmentOf(uint64_t va, uint64_t& base, uint64_t& size, uint8_t*& host) {
    const Segment* s = Find(va, 1);
    if (!s) return false;
    base = s->base;
    size = s->size;
    host = s->bytes.get();
    return true;
}

std::string X64GuestMemory::SegmentName(uint64_t va) const {
    const Segment* s = Find(va, 1);
    return s ? s->name : std::string();
}

uint32_t X64HostCacheLineSize() {
    static const uint32_t line = [] {
        int64_t v = 0;
        size_t len = sizeof(v);
        if (sysctlbyname("hw.cachelinesize", &v, &len, nullptr, 0) != 0 || v < 16 || v > 2040 || v % 8 != 0) return 64u;
        return static_cast<uint32_t>(v);
    }();
    return line;
}

// ---------------------------------------------------------------------------------------------
// Interpreter

class X64HybridExecutor::Interp {
public:
    Interp(X64HybridExecutor& exec) : ex_(exec), cpu_(exec.T().cpu) {}

    // Executes one instruction at cpu.rip. Throws Fault on a stop. The common guest traps (ud2, int3,
    // int 3, undecodable bytes in the one-byte map) do not throw: Step returns with Trapped() set and
    // the CPU untouched, because a C++ throw costs ~20 us on the host and some games trap millions of times.
    void Step() {
        Step1();
        // A LOCK or XCHG whose compare and swap lost to another thread: the whole instruction again, from the state it started with.
        while (retry_) {
            cpu_ = locked_state_;
            Step1();
        }
        if (lock_) std::atomic_thread_fence(std::memory_order_seq_cst); // also when it wrote nothing (CMPXCHG that did not match)
    }
    bool Trapped() const { return trapped_; }
    const X64CpuException& Trap() const { return trap_; }
    X64StopReason TrapReason() const { return trap_reason_; }
    const char* TrapMessage() const { return trap_message_; } // null: describe the bytes (DescribeUndecodable)

private:
    using Fault = X64HybridExecutor::Fault;

    void Step1();

    // ---- LOCK / XCHG: Load remembers what it read, Store swaps it only if nobody changed it ----
    bool lock_ = false, retry_ = false;
    uint64_t locked_value_ = 0;
    X64CpuState locked_state_;
    void BeginLocked() {
        std::atomic_thread_fence(std::memory_order_seq_cst); // a full barrier on both sides: earlier stores before what it reads (Step has the other)
        lock_ = true;
        locked_state_ = cpu_;
    }

    // ---- instruction state ----
    uint64_t start_ = 0;
    uint8_t buf_[16]{};
    size_t avail_ = 0;
    size_t pos_ = 0;
    bool opsz16_ = false;
    bool addr32_ = false;
    bool rep_ = false;   // F3
    bool repne_ = false; // F2
    int seg_ = -1;       // 4 = fs, 5 = gs
    uint8_t rex_ = 0;
    int vex_pp_ = 0;     // VEX implied prefix: 0 none, 1 66, 2 F3, 3 F2
    // ModRM
    uint8_t mod_ = 0;
    int reg_ = 0; // with REX.R
    int rm_ = 0;  // with REX.B (register form)
    int base_ = -1;
    int index_ = -1;
    int scale_ = 0;
    int64_t disp_ = 0;
    bool riprel_ = false;

    X64HybridExecutor& ex_;
    X64CpuState& cpu_;

    [[noreturn]] void Throw(X64StopReason r, const std::string& msg) { throw Fault{r, msg}; }
    // Non-throwing fault at instruction level (see Step): `r` / `msg` are the stop when it cannot be delivered.
    bool trapped_ = false;
    X64CpuException trap_{};
    X64StopReason trap_reason_ = X64StopReason::Breakpoint;
    const char* trap_message_ = nullptr;
    void SetTrap(X64StopReason r, const char* msg, uint32_t code, uint64_t address, uint32_t nparams = 0) {
        trapped_ = true;
        trap_reason_ = r;
        trap_message_ = msg;
        trap_ = X64CpuException{};
        trap_.code = code;
        trap_.address = trap_.context_rip = address;
        trap_.nparams = nparams;
    }
    // A fault the guest may handle (x64_exceptions.hpp): `reason` / `msg` are the stop when it cannot be delivered.
    [[noreturn]] void Raise(X64StopReason r, const char* msg, uint32_t code, uint32_t nparams = 0, uint64_t p0 = 0, uint64_t p1 = 0) {
        Fault f{r, msg};
        f.exception.code = code;
        f.exception.address = f.exception.context_rip = start_;
        f.exception.nparams = nparams;
        f.exception.params[0] = p0;
        f.exception.params[1] = p1;
        throw f;
    }
    [[noreturn]] void Unsupported() {
        // The fetch ran into unmapped memory before the instruction was complete: an execute fault there.
        if (pos_ >= avail_ && avail_ < 15) {
            const uint64_t va = start_ + avail_;
            char text[128];
            std::snprintf(text, sizeof(text), "instruction fetch at 0x%llx (rip 0x%llx)", static_cast<unsigned long long>(va),
                          static_cast<unsigned long long>(start_));
            Raise(X64StopReason::MemoryFault, text, kX64StatusAccessViolation, 2, 8, va);
        }
        // Bytes that are not a valid instruction on the CPU we report (or need CPL 0) raise #UD / #GP
        // in the guest; anything else is valid x64 this interpreter lacks: an executor stop.
        if (const uint32_t code = X64ClassifyUndecodable(buf_, avail_)) {
            Fault f{X64StopReason::UnsupportedInstruction, std::string()}; // text built only if it is not delivered
            f.exception.code = code;
            f.exception.address = f.exception.context_rip = start_;
            throw f;
        }
        char text[160];
        int n = std::snprintf(text, sizeof(text), "unsupported instruction at 0x%llx:", static_cast<unsigned long long>(start_));
        for (size_t i = 0; i < std::min<size_t>(avail_, 12) && n < 150; ++i) {
            n += std::snprintf(text + n, sizeof(text) - n, " %02x", buf_[i]);
        }
        Throw(X64StopReason::UnsupportedInstruction, text);
    }
    [[noreturn]] void MemFault(uint64_t va, size_t size, bool write) {
        char text[160];
        std::snprintf(text, sizeof(text), "%s of %zu bytes at 0x%llx (rip 0x%llx)", write ? "write" : "read", size,
                      static_cast<unsigned long long>(va), static_cast<unsigned long long>(start_));
        // EXCEPTION_ACCESS_VIOLATION: [0] = 0 read / 1 write, [1] = the first inaccessible byte.
        uint64_t bad = va;
        for (size_t i = 0; i < size; ++i) {
            if (!ex_.mem_.IsMapped(va + i, 1)) { bad = va + i; break; }
        }
        Raise(X64StopReason::MemoryFault, text, kX64StatusAccessViolation, 2, write ? 1 : 0, bad);
    }
    // PAGE_GUARD: the first touch of a guard page raises STATUS_GUARD_PAGE_VIOLATION and drops the guard.
    void GuardCheck(uint64_t va, size_t size, uint64_t kind) {
        const uint64_t last = va + (size ? size - 1 : 0);
        for (uint64_t page = va & ~(kPageSize - 1); page <= (last & ~(kPageSize - 1)); page += kPageSize) {
            if (ex_.IsGuardPage(page)) {
                ex_.UpdateGuardPages(page, page + kPageSize, 0);
                char text[128];
                std::snprintf(text, sizeof(text), "guard page at 0x%llx (rip 0x%llx)", static_cast<unsigned long long>(va),
                              static_cast<unsigned long long>(start_));
                Raise(X64StopReason::MemoryFault, text, kX64StatusGuardPageViolation, 2, kind, va);
            }
        }
    }

    // ---- fetch ----
    uint8_t F8() {
        if (pos_ >= avail_) Unsupported();
        return buf_[pos_++];
    }
    uint16_t F16() { uint16_t v = F8(); v |= static_cast<uint16_t>(F8()) << 8; return v; }
    uint32_t F32() { uint32_t v = F16(); v |= static_cast<uint32_t>(F16()) << 16; return v; }
    uint64_t F64() { uint64_t v = F32(); v |= static_cast<uint64_t>(F32()) << 32; return v; }
    uint64_t NextRip() const { return start_ + pos_; }

    bool RexW() const { return (rex_ & 8) != 0; }
    int OpSize() const { return RexW() ? 8 : (opsz16_ ? 2 : 4); }
    // Iz: 16 or 32 bits, sign-extended to the operand size.
    uint64_t FImmZ(int size) {
        if (size == 2) return F16();
        return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(F32())));
    }
    uint64_t FImm8s() { return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(F8()))); }

    // ---- memory ----
    uint64_t Load(uint64_t va, int size) {
        if (!ex_.guard_pages_.empty()) GuardCheck(va, static_cast<size_t>(size), 0);
        uint64_t v = 0;
        if (!ex_.mem_.Read(va, &v, static_cast<size_t>(size))) MemFault(va, size, false);
        locked_value_ = v;
        return v;
    }
    void Store(uint64_t va, uint64_t v, int size) {
        if (!ex_.guard_pages_.empty()) GuardCheck(va, static_cast<size_t>(size), 1);
        if (ex_.has_write_watch_) ex_.MarkWriteWatch(va, static_cast<size_t>(size));
        if (lock_) {
            // An operand across 16 bytes (a split lock) has no ARM64 atomic: it falls through to a plain store.
            uint8_t* p = ex_.mem_.Translate(va, static_cast<size_t>(size));
            if (p && GuestAtomicFits(p, static_cast<size_t>(size))) {
                retry_ = !GuestCas(p, locked_value_, v, static_cast<size_t>(size));
                return;
            }
        }
        if (!ex_.mem_.Write(va, &v, static_cast<size_t>(size))) MemFault(va, size, true);
    }
    void LoadBytes(uint64_t va, void* dst, size_t n) {
        if (!ex_.guard_pages_.empty()) GuardCheck(va, n, 0);
        if (!ex_.mem_.Read(va, dst, n)) MemFault(va, n, false);
    }
    void StoreBytes(uint64_t va, const void* src, size_t n) {
        if (!ex_.guard_pages_.empty()) GuardCheck(va, n, 1);
        if (ex_.has_write_watch_) ex_.MarkWriteWatch(va, n);
        if (!ex_.mem_.Write(va, src, n)) MemFault(va, n, true);
    }
    void Push(uint64_t v) {
        cpu_.gpr[X64CpuState::RSP] -= 8;
        Store(cpu_.gpr[X64CpuState::RSP], v, 8);
    }
    uint64_t Pop() {
        uint64_t v = Load(cpu_.gpr[X64CpuState::RSP], 8);
        cpu_.gpr[X64CpuState::RSP] += 8;
        return v;
    }

    // ---- registers ----
    uint64_t GetReg(int size, int r) const {
        if (size == 1) {
            if (!rex_ && r >= 4 && r < 8) return (cpu_.gpr[r - 4] >> 8) & 0xFF;
            return cpu_.gpr[r] & 0xFF;
        }
        return cpu_.gpr[r] & Mask(size);
    }
    void SetReg(int size, int r, uint64_t v) {
        switch (size) {
            case 1:
                if (!rex_ && r >= 4 && r < 8) {
                    cpu_.gpr[r - 4] = (cpu_.gpr[r - 4] & ~0xFF00ull) | ((v & 0xFF) << 8);
                } else {
                    cpu_.gpr[r] = (cpu_.gpr[r] & ~0xFFull) | (v & 0xFF);
                }
                break;
            case 2: cpu_.gpr[r] = (cpu_.gpr[r] & ~0xFFFFull) | (v & 0xFFFF); break;
            case 4: cpu_.gpr[r] = v & 0xFFFFFFFFull; break; // 32-bit writes zero-extend
            default: cpu_.gpr[r] = v; break;
        }
    }
    uint8_t* Xmm(int r) { return cpu_.ymm[r]; }

    // ---- ModRM ----
    void DecodeModRM() {
        uint8_t m = F8();
        mod_ = m >> 6;
        reg_ = ((m >> 3) & 7) | ((rex_ & 4) ? 8 : 0);
        int rm = m & 7;
        rm_ = rm | ((rex_ & 1) ? 8 : 0);
        base_ = -1;
        index_ = -1;
        scale_ = 0;
        disp_ = 0;
        riprel_ = false;
        if (mod_ == 3) return;
        if (rm == 4) {
            uint8_t sib = F8();
            scale_ = sib >> 6;
            int idx = ((sib >> 3) & 7) | ((rex_ & 2) ? 8 : 0);
            if (idx != 4) index_ = idx;
            int b = sib & 7;
            if (b == 5 && mod_ == 0) {
                disp_ = static_cast<int32_t>(F32());
            } else {
                base_ = b | ((rex_ & 1) ? 8 : 0);
            }
        } else if (rm == 5 && mod_ == 0) {
            riprel_ = true;
            disp_ = static_cast<int32_t>(F32());
        } else {
            base_ = rm_;
        }
        if (mod_ == 1) disp_ = static_cast<int8_t>(F8());
        else if (mod_ == 2) disp_ = static_cast<int32_t>(F32());
    }
    bool RmIsReg() const { return mod_ == 3; }
    // Effective address. RIP-relative uses the end of the instruction, so every immediate must
    // already be fetched when this runs.
    uint64_t Ea(bool with_segment = true) {
        uint64_t a = riprel_ ? NextRip() : (base_ >= 0 ? cpu_.gpr[base_] : 0);
        if (index_ >= 0) a += cpu_.gpr[index_] << scale_;
        a += static_cast<uint64_t>(disp_);
        if (addr32_) a &= 0xFFFFFFFFull;
        if (with_segment) {
            if (seg_ == 5) a += cpu_.gs_base;
            else if (seg_ == 4) a += cpu_.fs_base;
        }
        return a;
    }
    uint64_t ReadRM(int size) { return RmIsReg() ? GetReg(size, rm_) : Load(Ea(), size); }
    void WriteRM(int size, uint64_t v) {
        if (RmIsReg()) SetReg(size, rm_, v);
        else Store(Ea(), v, size);
    }

    // ---- flags ----
    void SetSZP(uint64_t r, int size) {
        r &= Mask(size);
        cpu_.SetFlag(x64flags::ZF, r == 0);
        cpu_.SetFlag(x64flags::SF, (r & SignBit(size)) != 0);
        cpu_.SetFlag(x64flags::PF, Parity(r));
    }
    uint64_t Add(uint64_t a, uint64_t b, bool carry, int size) {
        const uint64_t m = Mask(size);
        a &= m; b &= m;
        unsigned __int128 full = static_cast<unsigned __int128>(a) + b + (carry ? 1 : 0);
        uint64_t r = static_cast<uint64_t>(full) & m;
        cpu_.SetFlag(x64flags::CF, size == 8 ? (full >> 64) != 0 : (static_cast<uint64_t>(full) >> (size * 8)) != 0);
        cpu_.SetFlag(x64flags::OF, ((a ^ r) & (b ^ r) & SignBit(size)) != 0);
        cpu_.SetFlag(x64flags::AF, ((a ^ b ^ r) & 0x10) != 0);
        SetSZP(r, size);
        return r;
    }
    uint64_t Sub(uint64_t a, uint64_t b, bool borrow, int size) {
        const uint64_t m = Mask(size);
        a &= m; b &= m;
        uint64_t r = (a - b - (borrow ? 1 : 0)) & m;
        cpu_.SetFlag(x64flags::CF, static_cast<unsigned __int128>(a) < static_cast<unsigned __int128>(b) + (borrow ? 1 : 0));
        cpu_.SetFlag(x64flags::OF, ((a ^ b) & (a ^ r) & SignBit(size)) != 0);
        cpu_.SetFlag(x64flags::AF, ((a ^ b ^ r) & 0x10) != 0);
        SetSZP(r, size);
        return r;
    }
    uint64_t Logic(uint64_t r, int size) {
        r &= Mask(size);
        cpu_.SetFlag(x64flags::CF, false);
        cpu_.SetFlag(x64flags::OF, false);
        cpu_.SetFlag(x64flags::AF, false);
        SetSZP(r, size);
        return r;
    }
    // op: 0 ADD, 1 OR, 2 ADC, 3 SBB, 4 AND, 5 SUB, 6 XOR, 7 CMP. Returns the result (CMP: unused).
    uint64_t Alu(int op, uint64_t a, uint64_t b, int size) {
        switch (op) {
            case 0: return Add(a, b, false, size);
            case 1: return Logic(a | b, size);
            case 2: return Add(a, b, cpu_.Flag(x64flags::CF), size);
            case 3: return Sub(a, b, cpu_.Flag(x64flags::CF), size);
            case 4: return Logic(a & b, size);
            case 5: case 7: return Sub(a, b, false, size);
            default: return Logic(a ^ b, size);
        }
    }
    bool Cond(int cc) const {
        const auto& c = cpu_;
        bool r = false;
        switch (cc >> 1) {
            case 0: r = c.Flag(x64flags::OF); break;
            case 1: r = c.Flag(x64flags::CF); break;
            case 2: r = c.Flag(x64flags::ZF); break;
            case 3: r = c.Flag(x64flags::CF) || c.Flag(x64flags::ZF); break;
            case 4: r = c.Flag(x64flags::SF); break;
            case 5: r = c.Flag(x64flags::PF); break;
            case 6: r = c.Flag(x64flags::SF) != c.Flag(x64flags::OF); break;
            default: r = c.Flag(x64flags::ZF) || (c.Flag(x64flags::SF) != c.Flag(x64flags::OF)); break;
        }
        return (cc & 1) ? !r : r;
    }

    // ---- groups ----
    uint64_t Shift(int op, uint64_t v, unsigned count, int size);
    void Group3(int size);
    void IncDec(bool dec, int size);
    void StringOp(uint8_t op);
    void TwoByte();
    void Simd(int map, uint8_t op, bool vex, int vvvv, bool l256);
    void Vex(uint8_t first);
    void Cpuid();
};

uint64_t X64HybridExecutor::Interp::Shift(int op, uint64_t v, unsigned count, int size) {
    const int bits = size * 8;
    count &= (size == 8) ? 0x3F : 0x1F;
    const uint64_t m = Mask(size);
    v &= m;
    if (count == 0) return v; // flags unchanged
    uint64_t r = v;
    switch (op) {
        case 0: { // ROL
            unsigned c = count % bits;
            r = c ? ((v << c) | (v >> (bits - c))) & m : v;
            cpu_.SetFlag(x64flags::CF, (r & 1) != 0);
            cpu_.SetFlag(x64flags::OF, (((r & SignBit(size)) != 0) ^ ((r & 1) != 0)));
            return r;
        }
        case 1: { // ROR
            unsigned c = count % bits;
            r = c ? ((v >> c) | (v << (bits - c))) & m : v;
            cpu_.SetFlag(x64flags::CF, (r & SignBit(size)) != 0);
            cpu_.SetFlag(x64flags::OF, (((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1) != 0);
            return r;
        }
        case 2: case 3: { // RCL / RCR, one bit at a time
            unsigned c = count % (bits + 1);
            bool cf = cpu_.Flag(x64flags::CF);
            for (unsigned i = 0; i < c; ++i) {
                if (op == 2) {
                    bool out = (r & SignBit(size)) != 0;
                    r = ((r << 1) | (cf ? 1 : 0)) & m;
                    cf = out;
                } else {
                    bool out = (r & 1) != 0;
                    r = (r >> 1) | (cf ? SignBit(size) : 0);
                    cf = out;
                }
            }
            cpu_.SetFlag(x64flags::CF, cf);
            if (op == 2) cpu_.SetFlag(x64flags::OF, ((r & SignBit(size)) != 0) ^ cf);
            else cpu_.SetFlag(x64flags::OF, (((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1) != 0);
            return r;
        }
        case 4: case 6: // SHL / SAL
            r = (count >= 64 ? 0 : (v << count)) & m;
            cpu_.SetFlag(x64flags::CF, count <= static_cast<unsigned>(bits) && ((v >> (bits - count)) & 1));
            cpu_.SetFlag(x64flags::OF, ((r & SignBit(size)) != 0) ^ cpu_.Flag(x64flags::CF));
            break;
        case 5: // SHR
            r = v >> count;
            cpu_.SetFlag(x64flags::CF, ((v >> (count - 1)) & 1) != 0);
            cpu_.SetFlag(x64flags::OF, (v & SignBit(size)) != 0);
            break;
        default: { // SAR
            int64_t s = SignExtend(v, size);
            r = static_cast<uint64_t>(s >> count) & m;
            cpu_.SetFlag(x64flags::CF, ((s >> (count - 1)) & 1) != 0);
            cpu_.SetFlag(x64flags::OF, false);
            break;
        }
    }
    SetSZP(r, size);
    return r;
}

void X64HybridExecutor::Interp::IncDec(bool dec, int size) {
    bool cf = cpu_.Flag(x64flags::CF);
    uint64_t v = ReadRM(size);
    uint64_t r = dec ? Sub(v, 1, false, size) : Add(v, 1, false, size);
    cpu_.SetFlag(x64flags::CF, cf);
    WriteRM(size, r);
}

void X64HybridExecutor::Interp::Group3(int size) {
    using R = X64CpuState;
    switch (reg_ & 7) {
        case 0: case 1: { // TEST r/m, imm
            uint64_t imm = size == 1 ? F8() : FImmZ(size);
            Logic(ReadRM(size) & imm, size);
            return;
        }
        case 2: WriteRM(size, ~ReadRM(size) & Mask(size)); return; // NOT (no flags)
        case 3: { // NEG
            uint64_t v = ReadRM(size);
            uint64_t r = Sub(0, v, false, size);
            cpu_.SetFlag(x64flags::CF, (v & Mask(size)) != 0);
            WriteRM(size, r);
            return;
        }
        case 4: case 5: { // MUL / IMUL (one operand)
            uint64_t src = ReadRM(size);
            bool sign = (reg_ & 7) == 5;
            uint64_t lo = 0, hi = 0;
            bool overflow = false;
            if (size == 8) {
                if (sign) {
                    __int128 p = static_cast<__int128>(static_cast<int64_t>(cpu_.gpr[R::RAX])) * static_cast<int64_t>(src);
                    lo = static_cast<uint64_t>(p);
                    hi = static_cast<uint64_t>(p >> 64);
                    overflow = p != static_cast<int64_t>(lo);
                } else {
                    unsigned __int128 p = static_cast<unsigned __int128>(cpu_.gpr[R::RAX]) * src;
                    lo = static_cast<uint64_t>(p);
                    hi = static_cast<uint64_t>(p >> 64);
                    overflow = hi != 0;
                }
            } else {
                const int bits = size * 8;
                uint64_t a = GetReg(size, R::RAX);
                if (sign) {
                    int64_t p = SignExtend(a, size) * SignExtend(src, size);
                    lo = static_cast<uint64_t>(p) & Mask(size);
                    hi = (static_cast<uint64_t>(p) >> bits) & Mask(size);
                    overflow = p != SignExtend(lo, size);
                } else {
                    uint64_t p = a * (src & Mask(size));
                    lo = p & Mask(size);
                    hi = (p >> bits) & Mask(size);
                    overflow = hi != 0;
                }
            }
            if (size == 1) {
                SetReg(2, R::RAX, (hi << 8) | lo);
            } else {
                SetReg(size, R::RAX, lo);
                SetReg(size, R::RDX, hi);
            }
            cpu_.SetFlag(x64flags::CF, overflow);
            cpu_.SetFlag(x64flags::OF, overflow);
            return;
        }
        default: { // DIV / IDIV
            uint64_t d = ReadRM(size) & Mask(size);
            bool sign = (reg_ & 7) == 7;
            if (d == 0) Raise(X64StopReason::DivideError, "divide by zero", kX64StatusIntegerDivideByZero);
            if (size == 8) {
                unsigned __int128 n = (static_cast<unsigned __int128>(cpu_.gpr[R::RDX]) << 64) | cpu_.gpr[R::RAX];
                if (sign) {
                    __int128 sn = static_cast<__int128>(n);
                    __int128 q = sn / static_cast<int64_t>(d), rm = sn % static_cast<int64_t>(d);
                    if (q > INT64_MAX || q < INT64_MIN) Raise(X64StopReason::DivideError, "idiv overflow", kX64StatusIntegerOverflow);
                    cpu_.gpr[R::RAX] = static_cast<uint64_t>(q);
                    cpu_.gpr[R::RDX] = static_cast<uint64_t>(rm);
                } else {
                    unsigned __int128 q = n / d, rm = n % d;
                    if (q >> 64) Raise(X64StopReason::DivideError, "div overflow", kX64StatusIntegerOverflow);
                    cpu_.gpr[R::RAX] = static_cast<uint64_t>(q);
                    cpu_.gpr[R::RDX] = static_cast<uint64_t>(rm);
                }
                return;
            }
            const int bits = size * 8;
            uint64_t n = size == 1 ? GetReg(2, R::RAX) : ((GetReg(size, R::RDX) << bits) | GetReg(size, R::RAX));
            uint64_t q = 0, rm = 0;
            if (sign) {
                int64_t sn = size == 1 ? static_cast<int16_t>(n) : SignExtend(n, size * 2);
                int64_t sd = SignExtend(d, size);
                int64_t sq = sn / sd;
                if (sq != SignExtend(static_cast<uint64_t>(sq) & Mask(size), size)) Raise(X64StopReason::DivideError, "idiv overflow", kX64StatusIntegerOverflow);
                q = static_cast<uint64_t>(sq);
                rm = static_cast<uint64_t>(sn % sd);
            } else {
                q = n / d;
                rm = n % d;
                if (q > Mask(size)) Raise(X64StopReason::DivideError, "div overflow", kX64StatusIntegerOverflow);
            }
            if (size == 1) {
                SetReg(2, R::RAX, ((rm & 0xFF) << 8) | (q & 0xFF));
            } else {
                SetReg(size, R::RAX, q);
                SetReg(size, R::RDX, rm);
            }
            return;
        }
    }
}

void X64HybridExecutor::Interp::StringOp(uint8_t op) {
    using R = X64CpuState;
    const int size = (op & 1) ? OpSize() : 1;
    const int64_t step = cpu_.Flag(x64flags::DF) ? -size : size;
    const bool repeated = rep_ || repne_;
    const bool compares = op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF;
    auto once = [&]() {
        switch (op) {
            case 0xA4: case 0xA5: // MOVS
                Store(cpu_.gpr[R::RDI], Load(cpu_.gpr[R::RSI], size), size);
                cpu_.gpr[R::RSI] += step;
                cpu_.gpr[R::RDI] += step;
                break;
            case 0xA6: case 0xA7: // CMPS
                Sub(Load(cpu_.gpr[R::RSI], size), Load(cpu_.gpr[R::RDI], size), false, size);
                cpu_.gpr[R::RSI] += step;
                cpu_.gpr[R::RDI] += step;
                break;
            case 0xAA: case 0xAB: // STOS
                Store(cpu_.gpr[R::RDI], GetReg(size, R::RAX), size);
                cpu_.gpr[R::RDI] += step;
                break;
            case 0xAC: case 0xAD: // LODS
                SetReg(size, R::RAX, Load(cpu_.gpr[R::RSI], size));
                cpu_.gpr[R::RSI] += step;
                break;
            default: // SCAS
                Sub(GetReg(size, R::RAX), Load(cpu_.gpr[R::RDI], size), false, size);
                cpu_.gpr[R::RDI] += step;
                break;
        }
    };
    if (!repeated) {
        once();
        return;
    }
    // REP runs to completion as one step. Fast path: forward REP STOSB/MOVSB on mapped memory.
    while (cpu_.gpr[R::RCX] != 0) {
        once();
        --cpu_.gpr[R::RCX];
        if (compares) {
            bool zf = cpu_.Flag(x64flags::ZF);
            if ((rep_ && !zf) || (repne_ && zf)) break;
        }
    }
}

void X64HybridExecutor::Interp::Cpuid() {
    using R = X64CpuState;
    // An x86-64 CPU with SSE..SSE4.2, POPCNT and AVX (VEX 128/256, OSXSAVE with XCR0 = x87|SSE|AVX):
    // AoMRT_s.exe is built with /arch:AVX and runs VEX code in its static initializers (first one
    // at 0x1400f9350). No AVX2/F16C/BMI: the decoder does not implement
    // them. FMA3 runs (x64_guest_math.cpp needs it) but is not announced: a program asks for it together with AVX2.
    // Interpreter capability, not game behaviour: it describes what this decoder executes.
    const uint32_t leaf = static_cast<uint32_t>(cpu_.gpr[R::RAX]);
    const uint32_t sub = static_cast<uint32_t>(cpu_.gpr[R::RCX]);
    uint32_t a = 0, b = 0, c = 0, d = 0;
    (void)sub;
    switch (leaf) {
        case 0:
            a = 7;
            b = 0x756E6547; d = 0x49656E69; c = 0x6C65746E; // "GenuineIntel"
            break;
        case 1:
            a = 0x000306C3; // family 6
            // EBX: bits 23:16 = 1 logical processor per package (HTT, EDX bit 28, stays off: no SMT on Apple
            // Silicon); bits 15:8 = CLFLUSH line size in 8-byte units, the host's real cache line (128 bytes
            // on M-series, hw.cachelinesize), the same size GetLogicalProcessorInformation reports.
            b = 0x00010000u | (X64HostCacheLineSize() / 8) << 8;
            c = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23) | (1u << 27) |
                (1u << 28); // SSE3 SSSE3 CX16 SSE4.1 SSE4.2 POPCNT OSXSAVE AVX
            d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26); // FPU TSC CX8 CMOV MMX FXSR SSE SSE2
            break;
        case 0x80000000u: a = 0x80000001u; break;
        case 0x80000001u: c = 1u << 0; d = (1u << 29) | (1u << 11); break; // LAHF64, LM, SYSCALL
        default: break; // leaf 7 and others: no extended features
    }
    cpu_.gpr[R::RAX] = a;
    cpu_.gpr[R::RBX] = b;
    cpu_.gpr[R::RCX] = c;
    cpu_.gpr[R::RDX] = d;
}

namespace {

// ---- SIMD helpers (lane access + x86 floating-point semantics on the host FPU) ----
template <class T> T LaneGet(const uint8_t* p, int i) { T v; std::memcpy(&v, p + sizeof(T) * i, sizeof(T)); return v; }
template <class T> void LaneSet(uint8_t* p, int i, T v) { std::memcpy(p + sizeof(T) * i, &v, sizeof(T)); }

template <class T> struct FpBits;
template <> struct FpBits<float> { using U = uint32_t; static constexpr U kQuiet = 0x00400000u; static constexpr U kIndef = 0xFFC00000u; };
template <> struct FpBits<double> { using U = uint64_t; static constexpr U kQuiet = 0x0008000000000000ull; static constexpr U kIndef = 0xFFF8000000000000ull; };

template <class T> T FromBits(typename FpBits<T>::U u) { T v; std::memcpy(&v, &u, sizeof(T)); return v; }
template <class T> typename FpBits<T>::U ToBits(T v) { typename FpBits<T>::U u; std::memcpy(&u, &v, sizeof(T)); return u; }
template <class T> T Quiet(T v) { return FromBits<T>(ToBits(v) | FpBits<T>::kQuiet); }

// x86 SSE result for a NaN-producing operation: the first NaN source (quieted), otherwise the
// default "indefinite" QNaN (sign set), unlike ARM's positive default NaN.
template <class T> T FixNaN(T r, T a, T b) {
    if (!std::isnan(r)) return r;
    if (std::isnan(a)) return Quiet(a);
    if (std::isnan(b)) return Quiet(b);
    return FromBits<T>(FpBits<T>::kIndef);
}

// op: 0 add, 1 mul, 4 sub, 5 min, 6 div, 7 max (low 3 bits of the 0x58..0x5F opcode, sqrt aside).
template <class T> T FpArith(int op, T a, T b) {
    switch (op) {
        case 0: return FixNaN<T>(a + b, a, b);
        case 1: return FixNaN<T>(a * b, a, b);
        case 4: return FixNaN<T>(a - b, a, b);
        case 5: return (a < b) ? a : b; // MIN: NaN or equal -> second source
        case 6: return FixNaN<T>(a / b, a, b);
        default: return (a > b) ? a : b; // MAX
    }
}

template <class T> T FpSqrt(T v) {
    if (std::isnan(v)) return Quiet(v);
    if (v < 0) return FromBits<T>(FpBits<T>::kIndef);
    return std::sqrt(v);
}

// RSQRTPS / RCPPS (and SS): the table of Intel's processors, which Rosetta reproduces, in closed form (every step of it checked
// by tools/x64_certify.cpp). The source mantissa is cut to 10 bits (rsqrt) or 11 (rcp), the result is the one of the middle of
// that step, rounded to 12 bits. A denormal source counts as a zero and a denormal result becomes one.
float FpApprox(bool rsqrt, float v) {
    const uint32_t x = ToBits(v), ax = x & 0x7FFFFFFFu, sign = x & 0x80000000u;
    if (ax > 0x7F800000u) return Quiet(v);
    if (ax < 0x00800000u) return FromBits<float>(sign | 0x7F800000u);
    if (rsqrt && sign) return FromBits<float>(FpBits<float>::kIndef);
    if (ax == 0x7F800000u) return FromBits<float>(sign);
    const float mid = FromBits<float>(rsqrt ? (x & ~0x1FFFu) | 0x1000u : (x & ~0xFFFu) | 0x800u);
    const float q = 1.0f / (rsqrt ? std::sqrt(mid) : mid);
    // One step of rcp (mantissa 0x7C0000) lies just below half a unit and the float quotient just on it: cut it instead.
    const uint32_t r = (ToBits(q) - (!rsqrt && std::fma(-q, mid, 1.0f) < 0 ? 1 : 0) + 0x400u) & ~0x7FFu;
    return FromBits<float>(r & 0x7F800000u ? r : sign);
}

// Rounding by MXCSR.RC (0 nearest-even, 1 down, 2 up, 3 toward zero).
template <class T> T RoundRc(T v, int rc) {
    switch (rc & 3) {
        case 0: return std::nearbyint(v); // host default mode: nearest-even
        case 1: return std::floor(v);
        case 2: return std::ceil(v);
        default: return std::trunc(v);
    }
}

// Float -> int32/int64 with x86 "integer indefinite" for NaN and out-of-range values.
template <class T> int64_t CvtToInt(T v, int bits, int rc, bool truncate) {
    if (std::isnan(v)) return bits == 32 ? INT32_MIN : INT64_MIN;
    const T r = truncate ? std::trunc(v) : RoundRc(v, rc);
    if (bits == 32) {
        if (r >= static_cast<T>(2147483648.0) || r < static_cast<T>(-2147483648.0)) return INT32_MIN;
        return static_cast<int64_t>(r);
    }
    if (r >= static_cast<T>(9223372036854775808.0) || r < static_cast<T>(-9223372036854775808.0)) return INT64_MIN;
    return static_cast<int64_t>(r);
}

// CMPPS/CMPSS predicate (0..31, VEX encoding); legacy encodings use 0..7.
template <class T> bool FpCompare(int pred, T a, T b) {
    const bool un = std::isnan(a) || std::isnan(b);
    bool r = false;
    switch (pred & 7) {
        case 0: r = !un && a == b; break;   // EQ
        case 1: r = !un && a < b; break;    // LT
        case 2: r = !un && a <= b; break;   // LE
        case 3: r = un; break;              // UNORD
        case 4: r = un || a != b; break;    // NEQ
        case 5: r = un || !(a < b); break;  // NLT
        case 6: r = un || !(a <= b); break; // NLE
        default: r = !un; break;            // ORD
    }
    if (pred & 8) { // EQ_UQ, NGE, NGT, FALSE, NEQ_OQ, GE, GT, TRUE
        switch (pred & 7) {
            case 0: r = un || a == b; break;
            case 1: r = un || !(a >= b); break;
            case 2: r = un || !(a > b); break;
            case 3: r = false; break;
            case 4: r = !un && a != b; break;
            case 5: r = !un && a >= b; break;
            case 6: r = !un && a > b; break;
            default: r = true; break;
        }
    }
    return r;
}

int64_t SatS(int64_t v, int bits) {
    const int64_t hi = (1ll << (bits - 1)) - 1, lo = -(1ll << (bits - 1));
    return v > hi ? hi : (v < lo ? lo : v);
}
int64_t SatU(int64_t v, int bits) {
    const int64_t hi = (1ll << bits) - 1;
    return v > hi ? hi : (v < 0 ? 0 : v);
}

} // namespace

// Executes one SSE..SSE4.2 / AVX instruction. map: 1 = 0F, 2 = 0F38, 3 = 0F3A. Legacy encodings:
// destination = first source = ModRM.reg, ymm bits 128..255 preserved. VEX: first source = vvvv,
// 128-bit results zero bits 128..255 (VLMAX), L selects 256-bit operation.
void X64HybridExecutor::Interp::Simd(int map, uint8_t op, bool vex, int vvvv, bool l256) {
    using R = X64CpuState;
    const int pp = vex ? vex_pp_ : (repne_ ? 3 : (rep_ ? 2 : (opsz16_ ? 1 : 0)));
    if (map == 1 && op == 0x77) { // VZEROUPPER / VZEROALL (VEX); EMMS (legacy): no ModRM
        if (vex) {
            for (int i = 0; i < 16; ++i) std::memset(Xmm(i) + (l256 ? 0 : 16), 0, l256 ? 32 : 16);
        }
        return;
    }
    DecodeModRM();
    const int w = (vex && l256) ? 32 : 16;
    const int lanes = w / 16;
    const int d = reg_;
    const int s1 = vex ? vvvv : reg_;
    uint8_t a[32], b[32] = {}, r[32] = {};
    std::memcpy(a, Xmm(s1), 32);
    auto load2 = [&](int n) { // second source: register or n bytes of memory
        if (RmIsReg()) std::memcpy(b, Xmm(rm_), 32);
        else LoadBytes(Ea(), b, static_cast<size_t>(n));
    };
    auto commit = [&](const uint8_t* res, int n) { // n = significant result bytes (16 or 32)
        uint8_t* dst = Xmm(d);
        if (vex) {
            std::memcpy(dst, res, n);
            std::memset(dst + n, 0, 32 - n);
        } else {
            std::memcpy(dst, res, 16);
        }
    };
    auto commit_rm = [&](const uint8_t* res, int n) { // register destination in ModRM.rm
        uint8_t* dst = Xmm(rm_);
        if (vex) {
            std::memcpy(dst, res, n);
            std::memset(dst + n, 0, 32 - n);
        } else {
            std::memcpy(dst, res, 16);
        }
    };
    auto store_or_rm = [&](const uint8_t* src, int n) { // move to xmm/m
        if (RmIsReg()) commit_rm(src, n);
        else StoreBytes(Ea(), src, static_cast<size_t>(n));
    };
    auto need_pp = [&](int want) { if (pp != want) Unsupported(); };
    const int rc = (cpu_.mxcsr >> 13) & 3;

    if (map == 1) {
        switch (op) {
            case 0x10: case 0x11: { // MOVUPS/MOVUPD/MOVSS/MOVSD
                if (pp <= 1) {
                    if (op == 0x10) { load2(w); commit(b, w); }
                    else store_or_rm(Xmm(d), w);
                    return;
                }
                const int n = pp == 2 ? 4 : 8;
                if (op == 0x10) {
                    if (RmIsReg()) {
                        if (vex) { std::memcpy(r, a, 16); std::memcpy(r, Xmm(rm_), n); commit(r, 16); }
                        else std::memcpy(Xmm(d), Xmm(rm_), n);
                    } else {
                        LoadBytes(Ea(), r, n); // memory form zeroes the rest of the 128 bits
                        if (vex) commit(r, 16);
                        else std::memcpy(Xmm(d), r, 16);
                    }
                } else {
                    if (RmIsReg()) {
                        if (vex) { std::memcpy(r, a, 16); std::memcpy(r, Xmm(d), n); commit_rm(r, 16); }
                        else std::memcpy(Xmm(rm_), Xmm(d), n);
                    } else {
                        StoreBytes(Ea(), Xmm(d), n);
                    }
                }
                return;
            }
            case 0x12: case 0x13: case 0x16: case 0x17: {
                const bool high = op >= 0x16;
                if (op == 0x13 || op == 0x17) { // MOVLPS/MOVLPD/MOVHPS/MOVHPD m64, xmm
                    if (RmIsReg() || pp > 1) Unsupported();
                    StoreBytes(Ea(), Xmm(d) + (high ? 8 : 0), 8);
                    return;
                }
                if (pp == 3 && op == 0x12) { // MOVDDUP
                    load2(lanes == 2 ? 32 : 8);
                    for (int l = 0; l < lanes; ++l) { std::memcpy(r + 16 * l, b + 16 * l, 8); std::memcpy(r + 16 * l + 8, b + 16 * l, 8); }
                    commit(r, w);
                    return;
                }
                if (pp == 2) { // MOVSLDUP / MOVSHDUP
                    load2(w);
                    for (int i = 0; i < w / 8; ++i) {
                        const uint32_t v = LaneGet<uint32_t>(b, 2 * i + (high ? 1 : 0));
                        LaneSet<uint32_t>(r, 2 * i, v);
                        LaneSet<uint32_t>(r, 2 * i + 1, v);
                    }
                    commit(r, w);
                    return;
                }
                std::memcpy(r, a, 16);
                if (RmIsReg()) {
                    if (pp != 0) Unsupported();
                    if (high) std::memcpy(r + 8, Xmm(rm_), 8);  // MOVLHPS
                    else std::memcpy(r, Xmm(rm_) + 8, 8);       // MOVHLPS
                } else {
                    LoadBytes(Ea(), r + (high ? 8 : 0), 8);
                }
                commit(r, 16);
                return;
            }
            case 0x14: case 0x15: { // UNPCKLPS/PD, UNPCKHPS/PD
                load2(w);
                const int hi = op == 0x15 ? 8 : 0;
                for (int l = 0; l < lanes; ++l) {
                    const uint8_t* x = a + 16 * l + hi;
                    const uint8_t* y = b + 16 * l + hi;
                    uint8_t* o = r + 16 * l;
                    if (pp == 0) {
                        std::memcpy(o, x, 4); std::memcpy(o + 4, y, 4); std::memcpy(o + 8, x + 4, 4); std::memcpy(o + 12, y + 4, 4);
                    } else {
                        std::memcpy(o, x, 8); std::memcpy(o + 8, y, 8);
                    }
                }
                commit(r, w);
                return;
            }
            case 0x28: load2(w); commit(b, w); return;            // MOVAPS/MOVAPD
            case 0x29: case 0x2B: store_or_rm(Xmm(d), w); return; // MOVAPS store, MOVNTPS
            case 0x2A: { // CVTSI2SS/SD xmm, r/m32/64
                if (pp < 2) Unsupported();
                const int n = RexW() ? 8 : 4;
                const int64_t v = SignExtend(ReadRM(n), n);
                std::memcpy(r, a, 16);
                if (pp == 2) LaneSet<float>(r, 0, static_cast<float>(v));
                else LaneSet<double>(r, 0, static_cast<double>(v));
                commit(r, 16);
                return;
            }
            case 0x2C: case 0x2D: { // CVTTSS2SI / CVTSS2SI / SD variants -> r32/64
                if (pp < 2) Unsupported();
                load2(pp == 2 ? 4 : 8);
                const int bits = RexW() ? 64 : 32;
                const bool trunc = op == 0x2C;
                const int64_t v = pp == 2 ? CvtToInt<float>(LaneGet<float>(b, 0), bits, rc, trunc)
                                          : CvtToInt<double>(LaneGet<double>(b, 0), bits, rc, trunc);
                SetReg(bits / 8, d, static_cast<uint64_t>(v));
                return;
            }
            case 0x2E: case 0x2F: { // UCOMISS/COMISS/UCOMISD/COMISD
                // Two operands even under VEX: the first is ModRM.reg, VEX.vvvv is reserved (1111b), not a source.
                if (pp > 1) Unsupported();
                load2(pp == 0 ? 4 : 8);
                const uint8_t* const p = Xmm(d);
                bool un, lt, eq;
                if (pp == 0) { float x = LaneGet<float>(p, 0), y = LaneGet<float>(b, 0); un = std::isnan(x) || std::isnan(y); lt = x < y; eq = x == y; }
                else { double x = LaneGet<double>(p, 0), y = LaneGet<double>(b, 0); un = std::isnan(x) || std::isnan(y); lt = x < y; eq = x == y; }
                cpu_.rflags &= ~x64flags::kArith;
                if (un) { cpu_.SetFlag(x64flags::ZF, true); cpu_.SetFlag(x64flags::PF, true); cpu_.SetFlag(x64flags::CF, true); }
                else { cpu_.SetFlag(x64flags::ZF, eq); cpu_.SetFlag(x64flags::CF, lt); }
                return;
            }
            case 0x50: { // MOVMSKPS/PD
                if (!RmIsReg() || pp > 1) Unsupported();
                uint32_t m = 0;
                const uint8_t* x = Xmm(rm_);
                if (pp == 0) for (int i = 0; i < w / 4; ++i) m |= (LaneGet<uint32_t>(x, i) >> 31) << i;
                else for (int i = 0; i < w / 8; ++i) m |= static_cast<uint32_t>(LaneGet<uint64_t>(x, i) >> 63) << i;
                SetReg(4, d, m);
                return;
            }
            case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
                const int fop = op & 7;
                if (pp <= 1) { // packed
                    load2(w);
                    if (pp == 0) for (int i = 0; i < w / 4; ++i) {
                        const float x = LaneGet<float>(a, i), y = LaneGet<float>(b, i);
                        LaneSet<float>(r, i, op == 0x51 ? FpSqrt(y) : FpArith<float>(fop, x, y));
                    }
                    else for (int i = 0; i < w / 8; ++i) {
                        const double x = LaneGet<double>(a, i), y = LaneGet<double>(b, i);
                        LaneSet<double>(r, i, op == 0x51 ? FpSqrt(y) : FpArith<double>(fop, x, y));
                    }
                    commit(r, w);
                } else { // scalar
                    load2(pp == 2 ? 4 : 8);
                    std::memcpy(r, a, 16);
                    if (pp == 2) {
                        const float x = LaneGet<float>(a, 0), y = LaneGet<float>(b, 0);
                        LaneSet<float>(r, 0, op == 0x51 ? FpSqrt(y) : FpArith<float>(fop, x, y));
                    } else {
                        const double x = LaneGet<double>(a, 0), y = LaneGet<double>(b, 0);
                        LaneSet<double>(r, 0, op == 0x51 ? FpSqrt(y) : FpArith<double>(fop, x, y));
                    }
                    commit(r, 16);
                }
                return;
            }
            case 0x7C: case 0x7D: { // HADDPD / HSUBPD (66), HADDPS / HSUBPS (F2): pairwise within each 128-bit lane
                if (pp != 1 && pp != 3) Unsupported();
                const int fop = op == 0x7C ? 0 : 4;
                load2(w);
                for (int l = 0; l < lanes; ++l) {
                    const uint8_t* x = a + 16 * l;
                    const uint8_t* y = b + 16 * l;
                    uint8_t* o = r + 16 * l;
                    if (pp == 3) {
                        LaneSet<float>(o, 0, FpArith<float>(fop, LaneGet<float>(x, 0), LaneGet<float>(x, 1)));
                        LaneSet<float>(o, 1, FpArith<float>(fop, LaneGet<float>(x, 2), LaneGet<float>(x, 3)));
                        LaneSet<float>(o, 2, FpArith<float>(fop, LaneGet<float>(y, 0), LaneGet<float>(y, 1)));
                        LaneSet<float>(o, 3, FpArith<float>(fop, LaneGet<float>(y, 2), LaneGet<float>(y, 3)));
                    } else {
                        LaneSet<double>(o, 0, FpArith<double>(fop, LaneGet<double>(x, 0), LaneGet<double>(x, 1)));
                        LaneSet<double>(o, 1, FpArith<double>(fop, LaneGet<double>(y, 0), LaneGet<double>(y, 1)));
                    }
                }
                commit(r, w);
                return;
            }
            case 0xD0: { // ADDSUBPD (66), ADDSUBPS (F2): even elements subtract, odd elements add
                if (pp != 1 && pp != 3) Unsupported();
                load2(w);
                if (pp == 3) {
                    for (int i = 0; i < w / 4; ++i)
                        LaneSet<float>(r, i, FpArith<float>((i & 1) ? 0 : 4, LaneGet<float>(a, i), LaneGet<float>(b, i)));
                } else {
                    for (int i = 0; i < w / 8; ++i)
                        LaneSet<double>(r, i, FpArith<double>((i & 1) ? 0 : 4, LaneGet<double>(a, i), LaneGet<double>(b, i)));
                }
                commit(r, w);
                return;
            }
            case 0x52: case 0x53: { // RSQRTPS / VRSQRTPS / RSQRTSS / VRSQRTSS (0x52), RCPPS / VRCPPS / RCPSS / VRCPSS (0x53)
                if (pp != 0 && pp != 2) Unsupported();
                auto eval = [op](float y) -> float { return FpApprox(op == 0x52, y); };
                if (pp == 0) {
                    load2(w);
                    for (int i = 0; i < w / 4; ++i) LaneSet<float>(r, i, eval(LaneGet<float>(b, i)));
                    commit(r, w);
                } else {
                    load2(4);
                    std::memcpy(r, a, 16);
                    LaneSet<float>(r, 0, eval(LaneGet<float>(b, 0)));
                    commit(r, 16);
                }
                return;
            }
            case 0x54: case 0x55: case 0x56: case 0x57: // ANDPS ANDNPS ORPS XORPS (+PD)
                if (pp > 1) Unsupported();
                load2(w);
                for (int i = 0; i < w; ++i) {
                    switch (op) {
                        case 0x54: r[i] = a[i] & b[i]; break;
                        case 0x55: r[i] = static_cast<uint8_t>(~a[i] & b[i]); break;
                        case 0x56: r[i] = a[i] | b[i]; break;
                        default: r[i] = a[i] ^ b[i]; break;
                    }
                }
                commit(r, w);
                return;
            case 0x5A: { // CVTPS2PD / CVTPD2PS / CVTSS2SD / CVTSD2SS
                if (pp == 0) {
                    load2(w / 2);
                    for (int i = 0; i < w / 8; ++i) {
                        const float f = LaneGet<float>(b, i);
                        LaneSet<double>(r, i, static_cast<double>(std::isnan(f) ? Quiet(f) : f));
                    }
                    commit(r, w);
                } else if (pp == 1) {
                    load2(w);
                    for (int i = 0; i < w / 8; ++i) {
                        const double v = LaneGet<double>(b, i);
                        LaneSet<float>(r, i, std::isnan(v) ? static_cast<float>(Quiet(v)) : static_cast<float>(v));
                    }
                    commit(r, 16);
                } else if (pp == 2) {
                    load2(4);
                    std::memcpy(r, a, 16);
                    const float f = LaneGet<float>(b, 0);
                    LaneSet<double>(r, 0, static_cast<double>(std::isnan(f) ? Quiet(f) : f));
                    commit(r, 16);
                } else {
                    load2(8);
                    std::memcpy(r, a, 16);
                    const double v = LaneGet<double>(b, 0);
                    LaneSet<float>(r, 0, static_cast<float>(std::isnan(v) ? Quiet(v) : v));
                    commit(r, 16);
                }
                return;
            }
            case 0x5B: { // CVTDQ2PS / CVTPS2DQ / CVTTPS2DQ
                if (pp == 3) Unsupported();
                load2(w);
                for (int i = 0; i < w / 4; ++i) {
                    if (pp == 0) LaneSet<float>(r, i, static_cast<float>(LaneGet<int32_t>(b, i)));
                    else LaneSet<int32_t>(r, i, static_cast<int32_t>(CvtToInt<float>(LaneGet<float>(b, i), 32, rc, pp == 2)));
                }
                commit(r, w);
                return;
            }
            case 0xE6: { // CVTTPD2DQ (66) / CVTDQ2PD (F3) / CVTPD2DQ (F2)
                if (pp == 0) Unsupported();
                if (pp == 2) {
                    load2(w / 2);
                    for (int i = 0; i < w / 8; ++i) LaneSet<double>(r, i, static_cast<double>(LaneGet<int32_t>(b, i)));
                    commit(r, w);
                } else {
                    load2(w);
                    for (int i = 0; i < w / 8; ++i) LaneSet<int32_t>(r, i, static_cast<int32_t>(CvtToInt<double>(LaneGet<double>(b, i), 32, rc, pp == 1)));
                    commit(r, 16);
                }
                return;
            }
            case 0xC2: { // CMPPS/PD/SS/SD
                const bool scalar = pp >= 2;
                const int n = scalar ? (pp == 2 ? 4 : 8) : w;
                if (RmIsReg()) std::memcpy(b, Xmm(rm_), 32);
                const int pred = F8() & (vex ? 31 : 7);
                if (!RmIsReg()) LoadBytes(Ea(), b, n);
                const bool dbl = pp == 1 || pp == 3;
                const int count = scalar ? 1 : (dbl ? w / 8 : w / 4);
                if (scalar) std::memcpy(r, a, 16);
                for (int i = 0; i < count; ++i) {
                    if (dbl) LaneSet<uint64_t>(r, i, FpCompare<double>(pred, LaneGet<double>(a, i), LaneGet<double>(b, i)) ? ~0ull : 0);
                    else LaneSet<uint32_t>(r, i, FpCompare<float>(pred, LaneGet<float>(a, i), LaneGet<float>(b, i)) ? ~0u : 0);
                }
                commit(r, scalar ? 16 : w);
                return;
            }
            case 0xC6: { // SHUFPS / SHUFPD
                if (pp > 1) Unsupported();
                if (RmIsReg()) std::memcpy(b, Xmm(rm_), 32);
                const uint8_t imm = F8();
                if (!RmIsReg()) LoadBytes(Ea(), b, w);
                for (int l = 0; l < lanes; ++l) {
                    const uint8_t* x = a + 16 * l;
                    const uint8_t* y = b + 16 * l;
                    uint8_t* o = r + 16 * l;
                    if (pp == 0) {
                        LaneSet<uint32_t>(o, 0, LaneGet<uint32_t>(x, imm & 3));
                        LaneSet<uint32_t>(o, 1, LaneGet<uint32_t>(x, (imm >> 2) & 3));
                        LaneSet<uint32_t>(o, 2, LaneGet<uint32_t>(y, (imm >> 4) & 3));
                        LaneSet<uint32_t>(o, 3, LaneGet<uint32_t>(y, (imm >> 6) & 3));
                    } else {
                        LaneSet<uint64_t>(o, 0, LaneGet<uint64_t>(x, (imm >> (2 * l)) & 1));
                        LaneSet<uint64_t>(o, 1, LaneGet<uint64_t>(y, (imm >> (2 * l + 1)) & 1));
                    }
                }
                commit(r, w);
                return;
            }
            case 0x6E: { // MOVD/MOVQ xmm, r/m
                need_pp(1);
                const int n = RexW() ? 8 : 4;
                const uint64_t v = ReadRM(n);
                std::memcpy(r, &v, n);
                if (vex) commit(r, 16);
                else std::memcpy(Xmm(d), r, 16);
                return;
            }
            case 0x7E: {
                if (pp == 2) { // MOVQ xmm, xmm/m64
                    load2(8);
                    std::memcpy(r, b, 8);
                    if (vex) commit(r, 16);
                    else std::memcpy(Xmm(d), r, 16);
                    return;
                }
                need_pp(1); // MOVD/MOVQ r/m, xmm
                const int n = RexW() ? 8 : 4;
                uint64_t v = 0;
                std::memcpy(&v, Xmm(d), n);
                WriteRM(n, v);
                return;
            }
            case 0xD6: { // MOVQ xmm/m64, xmm
                need_pp(1);
                if (RmIsReg()) {
                    std::memcpy(r, Xmm(d), 8);
                    if (vex) commit_rm(r, 16);
                    else std::memcpy(Xmm(rm_), r, 16);
                } else {
                    StoreBytes(Ea(), Xmm(d), 8);
                }
                return;
            }
            case 0x6F: // MOVDQA (66) / MOVDQU (F3)
                if (pp != 1 && pp != 2) Unsupported();
                load2(w);
                commit(b, w);
                return;
            case 0x7F: case 0xE7: // MOVDQA/MOVDQU store, MOVNTDQ
                if (op == 0x7F && pp != 1 && pp != 2) Unsupported();
                if (op == 0xE7) need_pp(1);
                store_or_rm(Xmm(d), w);
                return;
            case 0x70: { // PSHUFD / PSHUFHW / PSHUFLW
                if (pp == 0) Unsupported();
                if (RmIsReg()) std::memcpy(b, Xmm(rm_), 32);
                const uint8_t imm = F8();
                if (!RmIsReg()) LoadBytes(Ea(), b, w);
                for (int l = 0; l < lanes; ++l) {
                    const uint8_t* x = b + 16 * l;
                    uint8_t* o = r + 16 * l;
                    if (pp == 1) {
                        for (int i = 0; i < 4; ++i) LaneSet<uint32_t>(o, i, LaneGet<uint32_t>(x, (imm >> (2 * i)) & 3));
                    } else {
                        const int base = pp == 2 ? 4 : 0; // HW shuffles words 4..7, LW words 0..3
                        std::memcpy(o, x, 16);
                        for (int i = 0; i < 4; ++i) LaneSet<uint16_t>(o, base + i, LaneGet<uint16_t>(x, base + ((imm >> (2 * i)) & 3)));
                    }
                }
                commit(r, w);
                return;
            }
            case 0x71: case 0x72: case 0x73: { // shift by immediate; VEX: vvvv is the destination
                need_pp(1);
                if (!RmIsReg()) Unsupported();
                const uint8_t imm = F8();
                const uint8_t* x = Xmm(rm_);
                const int kind = reg_ & 7; // 2 SRL, 4 SRA, 6 SLL, 3 SRLDQ, 7 SLLDQ
                const int es = op == 0x71 ? 2 : (op == 0x72 ? 4 : 8);
                if (op == 0x73 && (kind == 3 || kind == 7)) {
                    const int sh = imm > 16 ? 16 : imm;
                    for (int l = 0; l < lanes; ++l) {
                        for (int i = 0; i < 16; ++i) {
                            const int from = kind == 3 ? i + sh : i - sh;
                            r[16 * l + i] = (from >= 0 && from < 16) ? x[16 * l + from] : 0;
                        }
                    }
                } else {
                    if (kind != 2 && kind != 4 && kind != 6) Unsupported();
                    if (kind == 4 && es == 8) Unsupported();
                    for (int i = 0; i < w / es; ++i) {
                        uint64_t v = 0;
                        std::memcpy(&v, x + es * i, es);
                        const unsigned bits = static_cast<unsigned>(es * 8);
                        if (kind == 2) v = imm >= bits ? 0 : v >> imm;
                        else if (kind == 6) v = imm >= bits ? 0 : v << imm;
                        else v = static_cast<uint64_t>(SignExtend(v, es) >> (imm >= bits ? bits - 1 : imm));
                        std::memcpy(r + es * i, &v, es);
                    }
                }
                uint8_t* dst = Xmm(vex ? vvvv : rm_);
                if (vex) { std::memcpy(dst, r, w); std::memset(dst + w, 0, 32 - w); }
                else std::memcpy(dst, r, 16);
                return;
            }
            case 0xC4: { // PINSRW xmm, r32/m16, imm8
                need_pp(1);
                const uint64_t v = RmIsReg() ? GetReg(4, rm_) : 0;
                const uint8_t imm = F8();
                const uint16_t word = static_cast<uint16_t>(RmIsReg() ? v : Load(Ea(), 2));
                std::memcpy(r, a, 16);
                LaneSet<uint16_t>(r, imm & 7, word);
                commit(r, 16);
                return;
            }
            case 0xC5: { // PEXTRW r32, xmm, imm8
                need_pp(1);
                if (!RmIsReg()) Unsupported();
                const uint8_t imm = F8();
                SetReg(4, d, LaneGet<uint16_t>(Xmm(rm_), imm & 7));
                return;
            }
            case 0xD7: { // PMOVMSKB
                need_pp(1);
                if (!RmIsReg()) Unsupported();
                uint32_t m = 0;
                for (int i = 0; i < w; ++i) m |= static_cast<uint32_t>(Xmm(rm_)[i] >> 7) << i;
                SetReg(4, d, m);
                return;
            }
            default: break;
        }
        // Packed integer ops on 66-prefixed 0F 6x / Dx / Ex / Fx.
        if (pp != 1) Unsupported();
        load2(w);
        auto lanewise = [&](int es, auto fn) {
            for (int i = 0; i < w / es; ++i) {
                uint64_t x = 0, y = 0;
                std::memcpy(&x, a + es * i, es);
                std::memcpy(&y, b + es * i, es);
                const uint64_t v = fn(x, y);
                std::memcpy(r + es * i, &v, es);
            }
        };
        auto shift_count = [&]() { uint64_t c; std::memcpy(&c, b, 8); return c; };
        switch (op) {
            case 0x60: case 0x61: case 0x62: case 0x6C: case 0x68: case 0x69: case 0x6A: case 0x6D: {
                const int es = (op == 0x60 || op == 0x68) ? 1 : ((op == 0x61 || op == 0x69) ? 2 : ((op == 0x62 || op == 0x6A) ? 4 : 8));
                const int hi = op >= 0x68 && op != 0x6C ? 8 : 0;
                for (int l = 0; l < lanes; ++l) {
                    for (int i = 0, o = 0; o < 16; i += es) {
                        std::memcpy(r + 16 * l + o, a + 16 * l + hi + i, es); o += es;
                        std::memcpy(r + 16 * l + o, b + 16 * l + hi + i, es); o += es;
                    }
                }
                break;
            }
            case 0x63: case 0x6B: case 0x67: { // PACKSSWB / PACKSSDW / PACKUSWB
                const int es = op == 0x6B ? 4 : 2;
                const int os = es / 2;
                for (int l = 0; l < lanes; ++l) {
                    const int n = 16 / es;
                    for (int i = 0; i < 2 * n; ++i) {
                        const uint8_t* srcp = (i < n ? a : b) + 16 * l + es * (i % n);
                        uint64_t raw = 0;
                        std::memcpy(&raw, srcp, es);
                        const int64_t v = SignExtend(raw, es);
                        const int64_t s = op == 0x67 ? SatU(v, 8) : SatS(v, os * 8);
                        std::memcpy(r + 16 * l + os * i, &s, os);
                    }
                }
                break;
            }
            case 0x64: case 0x65: case 0x66: { // PCMPGTB/W/D
                const int es = 1 << (op - 0x64);
                lanewise(es, [&](uint64_t x, uint64_t y) { return SignExtend(x, es) > SignExtend(y, es) ? ~0ull : 0ull; });
                break;
            }
            case 0x74: case 0x75: case 0x76: { // PCMPEQB/W/D
                const int es = 1 << (op - 0x74);
                lanewise(es, [](uint64_t x, uint64_t y) { return x == y ? ~0ull : 0ull; });
                break;
            }
            case 0xD1: case 0xD2: case 0xD3: case 0xE1: case 0xE2: case 0xF1: case 0xF2: case 0xF3: { // shifts by xmm
                const int es = (op & 3) == 1 ? 2 : ((op & 3) == 2 ? 4 : 8);
                const uint64_t c = shift_count();
                const unsigned bits = static_cast<unsigned>(es * 8);
                const int kind = op >> 4; // D = SRL, E = SRA, F = SLL
                for (int i = 0; i < w / es; ++i) {
                    uint64_t v = 0;
                    std::memcpy(&v, a + es * i, es);
                    if (kind == 0xD) v = c >= bits ? 0 : v >> c;
                    else if (kind == 0xF) v = c >= bits ? 0 : v << c;
                    else v = static_cast<uint64_t>(SignExtend(v, es) >> (c >= bits ? bits - 1 : c));
                    std::memcpy(r + es * i, &v, es);
                }
                break;
            }
            case 0xD4: lanewise(8, [](uint64_t x, uint64_t y) { return x + y; }); break;
            case 0xD5: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(static_cast<int16_t>(x) * static_cast<int16_t>(y)); }); break;
            case 0xD8: lanewise(1, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatU(static_cast<int64_t>(x) - static_cast<int64_t>(y), 8)); }); break;
            case 0xD9: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatU(static_cast<int64_t>(x) - static_cast<int64_t>(y), 16)); }); break;
            case 0xDA: lanewise(1, [](uint64_t x, uint64_t y) { return std::min(x, y); }); break;
            case 0xDB: lanewise(8, [](uint64_t x, uint64_t y) { return x & y; }); break;
            case 0xDC: lanewise(1, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatU(static_cast<int64_t>(x + y), 8)); }); break;
            case 0xDD: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatU(static_cast<int64_t>(x + y), 16)); }); break;
            case 0xDE: lanewise(1, [](uint64_t x, uint64_t y) { return std::max(x, y); }); break;
            case 0xDF: lanewise(8, [](uint64_t x, uint64_t y) { return ~x & y; }); break;
            case 0xE0: lanewise(1, [](uint64_t x, uint64_t y) { return (x + y + 1) >> 1; }); break;
            case 0xE3: lanewise(2, [](uint64_t x, uint64_t y) { return (x + y + 1) >> 1; }); break;
            case 0xE4: lanewise(2, [](uint64_t x, uint64_t y) { return (x * y) >> 16; }); break;
            case 0xE5: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>((static_cast<int16_t>(x) * static_cast<int16_t>(y)) >> 16); }); break;
            case 0xE8: lanewise(1, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatS(static_cast<int8_t>(x) - static_cast<int8_t>(y), 8)); }); break;
            case 0xE9: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatS(static_cast<int16_t>(x) - static_cast<int16_t>(y), 16)); }); break;
            case 0xEA: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<int16_t>(x) < static_cast<int16_t>(y) ? x : y; }); break;
            case 0xEB: lanewise(8, [](uint64_t x, uint64_t y) { return x | y; }); break;
            case 0xEC: lanewise(1, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatS(static_cast<int8_t>(x) + static_cast<int8_t>(y), 8)); }); break;
            case 0xED: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<uint64_t>(SatS(static_cast<int16_t>(x) + static_cast<int16_t>(y), 16)); }); break;
            case 0xEE: lanewise(2, [](uint64_t x, uint64_t y) { return static_cast<int16_t>(x) > static_cast<int16_t>(y) ? x : y; }); break;
            case 0xEF: lanewise(8, [](uint64_t x, uint64_t y) { return x ^ y; }); break;
            case 0xF4: lanewise(8, [](uint64_t x, uint64_t y) { return (x & 0xFFFFFFFFull) * (y & 0xFFFFFFFFull); }); break;
            case 0xF5: // PMADDWD
                for (int i = 0; i < w / 4; ++i) {
                    const int32_t v = LaneGet<int16_t>(a, 2 * i) * LaneGet<int16_t>(b, 2 * i) + LaneGet<int16_t>(a, 2 * i + 1) * LaneGet<int16_t>(b, 2 * i + 1);
                    LaneSet<int32_t>(r, i, v);
                }
                break;
            case 0xF6: // PSADBW
                for (int q = 0; q < w / 8; ++q) {
                    uint64_t sum = 0;
                    for (int i = 0; i < 8; ++i) sum += static_cast<uint64_t>(std::abs(a[8 * q + i] - b[8 * q + i]));
                    LaneSet<uint64_t>(r, q, sum);
                }
                break;
            case 0xF8: lanewise(1, [](uint64_t x, uint64_t y) { return x - y; }); break;
            case 0xF9: lanewise(2, [](uint64_t x, uint64_t y) { return x - y; }); break;
            case 0xFA: lanewise(4, [](uint64_t x, uint64_t y) { return x - y; }); break;
            case 0xFB: lanewise(8, [](uint64_t x, uint64_t y) { return x - y; }); break;
            case 0xFC: lanewise(1, [](uint64_t x, uint64_t y) { return x + y; }); break;
            case 0xFD: lanewise(2, [](uint64_t x, uint64_t y) { return x + y; }); break;
            case 0xFE: lanewise(4, [](uint64_t x, uint64_t y) { return x + y; }); break;
            default: Unsupported();
        }
        commit(r, w);
        return;
    }

    if (map == 2) { // 0F 38
        need_pp(1);
        if (vex && (op >> 4) >= 9 && (op >> 4) <= 0xB && (op & 15) >= 6) { // FMA3 (see the lifter for the opcode grid)
            const int k = op & 15, form = op >> 4;
            const bool dbl = rex_ & 8, scalar = k >= 9 && (k & 1);
            const int es = dbl ? 8 : 4;
            load2(scalar ? es : w);
            std::memcpy(r, Xmm(d), 32);
            const auto run = [&](auto zero, auto bits) {
                using F = decltype(zero);
                using U = decltype(bits);
                const U sign = U(1) << (8 * sizeof(U) - 1), quiet = sizeof(U) == 8 ? U(0x0008000000000000ull) : U(0x00400000u);
                for (int i = 0; i < (scalar ? 1 : w / es); ++i) {
                    U dst, src, rm;
                    std::memcpy(&dst, r + es * i, es);
                    std::memcpy(&src, a + es * i, es);
                    std::memcpy(&rm, b + es * i, es);
                    const U x = form == 9 ? dst : src, y = form == 0xA ? dst : rm, z = form == 9 ? src : form == 0xA ? rm : dst;
                    const bool np = k >= 0xC, nz = k == 6 ? !(i & 1) : k == 7 ? (i & 1) != 0 : k == 0xA || k == 0xB || k >= 0xE;
                    const auto f = [](U u) { F v; std::memcpy(&v, &u, sizeof v); return v; };
                    const F v = std::fma(f(np ? x ^ sign : x), f(y), f(nz ? z ^ sign : z));
                    U out;
                    std::memcpy(&out, &v, es);
                    if (std::isnan(v)) {
                        out = std::isnan(f(x)) ? x | quiet : std::isnan(f(y)) ? y | quiet : std::isnan(f(z)) ? z | quiet : U(~(quiet - 1)); // sign, exponent, quiet bit
                    }
                    std::memcpy(r + es * i, &out, es);
                }
            };
            if (dbl) run(0.0, uint64_t{});
            else run(0.0f, uint32_t{});
            commit(r, scalar ? 16 : w);
            return;
        }
        switch (op) {
            case 0x18: case 0x19: case 0x58: case 0x59: case 0x78: case 0x79: { // VBROADCASTSS/SD, VPBROADCASTD/Q/B/W
                if (!vex) Unsupported();
                const int es = (op == 0x18 || op == 0x58) ? 4 : ((op == 0x19 || op == 0x59) ? 8 : (op == 0x78 ? 1 : 2));
                load2(es);
                for (int i = 0; i < w / es; ++i) std::memcpy(r + es * i, b, es);
                commit(r, w);
                return;
            }
            case 0x1A: // VBROADCASTF128
                if (!vex || RmIsReg()) Unsupported();
                LoadBytes(Ea(), r, 16);
                std::memcpy(r + 16, r, 16);
                commit(r, 32);
                return;
            case 0x17: { // PTEST: two operands even under VEX (first = ModRM.reg, VEX.vvvv reserved)
                load2(w);
                const uint8_t* const p = Xmm(d);
                bool zf = true, cf = true;
                for (int i = 0; i < w; ++i) { if (p[i] & b[i]) zf = false; if (~p[i] & b[i]) cf = false; }
                cpu_.rflags &= ~x64flags::kArith;
                cpu_.SetFlag(x64flags::ZF, zf);
                cpu_.SetFlag(x64flags::CF, cf);
                return;
            }
            case 0x00: // PSHUFB
                load2(w);
                for (int l = 0; l < lanes; ++l)
                    for (int i = 0; i < 16; ++i) {
                        const uint8_t sel = b[16 * l + i];
                        r[16 * l + i] = (sel & 0x80) ? 0 : a[16 * l + (sel & 15)];
                    }
                commit(r, w);
                return;
            case 0x1C: case 0x1D: case 0x1E: { // PABSB/W/D
                const int es = 1 << (op - 0x1C);
                load2(w);
                for (int i = 0; i < w / es; ++i) {
                    uint64_t raw = 0;
                    std::memcpy(&raw, b + es * i, es);
                    const int64_t v = SignExtend(raw, es);
                    const uint64_t res = static_cast<uint64_t>(v < 0 ? -v : v);
                    std::memcpy(r + es * i, &res, es);
                }
                commit(r, w);
                return;
            }
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:   // PMOVSX
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: { // PMOVZX
                static const int kFrom[6] = {1, 1, 1, 2, 2, 4}, kTo[6] = {2, 4, 8, 4, 8, 8};
                const int k = op & 0xF, from = kFrom[k], to = kTo[k];
                const int count = w / to;
                load2(count * from);
                for (int i = 0; i < count; ++i) {
                    uint64_t raw = 0;
                    std::memcpy(&raw, b + from * i, from);
                    const uint64_t v = op < 0x30 ? static_cast<uint64_t>(SignExtend(raw, from)) : raw;
                    std::memcpy(r + to * i, &v, to);
                }
                commit(r, w);
                return;
            }
            case 0x10: case 0x14: case 0x15: { // PBLENDVB / BLENDVPS / BLENDVPD (SSE4.1, mask implicit in XMM0)
                if (vex || pp != 1) Unsupported();
                load2(16);
                const uint8_t* m = Xmm(0);
                const int es = op == 0x14 ? 4 : (op == 0x15 ? 8 : 1);
                for (int i = 0; i < 16 / es; ++i) {
                    const bool pick = (m[es * i + es - 1] & 0x80) != 0;
                    std::memcpy(r + es * i, (pick ? b : a) + es * i, es);
                }
                commit(r, 16);
                return;
            }
            case 0x2C: case 0x2D: case 0x2E: case 0x2F: { // VMASKMOVPS / VMASKMOVPD: load (2C, 2D), store (2E, 2F)
                // The mask is the sign of each element of VEX.vvvv; an element masked out is not accessed (no fault).
                if (!vex || pp != 1 || RmIsReg() || RexW()) Unsupported();
                const int es = (op & 1) ? 8 : 4;
                const uint64_t ea = Ea();
                for (int i = 0; i < w / es; ++i) {
                    if (!(a[es * i + es - 1] & 0x80)) continue;
                    if (op < 0x2E) LoadBytes(ea + es * i, r + es * i, es);
                    else StoreBytes(ea + es * i, Xmm(d) + es * i, es);
                }
                if (op < 0x2E) commit(r, w);
                return;
            }
            case 0x29: case 0x37: { // PCMPEQQ / PCMPGTQ
                load2(w);
                for (int i = 0; i < w / 8; ++i) {
                    const uint64_t x = LaneGet<uint64_t>(a, i), y = LaneGet<uint64_t>(b, i);
                    const bool t = op == 0x29 ? x == y : static_cast<int64_t>(x) > static_cast<int64_t>(y);
                    LaneSet<uint64_t>(r, i, t ? ~0ull : 0);
                }
                commit(r, w);
                return;
            }
            case 0x2B: { // PACKUSDW
                load2(w);
                for (int l = 0; l < lanes; ++l)
                    for (int i = 0; i < 8; ++i) {
                        const int32_t v = LaneGet<int32_t>((i < 4 ? a : b) + 16 * l, i % 4);
                        LaneSet<uint16_t>(r + 16 * l, i, static_cast<uint16_t>(SatU(v, 16)));
                    }
                commit(r, w);
                return;
            }
            case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: { // PMINSB PMINSD PMINUW PMINUD PMAXSB PMAXSD PMAXUW PMAXUD
                static const int kEs[8] = {1, 4, 2, 4, 1, 4, 2, 4};
                static const bool kSigned[8] = {true, true, false, false, true, true, false, false};
                const int k = op - 0x38, es = kEs[k];
                const bool mx = k >= 4, sg = kSigned[k];
                load2(w);
                for (int i = 0; i < w / es; ++i) {
                    uint64_t x = 0, y = 0;
                    std::memcpy(&x, a + es * i, es);
                    std::memcpy(&y, b + es * i, es);
                    const bool lt = sg ? SignExtend(x, es) < SignExtend(y, es) : x < y;
                    const uint64_t v = (lt != mx) ? x : y;
                    std::memcpy(r + es * i, &v, es);
                }
                commit(r, w);
                return;
            }
            case 0x40: // PMULLD
                load2(w);
                for (int i = 0; i < w / 4; ++i) LaneSet<uint32_t>(r, i, LaneGet<uint32_t>(a, i) * LaneGet<uint32_t>(b, i));
                commit(r, w);
                return;
            case 0x0C: // VPERMILPS (variable)
                if (!vex) Unsupported();
                load2(w);
                for (int l = 0; l < lanes; ++l)
                    for (int i = 0; i < 4; ++i) LaneSet<uint32_t>(r + 16 * l, i, LaneGet<uint32_t>(a + 16 * l, LaneGet<uint32_t>(b + 16 * l, i) & 3));
                commit(r, w);
                return;
            default: Unsupported();
        }
    }

    // map == 3: 0F 3A (all take an imm8 after the ModRM operand)
    need_pp(1);
    if (RmIsReg()) std::memcpy(b, Xmm(rm_), 32);
    const uint8_t imm = F8();
    switch (op) {
        case 0x14: case 0x15: case 0x16: case 0x17: { // PEXTRB / PEXTRW / PEXTRD/Q / EXTRACTPS
            const uint8_t* x = Xmm(d);
            uint64_t v = 0;
            int n = 4;
            if (op == 0x14) { v = x[imm & 15]; n = 1; }
            else if (op == 0x15) { v = LaneGet<uint16_t>(x, imm & 7); n = 2; }
            else if (op == 0x16 && RexW()) { v = LaneGet<uint64_t>(x, imm & 1); n = 8; }
            else v = LaneGet<uint32_t>(x, imm & 3);
            if (RmIsReg()) SetReg(n == 8 ? 8 : 4, rm_, v);
            else Store(Ea(), v, n);
            return;
        }
        case 0x20: case 0x22: { // PINSRB / PINSRD/Q
            const int n = op == 0x20 ? 1 : (RexW() ? 8 : 4);
            const uint64_t v = RmIsReg() ? GetReg(n == 8 ? 8 : 4, rm_) : Load(Ea(), n);
            std::memcpy(r, a, 16);
            if (n == 1) r[imm & 15] = static_cast<uint8_t>(v);
            else if (n == 4) LaneSet<uint32_t>(r, imm & 3, static_cast<uint32_t>(v));
            else LaneSet<uint64_t>(r, imm & 1, v);
            commit(r, 16);
            return;
        }
        case 0x21: { // INSERTPS
            uint32_t v = 0;
            if (RmIsReg()) v = LaneGet<uint32_t>(b, (imm >> 6) & 3);
            else v = static_cast<uint32_t>(Load(Ea(), 4));
            std::memcpy(r, a, 16);
            LaneSet<uint32_t>(r, (imm >> 4) & 3, v);
            for (int i = 0; i < 4; ++i) if (imm & (1 << i)) LaneSet<uint32_t>(r, i, 0);
            commit(r, 16);
            return;
        }
        case 0x18: case 0x38: // VINSERTF128 / VINSERTI128
            if (!vex) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, 16);
            std::memcpy(r, a, 32);
            std::memcpy(r + 16 * (imm & 1), b, 16);
            commit(r, 32);
            return;
        case 0x19: case 0x39: { // VEXTRACTF128 / VEXTRACTI128 xmm/m128, ymm
            if (!vex) Unsupported();
            const uint8_t* x = Xmm(d) + 16 * (imm & 1);
            if (RmIsReg()) { std::memcpy(r, x, 16); commit_rm(r, 16); }
            else StoreBytes(Ea(), x, 16);
            return;
        }
        case 0x06: { // VPERM2F128
            if (!vex) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, 32);
            for (int l = 0; l < 2; ++l) {
                const int sel = (imm >> (4 * l)) & 0xF;
                if (sel & 8) std::memset(r + 16 * l, 0, 16);
                else std::memcpy(r + 16 * l, ((sel & 2) ? b : a) + 16 * (sel & 1), 16);
            }
            commit(r, 32);
            return;
        }
        case 0x04: case 0x05: { // VPERMILPS / VPERMILPD (immediate)
            if (!vex) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, w);
            for (int l = 0; l < lanes; ++l) {
                if (op == 0x04) for (int i = 0; i < 4; ++i) LaneSet<uint32_t>(r + 16 * l, i, LaneGet<uint32_t>(b + 16 * l, (imm >> (2 * i)) & 3));
                else for (int i = 0; i < 2; ++i) LaneSet<uint64_t>(r + 16 * l, i, LaneGet<uint64_t>(b + 16 * l, (imm >> (2 * l + i)) & 1));
            }
            commit(r, w);
            return;
        }
        case 0x0C: case 0x0D: case 0x0E: { // BLENDPS / BLENDPD / PBLENDW
            if (!RmIsReg()) LoadBytes(Ea(), b, w);
            const int es = op == 0x0C ? 4 : (op == 0x0D ? 8 : 2);
            for (int i = 0; i < w / es; ++i) {
                const int bit = op == 0x0E ? (i & 7) : i;
                std::memcpy(r + es * i, ((imm >> bit) & 1 ? b : a) + es * i, es);
            }
            commit(r, w);
            return;
        }
        case 0x40: case 0x41: { // DPPS / VDPPS (per 128-bit lane), DPPD / VDPPD (128-bit only)
            if (op == 0x41 && w != 16) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, w);
            for (int l = 0; l < lanes; ++l) {
                const uint8_t* x = a + 16 * l;
                const uint8_t* y = b + 16 * l;
                uint8_t* o = r + 16 * l;
                if (op == 0x40) { // products selected by imm[7:4], summed as (p0 + p1) + (p2 + p3), broadcast by imm[3:0]
                    float p[4];
                    for (int i = 0; i < 4; ++i) p[i] = (imm >> (4 + i)) & 1 ? FpArith<float>(1, LaneGet<float>(x, i), LaneGet<float>(y, i)) : 0.0f;
                    const float sum = FpArith<float>(0, FpArith<float>(0, p[0], p[1]), FpArith<float>(0, p[2], p[3]));
                    for (int i = 0; i < 4; ++i) LaneSet<float>(o, i, (imm >> i) & 1 ? sum : 0.0f);
                } else { // imm[5:4] select the products, imm[1:0] broadcast the sum
                    double p[2];
                    for (int i = 0; i < 2; ++i) p[i] = (imm >> (4 + i)) & 1 ? FpArith<double>(1, LaneGet<double>(x, i), LaneGet<double>(y, i)) : 0.0;
                    const double sum = FpArith<double>(0, p[0], p[1]);
                    for (int i = 0; i < 2; ++i) LaneSet<double>(o, i, (imm >> i) & 1 ? sum : 0.0);
                }
            }
            commit(r, w);
            return;
        }
        case 0x0F: { // PALIGNR
            if (!RmIsReg()) LoadBytes(Ea(), b, w);
            for (int l = 0; l < lanes; ++l) {
                uint8_t cat[32];
                std::memcpy(cat, b + 16 * l, 16);
                std::memcpy(cat + 16, a + 16 * l, 16);
                for (int i = 0; i < 16; ++i) r[16 * l + i] = (imm + i < 32) ? cat[imm + i] : 0;
            }
            commit(r, w);
            return;
        }
        case 0x4A: case 0x4B: case 0x4C: { // VBLENDVPS / VBLENDVPD / VPBLENDVB (mask register in imm[7:4])
            if (!vex) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, w);
            const uint8_t* m = Xmm((imm >> 4) & 15);
            const int es = op == 0x4A ? 4 : (op == 0x4B ? 8 : 1);
            for (int i = 0; i < w / es; ++i) {
                const bool pick = (m[es * i + es - 1] & 0x80) != 0;
                std::memcpy(r + es * i, (pick ? b : a) + es * i, es);
            }
            commit(r, w);
            return;
        }
        case 0x08: case 0x09: case 0x0A: case 0x0B: { // ROUNDPS / ROUNDPD / ROUNDSS / ROUNDSD
            const bool scalar = op >= 0x0A, dbl = (op & 1) != 0;
            if (!RmIsReg()) LoadBytes(Ea(), b, scalar ? (dbl ? 8 : 4) : w);
            const int mode = (imm & 4) ? rc : (imm & 3);
            const int count = scalar ? 1 : (dbl ? w / 8 : w / 4);
            if (scalar) std::memcpy(r, a, 16);
            for (int i = 0; i < count; ++i) {
                if (dbl) { const double v = LaneGet<double>(b, i); LaneSet<double>(r, i, std::isnan(v) ? Quiet(v) : RoundRc(v, mode)); }
                else { const float v = LaneGet<float>(b, i); LaneSet<float>(r, i, std::isnan(v) ? Quiet(v) : RoundRc(v, mode)); }
            }
            commit(r, scalar ? 16 : w);
            return;
        }
        case 0x60: case 0x61: case 0x62: case 0x63: { // PCMPESTRM / PCMPESTRI / PCMPISTRM / PCMPISTRI (SSE4.2 + VEX)
            if (w != 16 || (!vex && pp != 1)) Unsupported();
            if (!RmIsReg()) LoadBytes(Ea(), b, 16);
            const bool is_explicit = (op == 0x60 || op == 0x61);
            const bool is_index = (op == 0x61 || op == 0x63);
            const bool is_word = (imm & 1) != 0;
            const bool is_signed = (imm & 2) != 0;
            const int N = is_word ? 8 : 16;
            const uint32_t full_mask = (1u << N) - 1u;
            auto elem = [&](const uint8_t* p, int idx) -> int32_t {
                if (is_word) {
                    uint16_t u = 0;
                    std::memcpy(&u, p + 2 * idx, 2);
                    return is_signed ? static_cast<int32_t>(static_cast<int16_t>(u)) : static_cast<int32_t>(u);
                }
                return is_signed ? static_cast<int32_t>(static_cast<int8_t>(p[idx])) : static_cast<int32_t>(p[idx]);
            };
            auto clamp_len = [&](uint64_t regv) -> int {
                int64_t v = (rex_ & 8) ? static_cast<int64_t>(regv) : static_cast<int64_t>(static_cast<int32_t>(regv));
                if (v < 0) v = (v == INT64_MIN) ? N : -v;
                return v > N ? N : static_cast<int>(v);
            };
            int lenA = N, lenB = N;
            if (is_explicit) {
                lenA = clamp_len(cpu_.gpr[R::RAX]);
                lenB = clamp_len(cpu_.gpr[R::RDX]);
            } else {
                for (int i = 0; i < N; ++i) if (elem(a, i) == 0) { lenA = i; break; }
                for (int i = 0; i < N; ++i) if (elem(b, i) == 0) { lenB = i; break; }
            }
            const int agg = (imm >> 2) & 3;
            uint32_t res1 = 0;
            if (agg == 0) { // Equal Any
                for (int j = 0; j < lenB; ++j) {
                    const int32_t vb = elem(b, j);
                    for (int i = 0; i < lenA; ++i) if (elem(a, i) == vb) { res1 |= (1u << j); break; }
                }
            } else if (agg == 1) { // Ranges
                for (int j = 0; j < lenB; ++j) {
                    const int32_t vb = elem(b, j);
                    for (int i = 0; i + 1 < lenA; i += 2) {
                        if (vb >= elem(a, i) && vb <= elem(a, i + 1)) { res1 |= (1u << j); break; }
                    }
                }
            } else if (agg == 2) { // Equal Each
                for (int j = 0; j < N; ++j) {
                    const bool va = j < lenA, vb = j < lenB;
                    if ((!va && !vb) || (va && vb && elem(a, j) == elem(b, j))) res1 |= (1u << j);
                }
            } else { // Equal Ordered (substring)
                for (int j = 0; j < N; ++j) {
                    bool ok = true;
                    for (int i = 0; i < lenA && i + j < N; ++i) {
                        const bool vb = (i + j) < lenB;
                        if (!vb || elem(a, i) != elem(b, i + j)) { ok = false; break; }
                    }
                    if (ok && (lenA == 0 || j < lenB)) res1 |= (1u << j);
                }
            }
            const int pol = (imm >> 4) & 3;
            uint32_t res2 = res1 & full_mask;
            if (pol == 1) res2 = (~res1) & full_mask;
            else if (pol == 3) {
                const uint32_t validB = lenB >= N ? full_mask : ((1u << lenB) - 1u);
                res2 = (res1 & ~validB) | ((~res1) & validB);
            }
            if (is_index) {
                int out = N;
                if (res2 != 0) {
                    if (imm & 0x40) { for (int j = N - 1; j >= 0; --j) if (res2 & (1u << j)) { out = j; break; } }
                    else { for (int j = 0; j < N; ++j) if (res2 & (1u << j)) { out = j; break; } }
                }
                cpu_.gpr[R::RCX] = static_cast<uint64_t>(out);
            } else {
                uint8_t m[32]{};
                if (imm & 0x40) {
                    for (int j = 0; j < N; ++j) {
                        if (res2 & (1u << j)) std::memset(m + (is_word ? 2 * j : j), 0xFF, is_word ? 2 : 1);
                    }
                } else {
                    m[0] = static_cast<uint8_t>(res2 & 0xFF);
                    m[1] = static_cast<uint8_t>((res2 >> 8) & 0xFF);
                }
                std::memcpy(Xmm(0), m, 16);
                if (vex) std::memset(Xmm(0) + 16, 0, 16);
            }
            cpu_.SetFlag(x64flags::CF, res2 != 0);
            cpu_.SetFlag(x64flags::ZF, lenB < N);
            cpu_.SetFlag(x64flags::SF, lenA < N);
            cpu_.SetFlag(x64flags::OF, (res2 & 1u) != 0);
            cpu_.SetFlag(x64flags::AF, false);
            cpu_.SetFlag(x64flags::PF, false);
            return;
        }
        default: Unsupported();
    }
}

void X64HybridExecutor::Interp::TwoByte() {
    using R = X64CpuState;
    const uint8_t op = F8();
    if (op >= 0x80 && op <= 0x8F) { // Jcc rel32
        int64_t rel = static_cast<int32_t>(F32());
        cpu_.rip = Cond(op & 0xF) ? NextRip() + rel : NextRip();
        return;
    }
    if (op >= 0x90 && op <= 0x9F) { // SETcc
        DecodeModRM();
        WriteRM(1, Cond(op & 0xF) ? 1 : 0);
        cpu_.rip = NextRip();
        return;
    }
    if (op >= 0x40 && op <= 0x4F) { // CMOVcc
        DecodeModRM();
        const int size = OpSize();
        uint64_t v = ReadRM(size);
        if (Cond(op & 0xF)) SetReg(size, reg_, v);
        else if (size == 4) SetReg(4, reg_, GetReg(4, reg_)); // 32-bit CMOV zero-extends anyway
        cpu_.rip = NextRip();
        return;
    }
    if (op >= 0xC8 && op <= 0xCF) { // BSWAP
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        if (RexW()) cpu_.gpr[r] = __builtin_bswap64(cpu_.gpr[r]);
        else cpu_.gpr[r] = __builtin_bswap32(static_cast<uint32_t>(cpu_.gpr[r]));
        cpu_.rip = NextRip();
        return;
    }
    switch (op) {
        case 0x0B: SetTrap(X64StopReason::Breakpoint, "ud2", kX64StatusIllegalInstruction, start_); return; // #UD
        case 0x05: { // SYSCALL: a direct NT system call (ntdll stubs, or guest code that skips ntdll)
            std::string error;
            if (!ex_.DispatchSyscall(start_, NextRip(), error)) {
                if (ex_.T().pending_stop) { // StopRun from the handler (an unhandled exception): the CPU stays as it set it
                    ex_.T().pending_stop = false;
                    Fault f{ex_.T().pending_reason, error};
                    f.exception.code = ex_.T().pending_code;
                    f.exception.address = ex_.T().pending_address;
                    f.keep_cpu = true;
                    throw f;
                }
                Throw(X64StopReason::Syscall, error);
            }
            if (ex_.ConsumeContextReplaced()) return; // NtContinue: rip and every register come from the CONTEXT
            break;
        }
        case 0x0D: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
            DecodeModRM(); // prefetch / multi-byte NOP / endbr64 (F3 0F 1E FA)
            break;
        case 0x01:
            if (F8() == 0xD0) { // XGETBV: XCR0 = x87 | SSE | AVX state
                cpu_.gpr[R::RAX] = 7;
                cpu_.gpr[R::RDX] = 0;
                break;
            }
            Unsupported();
        case 0x31: { // RDTSC: 3.0 GHz invariant TSC locked 1:1 to VirtualNow() (no QPC/TSC drift across waits)
            const uint64_t t = ex_.Tsc(0);
            cpu_.gpr[R::RAX] = t & 0xFFFFFFFFull;
            cpu_.gpr[R::RDX] = t >> 32;
            break;
        }
        case 0xA2: Cpuid(); break;
        case 0xAF: { // IMUL r, r/m
            DecodeModRM();
            const int size = OpSize();
            int64_t a = SignExtend(GetReg(size, reg_), size), b = SignExtend(ReadRM(size), size);
            __int128 p = static_cast<__int128>(a) * b;
            uint64_t r = static_cast<uint64_t>(p) & Mask(size);
            bool of = p != SignExtend(r, size);
            SetReg(size, reg_, r);
            cpu_.SetFlag(x64flags::CF, of);
            cpu_.SetFlag(x64flags::OF, of);
            SetSZP(r, size);
            break;
        }
        case 0xB6: case 0xB7: case 0xBE: case 0xBF: { // MOVZX / MOVSX
            DecodeModRM();
            const int src_size = (op & 1) ? 2 : 1;
            uint64_t v = ReadRM(src_size);
            if (op >= 0xBE) v = static_cast<uint64_t>(SignExtend(v, src_size));
            SetReg(OpSize(), reg_, v);
            break;
        }
        case 0xB0: case 0xB1: { // CMPXCHG
            DecodeModRM();
            const int size = op == 0xB0 ? 1 : OpSize();
            uint64_t dest = ReadRM(size);
            uint64_t acc = GetReg(size, R::RAX);
            Sub(acc, dest, false, size);
            // As Rosetta does (x64_certify): a 32-bit CMPXCHG always writes EAX (zero-extending RAX), and on a
            // mismatch the destination register receives its own value back (TEMP), zero-extended too.
            if (cpu_.Flag(x64flags::ZF)) {
                WriteRM(size, GetReg(size, reg_));
                if (size == 4) SetReg(size, R::RAX, acc);
            } else {
                SetReg(size, R::RAX, dest);
                if (size == 4 && RmIsReg()) WriteRM(size, dest);
            }
            break;
        }
        case 0xC0: case 0xC1: { // XADD
            DecodeModRM();
            const int size = op == 0xC0 ? 1 : OpSize();
            uint64_t dest = ReadRM(size);
            uint64_t src = GetReg(size, reg_);
            uint64_t sum = Add(dest, src, false, size);
            SetReg(size, reg_, dest);
            WriteRM(size, sum);
            break;
        }
        case 0xA3: case 0xAB: case 0xB3: case 0xBB: case 0xBA: { // BT BTS BTR BTC
            DecodeModRM();
            const int size = OpSize();
            const int bits = size * 8;
            int kind = 0; // 0 BT, 1 BTS, 2 BTR, 3 BTC
            int64_t bit = 0;
            if (op == 0xBA) {
                if ((reg_ & 7) < 4) Unsupported();
                kind = (reg_ & 7) - 4;
                bit = F8() & (bits - 1);
            } else {
                kind = op == 0xA3 ? 0 : (op == 0xAB ? 1 : (op == 0xB3 ? 2 : 3));
                bit = SignExtend(GetReg(size, reg_), size);
            }
            uint64_t addr = 0;
            uint64_t v = 0;
            if (RmIsReg()) {
                bit &= bits - 1;
                v = GetReg(size, rm_);
            } else {
                addr = Ea();
                if (op != 0xBA) { // register bit offset can address outside the operand
                    int64_t q = bit >= 0 ? bit / bits : -((-bit + bits - 1) / bits);
                    addr += static_cast<uint64_t>(q * size);
                    bit -= q * bits;
                }
                v = Load(addr, size);
            }
            const uint64_t m = 1ull << bit;
            cpu_.SetFlag(x64flags::CF, (v & m) != 0);
            if (kind != 0) {
                if (kind == 1) v |= m;
                else if (kind == 2) v &= ~m;
                else v ^= m;
                if (RmIsReg()) SetReg(size, rm_, v);
                else Store(addr, v, size);
            }
            break;
        }
        case 0xBC: case 0xBD: { // BSF / BSR, TZCNT / LZCNT with F3
            DecodeModRM();
            const int size = OpSize();
            uint64_t v = ReadRM(size) & Mask(size);
            if (rep_) {
                uint64_t n = 0;
                if (op == 0xBC) n = v ? __builtin_ctzll(v) : size * 8;
                else n = v ? __builtin_clzll(v) - (64 - size * 8) : size * 8;
                SetReg(size, reg_, n);
                cpu_.SetFlag(x64flags::CF, v == 0);
                cpu_.SetFlag(x64flags::ZF, n == 0);
                break;
            }
            cpu_.SetFlag(x64flags::ZF, v == 0);
            if (v) SetReg(size, reg_, op == 0xBC ? __builtin_ctzll(v) : 63 - __builtin_clzll(v));
            break;
        }
        case 0xB8: { // POPCNT
            if (!rep_) Unsupported();
            DecodeModRM();
            const int size = OpSize();
            uint64_t v = ReadRM(size) & Mask(size);
            uint64_t n = __builtin_popcountll(v);
            SetReg(size, reg_, n);
            cpu_.rflags &= ~x64flags::kArith;
            cpu_.SetFlag(x64flags::ZF, v == 0);
            break;
        }
        case 0xA4: case 0xA5: case 0xAC: case 0xAD: { // SHLD / SHRD
            DecodeModRM();
            const int size = OpSize();
            const int bits = size * 8;
            unsigned count = (op & 1) ? static_cast<unsigned>(cpu_.gpr[R::RCX]) : F8();
            count &= size == 8 ? 63 : 31;
            if (count == 0) { // still a 32-bit write: the upper half of the register is cleared (Rosetta)
                if (size == 4 && RmIsReg()) WriteRM(size, ReadRM(size));
                break;
            }
            uint64_t d = ReadRM(size), s = GetReg(size, reg_), r;
            if (op <= 0xA5) {
                r = ((d << count) | (s >> (bits - count))) & Mask(size);
                cpu_.SetFlag(x64flags::CF, (d >> (bits - count)) & 1);
            } else {
                r = ((d >> count) | (s << (bits - count))) & Mask(size);
                cpu_.SetFlag(x64flags::CF, (d >> (count - 1)) & 1);
            }
            cpu_.SetFlag(x64flags::OF, ((r ^ d) & SignBit(size)) != 0);
            SetSZP(r, size);
            WriteRM(size, r);
            break;
        }
        case 0xAE: { // fences, LDMXCSR / STMXCSR, FXSAVE / FXRSTOR
            DecodeModRM();
            if (RmIsReg()) { // LFENCE / MFENCE / SFENCE
                std::atomic_thread_fence(std::memory_order_seq_cst);
                break;
            }
            switch (reg_ & 7) {
                case 0: { // FXSAVE(64), 512 bytes. x87 is not modelled: its fields hold a fresh thread's state (FCW 0x27F, empty)
                    uint8_t b[416] = {};
                    const uint32_t mask = 0xFFFF; // MXCSR_MASK: DAZ is supported (FMOD's mixer sets it from here)
                    b[0] = 0x7F; b[1] = 0x02;
                    std::memcpy(b + 24, &cpu_.mxcsr, 4);
                    std::memcpy(b + 28, &mask, 4);
                    for (int i = 0; i < 16; ++i) std::memcpy(b + 160 + 16 * i, cpu_.ymm[i], 16);
                    StoreBytes(Ea(), b, sizeof b); // bytes 416..511 are reserved: left as they are
                    break;
                }
                case 1: { // FXRSTOR(64): MXCSR and XMM; the upper YMM halves stay
                    uint8_t b[416];
                    LoadBytes(Ea(), b, sizeof b);
                    std::memcpy(&cpu_.mxcsr, b + 24, 4);
                    for (int i = 0; i < 16; ++i) std::memcpy(cpu_.ymm[i], b + 160 + 16 * i, 16);
                    break;
                }
                case 2: cpu_.mxcsr = static_cast<uint32_t>(Load(Ea(), 4)); break;
                case 3: Store(Ea(), cpu_.mxcsr, 4); break;
                case 6: case 7: (void)Ea(); break; // CLWB / CLFLUSH / CLFLUSHOPT (no-op on coherent UMA)
                default: Unsupported();
            }
            break;
        }
        case 0x38: { const uint8_t op2 = F8(); Simd(2, op2, false, 0, false); break; }
        case 0x3A: { const uint8_t op2 = F8(); Simd(3, op2, false, 0, false); break; }
        default:
            Simd(1, op, false, 0, false);
            break;
    }
    cpu_.rip = NextRip();
}

void X64HybridExecutor::Interp::Vex(uint8_t first) {
    // C5: [R vvvv L pp], map 0F. C4: [R X B mmmmm] [W vvvv L pp]. R/X/B/vvvv are stored inverted.
    const uint8_t b1 = F8();
    int map = 1;
    bool w = false;
    uint8_t rxb = 0;
    uint8_t last = b1;
    if (first == 0xC4) {
        rxb = static_cast<uint8_t>(((~b1 >> 5) & 7));
        map = b1 & 0x1F;
        last = F8();
        w = (last & 0x80) != 0;
    } else {
        rxb = static_cast<uint8_t>(((~b1 >> 7) & 1) << 2);
    }
    if (opsz16_ || rep_ || repne_ || rex_) Unsupported(); // #UD with legacy SIMD prefixes or REX
    rex_ = static_cast<uint8_t>(0x40 | (w ? 8 : 0) | rxb);
    vex_pp_ = last & 3;
    const int vvvv = (~last >> 3) & 0xF;
    const bool l256 = (last & 4) != 0;
    const uint8_t op = F8();
    if (map < 1 || map > 3) Unsupported();
    if (map == 1 && op == 0xAE && !l256 && vex_pp_ == 0 && vvvv == 0) {
        DecodeModRM();
        if (!RmIsReg()) {
            if ((reg_ & 7) == 2) { cpu_.mxcsr = static_cast<uint32_t>(Load(Ea(), 4)); return; } // VLDMXCSR
            if ((reg_ & 7) == 3) { Store(Ea(), cpu_.mxcsr, 4); return; }                       // VSTMXCSR
        }
        Unsupported();
    }
    Simd(map, op, true, vvvv, l256);
}

void X64HybridExecutor::Interp::Step1() {
    using R = X64CpuState;
    start_ = cpu_.rip;
    trapped_ = lock_ = retry_ = false;
    // Up to 15 bytes, fewer at the end of a segment. One read when all 15 are mapped (the usual case): fifteen
    // one-byte reads were about half of the interpreter's time.
    avail_ = 0;
    if (const uint8_t* code = std::as_const(ex_.mem_).Translate(start_, 15)) {
        std::memcpy(buf_, code, 15);
        avail_ = 15;
    }
    else while (avail_ < 15 && ex_.mem_.Read(start_ + avail_, &buf_[avail_], 1)) ++avail_;
    if (avail_ == 0) {
        char text[96];
        std::snprintf(text, sizeof(text), "instruction fetch at 0x%llx", static_cast<unsigned long long>(start_));
        Raise(X64StopReason::MemoryFault, text, kX64StatusAccessViolation, 2, 8, start_);
    }
    if (!ex_.guard_pages_.empty()) GuardCheck(start_, 1, 8);
    pos_ = 0;
    opsz16_ = addr32_ = rep_ = repne_ = false;
    seg_ = -1;
    rex_ = 0;
    vex_pp_ = 0;

    uint8_t op = 0;
    for (;;) {
        op = F8();
        switch (op) {
            case 0x66: opsz16_ = true; continue;
            case 0x67: addr32_ = true; continue;
            case 0xF2: repne_ = true; rep_ = false; continue;
            case 0xF3: rep_ = true; repne_ = false; continue;
            case 0xF0: BeginLocked(); continue; // LOCK
            case 0x2E: case 0x36: case 0x3E: case 0x26: continue;
            case 0x64: seg_ = 4; continue;
            case 0x65: seg_ = 5; continue;
            default: break;
        }
        break;
    }
    if (op >= 0x40 && op <= 0x4F) { // REX must be the last prefix
        rex_ = op;
        op = F8();
    }
    if (op == 0xC4 || op == 0xC5) { // VEX (LES/LDS do not exist in 64-bit mode)
        Vex(op);
        cpu_.rip = NextRip();
        return;
    }

    // ALU block 00..3F (ADD OR ADC SBB AND SUB XOR CMP).
    if (op < 0x40 && (op & 7) < 6) {
        const int alu = op >> 3;
        const int form = op & 7;
        if (form < 4) {
            DecodeModRM();
            const int size = (form & 1) ? OpSize() : 1;
            if (form < 2) { // r/m, reg
                uint64_t r = Alu(alu, ReadRM(size), GetReg(size, reg_), size);
                if (alu != 7) WriteRM(size, r);
            } else { // reg, r/m
                uint64_t r = Alu(alu, GetReg(size, reg_), ReadRM(size), size);
                if (alu != 7) SetReg(size, reg_, r);
            }
        } else {
            const int size = form == 4 ? 1 : OpSize();
            uint64_t imm = size == 1 ? F8() : FImmZ(size);
            uint64_t r = Alu(alu, GetReg(size, R::RAX), imm, size);
            if (alu != 7) SetReg(size, R::RAX, r);
        }
        cpu_.rip = NextRip();
        return;
    }

    if (op >= 0x50 && op <= 0x57) { // PUSH r64
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        uint64_t v = cpu_.gpr[r];
        cpu_.rip = NextRip();
        if (opsz16_) {
            cpu_.gpr[R::RSP] -= 2;
            Store(cpu_.gpr[R::RSP], v, 2);
        } else {
            Push(v);
        }
        return;
    }
    if (op >= 0x58 && op <= 0x5F) { // POP r64
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        cpu_.rip = NextRip();
        cpu_.gpr[r] = Pop();
        return;
    }
    if (op >= 0x70 && op <= 0x7F) { // Jcc rel8
        int64_t rel = static_cast<int8_t>(F8());
        cpu_.rip = Cond(op & 0xF) ? NextRip() + rel : NextRip();
        return;
    }
    if (op >= 0x91 && op <= 0x97) { // XCHG rAX, r
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        const int size = OpSize();
        uint64_t a = GetReg(size, R::RAX), b = GetReg(size, r);
        SetReg(size, R::RAX, b);
        SetReg(size, r, a);
        cpu_.rip = NextRip();
        return;
    }
    if (op >= 0xB0 && op <= 0xB7) { // MOV r8, imm8
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        SetReg(1, r, F8());
        cpu_.rip = NextRip();
        return;
    }
    if (op >= 0xB8 && op <= 0xBF) { // MOV r, imm (imm64 with REX.W)
        int r = (op & 7) | ((rex_ & 1) ? 8 : 0);
        const int size = OpSize();
        uint64_t imm = size == 8 ? F64() : (size == 2 ? F16() : F32());
        SetReg(size, r, imm);
        cpu_.rip = NextRip();
        return;
    }

    switch (op) {
        case 0x0F: TwoByte(); return;
        case 0x63: { // MOVSXD
            DecodeModRM();
            uint64_t v = ReadRM(4);
            SetReg(OpSize(), reg_, RexW() ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))) : v);
            break;
        }
        case 0x68: { // PUSH imm32 (sign-extended)
            uint64_t imm = FImmZ(4);
            cpu_.rip = NextRip();
            Push(imm);
            return;
        }
        case 0x6A: {
            uint64_t imm = FImm8s();
            cpu_.rip = NextRip();
            Push(imm);
            return;
        }
        case 0x69: case 0x6B: { // IMUL r, r/m, imm
            DecodeModRM();
            const int size = OpSize();
            uint64_t imm = op == 0x6B ? FImm8s() : FImmZ(size);
            int64_t a = SignExtend(ReadRM(size), size), b = SignExtend(imm, size);
            __int128 p = static_cast<__int128>(a) * b;
            uint64_t r = static_cast<uint64_t>(p) & Mask(size);
            bool of = p != SignExtend(r, size);
            SetReg(size, reg_, r);
            cpu_.SetFlag(x64flags::CF, of);
            cpu_.SetFlag(x64flags::OF, of);
            SetSZP(r, size);
            break;
        }
        case 0x80: case 0x81: case 0x83: { // group 1
            DecodeModRM();
            const int size = op == 0x80 ? 1 : OpSize();
            uint64_t imm = op == 0x81 ? FImmZ(size) : (op == 0x83 ? FImm8s() : F8());
            uint64_t r = Alu(reg_ & 7, ReadRM(size), imm, size);
            if ((reg_ & 7) != 7) WriteRM(size, r);
            break;
        }
        case 0x84: case 0x85: { // TEST
            DecodeModRM();
            const int size = op == 0x84 ? 1 : OpSize();
            Logic(ReadRM(size) & GetReg(size, reg_), size);
            break;
        }
        case 0x86: case 0x87: { // XCHG r/m, r
            DecodeModRM();
            const int size = op == 0x86 ? 1 : OpSize();
            if (!RmIsReg() && !lock_) BeginLocked(); // with memory it always locks
            uint64_t a = ReadRM(size), b = GetReg(size, reg_);
            WriteRM(size, b);
            SetReg(size, reg_, a);
            break;
        }
        case 0x88: case 0x89: { // MOV r/m, r
            DecodeModRM();
            const int size = op == 0x88 ? 1 : OpSize();
            WriteRM(size, GetReg(size, reg_));
            break;
        }
        case 0x8A: case 0x8B: { // MOV r, r/m
            DecodeModRM();
            const int size = op == 0x8A ? 1 : OpSize();
            SetReg(size, reg_, ReadRM(size));
            break;
        }
        case 0x8D: { // LEA (no segment base)
            DecodeModRM();
            if (RmIsReg()) Unsupported();
            SetReg(OpSize(), reg_, Ea(false));
            break;
        }
        case 0x8F: { // POP r/m64
            DecodeModRM();
            uint64_t v = Load(cpu_.gpr[R::RSP], 8);
            cpu_.gpr[R::RSP] += 8;
            WriteRM(8, v); // RSP-relative addresses use the incremented RSP, as on hardware
            break;
        }
        case 0x90: break; // NOP / PAUSE
        case 0x98: // CBW / CWDE / CDQE
            if (RexW()) cpu_.gpr[R::RAX] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(cpu_.gpr[R::RAX])));
            else if (opsz16_) SetReg(2, R::RAX, static_cast<uint64_t>(static_cast<int8_t>(cpu_.gpr[R::RAX])));
            else SetReg(4, R::RAX, static_cast<uint64_t>(static_cast<int16_t>(cpu_.gpr[R::RAX])));
            break;
        case 0x99: { // CWD / CDQ / CQO
            const int size = OpSize();
            SetReg(size, R::RDX, (GetReg(size, R::RAX) & SignBit(size)) ? ~0ull : 0);
            break;
        }
        case 0x9C: cpu_.rip = NextRip(); Push(cpu_.rflags & 0x00000000'00244FD7ull); return; // PUSHFQ
        case 0x9D: { // POPFQ
            cpu_.rip = NextRip();
            uint64_t v = Pop();
            cpu_.rflags = (v & 0x00244FD5ull) | 0x2;
            return;
        }
        case 0x9E: cpu_.rflags = (cpu_.rflags & ~0xD5ull) | (GetReg(1, 4 /*AH*/) & 0xD5) | 2; break; // SAHF
        case 0x9F: SetReg(1, 4, (cpu_.rflags & 0xD5) | 2); break; // LAHF (rex_ == 0 -> AH)
        case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
            StringOp(op);
            break;
        case 0xA8: Logic(GetReg(1, R::RAX) & F8(), 1); break;
        case 0xA9: { const int size = OpSize(); Logic(GetReg(size, R::RAX) & FImmZ(size), size); break; }
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: { // group 2
            DecodeModRM();
            const int size = (op & 1) ? OpSize() : 1;
            unsigned count = (op <= 0xC1) ? F8() : (op <= 0xD1 ? 1u : static_cast<unsigned>(cpu_.gpr[R::RCX] & 0xFF));
            uint64_t v = ReadRM(size);
            WriteRM(size, Shift(reg_ & 7, v, count, size));
            break;
        }
        case 0xC2: case 0xC3: { // RET [imm16]
            uint64_t extra = op == 0xC2 ? F16() : 0;
            cpu_.rip = Pop();
            cpu_.gpr[R::RSP] += extra;
            return;
        }
        case 0xC6: case 0xC7: { // MOV r/m, imm
            DecodeModRM();
            const int size = op == 0xC6 ? 1 : OpSize();
            uint64_t imm = size == 1 ? F8() : FImmZ(size);
            WriteRM(size, imm);
            break;
        }
        case 0xC9: // LEAVE
            cpu_.gpr[R::RSP] = cpu_.gpr[R::RBP];
            cpu_.rip = NextRip();
            cpu_.gpr[R::RBP] = Pop();
            return;
        case 0xCC: // EXCEPTION_BREAKPOINT: ExceptionAddress and CONTEXT.Rip both at the CC byte (Windows backs Rip up by one)
            SetTrap(X64StopReason::Breakpoint, "int3", kX64StatusBreakpoint, start_, 1);
            return;
        case 0xCD: { // INT imm8: INT 3 (CD 03) is a breakpoint whose Rip Windows also backs up by one (the 03 byte)
            const uint8_t vec = F8();
            if (vec != 3) Unsupported();
            SetTrap(X64StopReason::Breakpoint, "int 3", kX64StatusBreakpoint, NextRip() - 1, 1);
            return;
        }
        case 0xE8: { // CALL rel32
            int64_t rel = static_cast<int32_t>(F32());
            uint64_t ret = NextRip();
            Push(ret);
            cpu_.rip = ret + rel;
            return;
        }
        case 0xE9: { int64_t rel = static_cast<int32_t>(F32()); cpu_.rip = NextRip() + rel; return; }
        case 0xEB: { int64_t rel = static_cast<int8_t>(F8()); cpu_.rip = NextRip() + rel; return; }
        case 0xF6: case 0xF7: DecodeModRM(); Group3(op == 0xF6 ? 1 : OpSize()); break;
        case 0xFC: cpu_.SetFlag(x64flags::DF, false); break;
        case 0xFD: cpu_.SetFlag(x64flags::DF, true); break;
        case 0xF8: cpu_.SetFlag(x64flags::CF, false); break;
        case 0xF9: cpu_.SetFlag(x64flags::CF, true); break;
        case 0xF5: cpu_.SetFlag(x64flags::CF, !cpu_.Flag(x64flags::CF)); break;
        case 0xFE: { // INC/DEC r/m8
            DecodeModRM();
            if ((reg_ & 7) > 1) Unsupported();
            IncDec((reg_ & 7) == 1, 1);
            break;
        }
        case 0xFF: { // group 5
            DecodeModRM();
            switch (reg_ & 7) {
                case 0: case 1: IncDec((reg_ & 7) == 1, OpSize()); break;
                case 2: { // CALL r/m64
                    uint64_t target = ReadRM(8);
                    uint64_t ret = NextRip();
                    Push(ret);
                    cpu_.rip = target;
                    return;
                }
                case 4: cpu_.rip = ReadRM(8); return; // JMP r/m64
                case 6: { // PUSH r/m64
                    uint64_t v = ReadRM(8);
                    cpu_.rip = NextRip();
                    Push(v);
                    return;
                }
                default: Unsupported();
            }
            break;
        }
        default:
            // Invalid one-byte opcodes (#UD / privileged): trap without throwing (Unsupported has the rules).
            if (pos_ < avail_ || avail_ == 15) {
                if (const uint32_t code = X64ClassifyUndecodable(buf_, avail_)) {
                    SetTrap(X64StopReason::UnsupportedInstruction, nullptr, code, start_);
                    return;
                }
            }
            Unsupported();
    }
    cpu_.rip = NextRip();
}

// ---------------------------------------------------------------------------------------------
// X64HybridExecutor

void X64HybridExecutor::SetProcessParameters(std::u16string image_path, std::u16string command_line, std::u16string current_directory) {
    params_image_ = std::move(image_path);
    params_command_line_ = std::move(command_line);
    params_directory_ = std::move(current_directory);
    WriteProcessParameters();
}

void X64HybridExecutor::WriteProcessParameters() {
    constexpr uint64_t p = kProcessParamsVa;
    if (!WriteU32(p, 0x1000)) return; // not mapped yet: Reset writes it. MaximumLength
    WriteU32(p + 0x04, 0x440);        // Length
    WriteU32(p + 0x08, 1);            // Flags: RTL_USER_PROC_PARAMS_NORMALIZED (the strings are pointers)
    uint64_t at = p + 0x1000;
    auto text = [&](uint64_t field, const std::u16string& s, size_t max) { // UNICODE_STRING
        const uint16_t n = static_cast<uint16_t>(std::min(s.size(), max) * 2), room = static_cast<uint16_t>(n + 2), zero = 0;
        WriteMem(at, s.data(), n);
        WriteMem(at + n, &zero, 2);
        WriteMem(field, &n, 2);
        WriteMem(field + 2, &room, 2);
        WriteU64(field + 8, at);
        at += (uint64_t{room} + 15) & ~15ull;
    };
    text(p + 0x38, params_directory_, 1024);     // CurrentDirectory.DosPath
    text(p + 0x60, params_image_, 1024);         // ImagePathName
    text(p + 0x70, params_command_line_, 16384); // CommandLine
    WriteU64(kPebVa + 0x20, p);
}

bool X64HybridExecutor::InitSystemSegments(uint64_t stack_size) {
    stack_size = (stack_size + 0xFFFF) & ~0xFFFFull;
    if (stack_size == 0) stack_size = 0x100000;
    if (!mem_.Map(kStackLimit, stack_size, "stack") || !mem_.Map(kTebVa, 0x2000, "teb") ||
        !mem_.Map(kPebVa, 0x1000, "peb") || !mem_.Map(kHeapHeaderVa, kHeapHeaderSlot * kHeapHeaderSlots, "heap_headers") ||
        !mem_.Map(kProcessParamsVa, kProcessParamsSize, "process_parameters") || !mem_.Map(kTrampolineBase, kTrampolineRegionSize, "trampolines")) {
        error_ = "cannot map system segments";
        return false;
    }
    if (!mem_.Map(kUserSharedData, 0x1000, "kuser_shared_data")) {
        error_ = "cannot map KUSER_SHARED_DATA";
        return false;
    }
    stack_top_ = kStackLimit + stack_size;
    // Process heap: a real-looking _HEAP header, PEB.ProcessHeap and PEB.ProcessHeaps[0] (anti-tamper and
    // the CRT read HEAP.Flags / ForceFlags through them).
    {
        const uint64_t heaps_array = kPebVa + 0x900;
        WriteHeapHeader(kHeapHeaderVa);
        WriteU64(kPebVa + 0x30, kHeapHeaderVa);   // PEB.ProcessHeap
        WriteU32(kPebVa + 0xE8, 1);               // PEB.NumberOfHeaps
        WriteU32(kPebVa + 0xEC, 16);              // PEB.MaximumNumberOfHeaps
        WriteU64(kPebVa + 0xF0, heaps_array);     // PEB.ProcessHeaps
        WriteU64(heaps_array, kHeapHeaderVa);
    }
    WriteProcessParameters();
    // KUSER_SHARED_DATA static fields (Windows 10 22H2, build 19045, x64). Processor features
    // mirror the interpreter's CPUID; the counts mirror the host.
    {
        const uint64_t k = kUserSharedData;
        WriteU32(k + 0x004, 0x0FA00000);           // TickCountMultiplier (15.625 ms ticks)
        const uint16_t img = 0x8664;
        WriteMem(k + 0x02C, &img, 2);              // ImageNumberLow
        WriteMem(k + 0x02E, &img, 2);              // ImageNumberHigh
        const char16_t root[] = u"C:\\Windows";
        WriteMem(k + 0x030, root, sizeof(root));   // NtSystemRoot
        WriteU32(k + 0x260, 19045);                // NtBuildNumber
        WriteU32(k + 0x264, 1);                    // NtProductType = NtProductWinNt
        uint8_t valid = 1;
        WriteMem(k + 0x268, &valid, 1);            // ProductTypeIsValid
        WriteU32(k + 0x26C, 10);                   // NtMajorVersion
        WriteU32(k + 0x270, 0);                    // NtMinorVersion
        for (int f : {3, 6, 8, 10, 12, 13, 14, 17, 23, 36, 37, 38, 39}) {
            uint8_t on = 1;
            WriteMem(k + 0x274 + f, &on, 1);       // ProcessorFeatures[PF_*]
        }
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus < 1) cpus = 1;
        const long pages = sysconf(_SC_PHYS_PAGES), page_size = sysconf(_SC_PAGESIZE);
        WriteU32(k + 0x2E8, static_cast<uint32_t>(std::min<uint64_t>(0xFFFFFFFFull, static_cast<uint64_t>(pages) * page_size / 0x1000))); // NumberOfPhysicalPages
        WriteU64(k + 0x300, 10000000ull);          // QpcFrequency
        WriteU32(k + 0x330, 0x5A17C0DEu);          // Cookie
        WriteU32(k + 0x3C0, static_cast<uint32_t>(cpus)); // ActiveProcessorCount
        RefreshSharedData();
    }
    // Each trampoline is HLT-filled (0xF4): reaching one is caught before decoding, so the
    // bytes only matter to a guest that reads its own IAT targets.
    std::vector<uint8_t> hlt(kTrampolineRegionSize, 0xF4);
    mem_.Write(kTrampolineBase, hlt.data(), hlt.size());

    // The main thread: TEB at kTebVa over the Reset stack.
    X64Thread& m = *threads_[0];
    if (!InitThreadTeb(m, kTebVa, kStackLimit, stack_top_)) return false;
    m.cpu.gpr[X64CpuState::RSP] = stack_top_ - 0x100;
    return true;
}

bool X64HybridExecutor::WriteHeapHeader(uint64_t va) {
    uint8_t h[0x100] = {};
    const uint32_t sig = 0xFFEEFFEE, flags = 0x2 /* HEAP_GROWABLE */;
    std::memcpy(h + 0x10, &sig, 4);   // SegmentSignature
    std::memcpy(h + 0x70, &flags, 4); // Flags (ForceFlags +0x74, CompatibilityFlags +0x78, EncodeFlagMask +0x7C stay 0)
    return WriteMem(va, h, sizeof(h));
}

// NT_TIB64 / TEB64 fields the CRT startup and the shims read through gs: (the TEB slot is already mapped).
bool X64HybridExecutor::InitThreadTeb(X64Thread& t, uint64_t teb, uint64_t stack_low, uint64_t stack_top) {
    t.teb = teb;
    t.stack_top = stack_top;
    t.stack_limit = stack_low;
    bool ok = WriteU64(teb + 0x00, 0);            // ExceptionList (unused on x64)
    ok = ok && WriteU64(teb + 0x08, stack_top);   // StackBase
    ok = ok && WriteU64(teb + 0x10, stack_low);   // StackLimit
    ok = ok && WriteU64(teb + 0x30, teb);         // Self
    ok = ok && WriteU64(teb + 0x40, kGuestProcessId); // ClientId.UniqueProcess
    ok = ok && WriteU64(teb + 0x48, t.id);        // ClientId.UniqueThread
    ok = ok && WriteU64(teb + 0x58, teb + 0x1000); // ThreadLocalStoragePointer (array, filled by TLS setup)
    ok = ok && WriteU64(teb + 0x60, kPebVa);      // ProcessEnvironmentBlock
    t.cpu = X64CpuState{};
    t.cpu.gs_base = teb;
    return ok;
}

uint64_t X64HybridExecutor::HostFileTimeNow() {
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    return 116444736000000000ull + static_cast<uint64_t>(ts.tv_sec) * 10000000ull + static_cast<uint64_t>(ts.tv_nsec) / 100;
}

static uint64_t HostNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// ---- virtual clock and ClockPolicy (macky/clock_policy.hpp; the x86 executor's rules, x86_hybrid.cpp) ----

void X64HybridExecutor::SetClockPolicy(ClockPolicy policy) {
    const ClockPolicy next = clock_sync::PolicyFromEnv(policy);
    // Turning wall sync on: the wall starts at the current virtual time, so nothing old is caught up.
    if (next == ClockPolicy::kWallSync && clock_policy_ != next)
        wall_anchor_us_ = clock_sync::HostMicros() - static_cast<int64_t>(VirtualNow());
    clock_policy_ = next;
}

uint64_t X64HybridExecutor::VirtualMicros() {
    if (concurrent_) { // real time, and still strictly increasing: a second read in the same microsecond waits for the next
        uint64_t us = VirtualNow();
        while (us == last_clock_us_) us = VirtualNow();
        return last_clock_us_ = us;
    }
    if (!WallSync()) {
        // Deterministic: +1 us per read (strictly increasing; a loop polling the clock moves it).
        const uint64_t us = StepsExecuted() / steps_per_us_ + (++clock_bump_);
        last_clock_us_ = std::max(last_clock_us_, us);
        return us;
    }
    SyncToWall();
    uint64_t us = RawMicros();
    if (us <= last_clock_us_) {
        // Strictly increasing, but the +1 us may not outrun the wall: a query costs at least one host
        // microsecond (QueryPerformanceCounter on the ACPI/HPET timers was ~1 us), so a busy wait on the
        // clock ends after its real duration. The offset takes the +1 so VirtualNow() agrees.
        while (clock_sync::HostMicros() <= last_query_host_us_) {
        }
        SyncToWall();
        us = RawMicros();
        if (us <= last_clock_us_) {
            clock_bump_ += last_clock_us_ + 1 - us;
            us = last_clock_us_ + 1;
        }
    }
    last_clock_us_ = us;
    last_query_host_us_ = clock_sync::HostMicros();
    return us;
}

// Rule (3): steps / 100 + offset runs ahead of real time on a host faster than 100 steps/us (the
// interpreter on Apple Silicon, and native code by far). The offset gives the lead back down to the
// wall + kMaxBusyLeadUs, never below what was already read or published (last_clock_us_). The offset
// may wrap "negative" (unsigned, modular): the sum stays >= last_clock_us_.
void X64HybridExecutor::HoldLeadToWall(int64_t wall) {
    const int64_t limit = wall + static_cast<int64_t>(clock_sync::kMaxBusyLeadUs);
    const uint64_t raw = RawMicros();
    if (limit >= 0 && raw <= static_cast<uint64_t>(limit)) return;
    const uint64_t target = std::max<uint64_t>(limit > 0 ? static_cast<uint64_t>(limit) : 0u, last_clock_us_);
    if (raw <= target) return;
    clock_bump_ -= raw - target;
    clock_sync_stats_.held_us += raw - target;
}

// Rules (1) and (3): behind, catch up to the wall (at most kMaxCatchUpUs, the rest of a host hitch is
// forgiven by moving the anchor); ahead, hold the lead back.
void X64HybridExecutor::SyncToWall() {
    const int64_t wall = WallVirtualMicros();
    HoldLeadToWall(wall);
    const uint64_t now = VirtualNow();
    if (wall <= static_cast<int64_t>(now)) return;
    uint64_t lag = static_cast<uint64_t>(wall) - now;
    if (lag > clock_sync::kMaxCatchUpUs) {
        wall_anchor_us_ += static_cast<int64_t>(lag - clock_sync::kMaxCatchUpUs);
        clock_sync_stats_.forgiven_us += lag - clock_sync::kMaxCatchUpUs;
        lag = clock_sync::kMaxCatchUpUs;
    }
    clock_bump_ += lag + (now - RawMicros()); // from VirtualNow(), which may sit on last_clock_us_
    ++clock_sync_stats_.catchups;
    clock_sync_stats_.catchup_us += lag;
}

// Rule (2): every thread is idle and the next event is `target`. Returns where the clock may jump:
// `target` once the wall has reached it. all_asleep: only time can wake anyone, so the host sleeps
// the whole way (in slices, for RequestStop). Otherwise one short host sleep and the caller re-checks
// its waits (host input may satisfy them) and comes back. A lead over kMaxLeadUs is forgiven.
uint64_t X64HybridExecutor::PaceIdleToWall(uint64_t now, uint64_t target, bool all_asleep) {
    int64_t wall = WallVirtualMicros();
    if (static_cast<int64_t>(now) > wall + static_cast<int64_t>(clock_sync::kMaxLeadUs)) {
        const int64_t excess = static_cast<int64_t>(now) - wall - static_cast<int64_t>(clock_sync::kMaxLeadUs);
        wall_anchor_us_ -= excess;
        clock_sync_stats_.forgiven_us += static_cast<uint64_t>(excess);
        wall += excess;
    }
    if (static_cast<int64_t>(target) <= wall) return target;
    const int64_t start = clock_sync::HostMicros();
    do {
        if (StopRequested()) { wall = static_cast<int64_t>(target); break; }
        const uint64_t gap = static_cast<uint64_t>(static_cast<int64_t>(target) - wall);
        const uint64_t chunk = std::min<uint64_t>(gap, all_asleep ? clock_sync::kIdleSleepSliceUs : clock_sync::kIdleChunkUs);
        usleep(static_cast<useconds_t>(chunk));
        wall = WallVirtualMicros();
    } while (all_asleep && wall < static_cast<int64_t>(target));
    ++clock_sync_stats_.idle_waits;
    clock_sync_stats_.idle_wait_us += static_cast<uint64_t>(clock_sync::HostMicros() - start);
    if (all_asleep || wall >= static_cast<int64_t>(target)) return target;
    return std::max<uint64_t>(now, static_cast<uint64_t>(std::max<int64_t>(wall, 0)));
}

uint64_t X64HybridExecutor::IdleUntil(uint64_t deadline_us) {
    const uint64_t now = VirtualNow();
    if (deadline_us <= now) return now;
    if (concurrent_) { // the caller looks at its condition again; the others run meanwhile
        BlockCurrentThread([] { return false; }, false, std::min<uint64_t>(deadline_us - now, 1000), "IdleUntil");
        return VirtualNow();
    }
    const uint64_t to = WallSync() ? PaceIdleToWall(now, deadline_us, false) : deadline_us;
    if (to > now) { // the jump itself is not a lead to hold back (RequestStop may jump past the wall)
        clock_bump_ += to - RawMicros();
        RefreshSharedData();
    }
    return VirtualNow();
}

// MACKY_X64_WAIT_TRACE=<s>: every guest thread, what it waits for and the image addresses on top of its stack.
void X64HybridExecutor::MaybeReportWaits() {
    static const double every_s = [] {
        const char* e = std::getenv("MACKY_X64_WAIT_TRACE");
        return e ? std::atof(e) : 0.0;
    }();
    if (every_s <= 0.0) return;
    static uint64_t last = HostNs();
    if (static_cast<double>(HostNs() - last) < every_s * 1e9) return;
    last = HostNs();
    std::string out = "[x64 waits] t=" + std::to_string(VirtualNow() / 1000) + " ms\n";
    for (const auto& t : threads_) {
        if (t->state == X64Thread::State::Finished) continue;
        char line[256];
        std::snprintf(line, sizeof line, "  0x%x start 0x%llx %s%s steps %lluM rip 0x%llx", t->id, (unsigned long long)t->start,
                      t->state == X64Thread::State::Blocked ? "blocked" : t->state == X64Thread::State::Halted ? "halted" : "runnable",
                      t->suspend_count ? " suspended" : "", (unsigned long long)(t->steps / 1000000), (unsigned long long)t->cpu.rip);
        out += line;
        if (t->state == X64Thread::State::Blocked) out += (t->wait_infinite ? " forever: " : " timed: ") + t->wait_what;
        out += " |";
        if (!t->in_native) {
            int found = 0;
            for (uint64_t i = 0, v = 0; i < 400 && found < 8 && ReadU64(t->cpu.gpr[X64CpuState::RSP] + i * 8, v); ++i) {
                uint8_t before[7];
                if (v - image_base_ - 8 >= image_size_ || !ReadMem(v - 7, before, 7)) continue;
                if (before[2] != 0xE8 && before[1] != 0xFF && before[4] != 0xFF && before[5] != 0xFF) continue; // not after a call
                std::snprintf(line, sizeof line, " %llx", (unsigned long long)v);
                out += line;
                ++found;
            }
        }
        out += "\n";
    }
    std::fputs(out.c_str(), stderr);
}

void X64HybridExecutor::MaybeReportPerf() {
    static const double every_s = [] {
        const char* e = std::getenv("MACKY_PERF_LOG");
        return e ? std::atof(e) : 0.0;
    }();
    if (every_s <= 0.0) return;
    struct Mark {
        std::chrono::steady_clock::time_point t;
        uint64_t step = 0, virt_us = 0, native_steps = 0;
        ClockSyncStats cs;
    };
    static Mark last;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t step = StepsExecuted(), virt = VirtualNow();
    const uint64_t native_steps = native_ ? GetNativeStats().native_steps : 0;
    if (last.step == 0) {
        last = Mark{now, step, virt, native_steps, clock_sync_stats_};
        return;
    }
    const double dt = std::chrono::duration<double>(now - last.t).count();
    if (dt < every_s) return;
    const double steps = static_cast<double>(step - last.step);
    if (concurrent_) {
        static LockStats prev;
        const LockStats& l = lock_stats_;
        std::fprintf(stderr, "[perf] x64 threads: %.2f in translated code, %.2f waiting for the executor lock; per second: %.0fk locks (%.1f%% contended), "
                             "%.0f shootdowns (%.1f ms), %.0f starved (longest %.1f ms), %.0f late wakes\n",
                     static_cast<double>(l.native_ns - prev.native_ns) / 1e9 / dt, static_cast<double>(l.wait_ns - prev.wait_ns) / 1e9 / dt,
                     static_cast<double>(l.acquires - prev.acquires) / 1e3 / dt,
                     l.acquires > prev.acquires ? 100.0 * static_cast<double>(l.contended - prev.contended) / static_cast<double>(l.acquires - prev.acquires) : 0.0,
                     static_cast<double>(l.shootdowns - prev.shootdowns) / dt, static_cast<double>(l.shootdown_ns - prev.shootdown_ns) / 1e6 / dt,
                     static_cast<double>(l.starved - prev.starved) / dt, static_cast<double>(l.longest_wait_ns) / 1e6,
                     static_cast<double>(l.late_wakes - prev.late_wakes) / dt);
        prev = l;
        lock_stats_.longest_wait_ns = 0;
        static NativeStats was;
        static uint64_t imports = 0;
        const NativeStats n = native_ ? GetNativeStats() : NativeStats{};
        const auto k = [&](uint64_t a, uint64_t b) { return static_cast<double>(a - b) / 1e3 / dt; };
        std::fprintf(stderr, "[perf] x64 lock users: per second: %.0fk imports, %.0fk entries to translated code, %.0fk single steps, %.0fk window misses, "
                             "%.0fk abandoned frames; without it: %.0fk imports, %.0fk calls\n",
                     k(imports_dispatched_, imports), k(n.enters, was.enters), k(n.step_hooks, was.step_hooks), k(n.window_walks, was.window_walks),
                     k(n.abandoned, was.abandoned), k(n.inline_imports, was.inline_imports), k(n.direct_calls, was.direct_calls));
        was = n;
        imports = imports_dispatched_;
        if (WakeTrace()) {
            static WakeStats before;
            const WakeStats& w = wake_stats_;
            const auto ms = [&](uint64_t a, uint64_t b) { return static_cast<double>(a - b) / 1e6 / dt; };
            std::fprintf(stderr, "[perf] x64 wake scan: per second: lock held %.0f ms; %.1fk scans, %.0fk waits asked, %.1f ms; of it sockets: %.1fk polls, "
                                 "%.1fk recvmsg, %.1f ms\n",
                         ms(w.held_ns, before.held_ns), k(w.scans, before.scans), k(w.asked, before.asked), ms(w.scan_ns, before.scan_ns),
                         k(w.socket_polls, before.socket_polls), k(w.socket_calls, before.socket_calls), ms(w.socket_ns, before.socket_ns));
            before = w;
        }
    }
    std::fprintf(stderr,
                 "[perf] x64 step=%.1fM t=%.3fs wall_dt=%.2fs steps/s=%.1fM virt/wall=%.3f native=%.1f%% "
                 "clock=%s catchup=%.0fms/s idle_wait=%.0fms/s held=%.0fms/s forgiven=%.0fms/s\n",
                 static_cast<double>(step) / 1e6, static_cast<double>(virt) / 1e6, dt, steps / dt / 1e6,
                 static_cast<double>(virt - last.virt_us) / 1e6 / dt,
                 steps > 0 ? 100.0 * static_cast<double>(native_steps - last.native_steps) / steps : 0.0,
                 concurrent_ ? "real" : clock_policy_ == ClockPolicy::kWallSync ? "wall" : "det",
                 static_cast<double>(clock_sync_stats_.catchup_us - last.cs.catchup_us) / 1e3 / dt,
                 static_cast<double>(clock_sync_stats_.idle_wait_us - last.cs.idle_wait_us) / 1e3 / dt,
                 static_cast<double>(clock_sync_stats_.held_us - last.cs.held_us) / 1e3 / dt,
                 static_cast<double>(clock_sync_stats_.forgiven_us - last.cs.forgiven_us) / 1e3 / dt);
    last = Mark{now, step, virt, native_steps, clock_sync_stats_};
}

void X64HybridExecutor::RefreshSharedData() {
    // KSYSTEM_TIME = {LowPart, High1Time, High2Time}: readers loop until High1Time == High2Time.
    // The published time is part of the clock's history: rule (3) never takes the clock below it.
    const uint64_t us = VirtualNow();
    if (!concurrent_) last_clock_us_ = us;
    auto put_time = [&](uint64_t off, uint64_t v) {
        WriteU32(kUserSharedData + off + 4, static_cast<uint32_t>(v >> 32));
        WriteU32(kUserSharedData + off, static_cast<uint32_t>(v));
        WriteU32(kUserSharedData + off + 8, static_cast<uint32_t>(v >> 32));
    };
    put_time(0x008, us * 10);                   // InterruptTime (100 ns)
    put_time(0x014, filetime_origin_ + us * 10); // SystemTime (FILETIME, UTC)
    put_time(0x020, static_cast<uint64_t>(tz_bias_)); // TimeZoneBias (signed, 100 ns)
    WriteU32(kUserSharedData + 0x240, tz_id_);   // TimeZoneId
    put_time(0x320, us * 16 / 250000);          // TickCount in 15.625 ms ticks
    last_refresh_step_ = StepsExecuted();
}

bool X64HybridExecutor::Reset(uint64_t stack_size) {
    StopThreads();
    {
        // A fresh main thread (id kGuestThreadId); every other thread is gone.
        auto m = std::make_unique<X64Thread>();
        m->owner = this;
        m->id = kGuestThreadId;
        m->state = X64Thread::State::Runnable;
        threads_.clear();
        threads_.push_back(std::move(m));
        running_ = main_ = threads_[0].get();
        run_stop_pending_ = false;
        in_run_ = false;
        quantum_end_ = ~0ull;
        live_threads_.store(1, std::memory_order_relaxed);
        last_tid_cache_ = kGuestThreadId;
        last_tid_.store(kGuestThreadId, std::memory_order_relaxed);
        last_rip_.store(0, std::memory_order_relaxed);
    }
    tls_template_.clear();
    tls_index_va_ = 0;
    default_stack_reserve_ = 0x100000;
    mem_.Clear();
    trampolines_.clear();
    trampoline_by_key_.clear();
    DropInlineTable(); // its slots are the trampolines'
    pe_iat_slots_.clear();
    data_import_patches_.clear();
    guest_dll_dir_.clear();
    guest_dlls_.clear();
    guest_dll_tls_.clear();
    next_guest_dll_base_ = 0x180000000ull;
    import_log_.clear();
    imports_dispatched_ = 0;
    image_base_ = entry_point_ = 0;
    steps_.store(0, std::memory_order_relaxed);
    exit_requested_ = false;
    exit_code_ = 0;
    stop_requested_.store(false, std::memory_order_relaxed);
    step_end_ = 0;
    clock_bump_ = 0;
    last_clock_us_ = 0;
    real_anchor_ns_ = HostNs();
    last_refresh_ns_ = 0;
    lock_stats_ = LockStats{};
    wake_stats_ = WakeStats{};
    host_event_ = false;
    host_events_pending_.clear();
    wall_anchor_us_ = clock_sync::HostMicros(); // virtual 0 = now (the policy itself survives Reset)
    last_query_host_us_ = 0;
    clock_sync_stats_ = ClockSyncStats{};
    last_refresh_step_ = 0;
    heap_next_ = heap_mapped_end_ = kHeapBase;
    heap_live_.clear();
    heap_free_.clear();
    heap_class_.clear();
    vregions_.clear();
    has_write_watch_ = false;
    ww_low_ = ~0ull;
    ww_high_ = 0;
    ww_dirty_.clear();
    varena_mapped_ = false;
    image_sections_.clear();
    image_size_ = 0;
    tls_block_ = 0;
    tls_callbacks_.clear();
    loader_modules_.clear();
    loader_dirty_ = false;
    error_.clear();
    guard_pages_.clear();
    ResetExceptions();
    return InitSystemSegments(stack_size);
}

bool X64NeverWakes(const std::string& function); // x64_concurrent.cpp

uint64_t X64HybridExecutor::NewTrampoline(const std::string& dll, const std::string& function) {
    const std::string key = ImportKey(dll, function);
    auto it = trampoline_by_key_.find(key);
    if (it != trampoline_by_key_.end()) return it->second;
    const uint64_t va = kTrampolineBase + trampolines_.size() * kTrampolineStride;
    if (va >= kThreadExitSentinel) return 0;
    trampolines_.push_back(Trampoline{Lower(dll), function, quiet_imports_.count(key) != 0});
    trampolines_.back().never_wakes = X64NeverWakes(function);
    trampoline_by_key_.emplace(key, va);
    return va;
}

uint64_t X64HybridExecutor::AddImportTrampoline(const std::string& dll, const std::string& function) {
    return NewTrampoline(dll, function);
}

bool X64HybridExecutor::HasImportDll(const std::string& dll) const {
    const std::string d = Lower(dll);
    for (const Trampoline& t : trampolines_) {
        if (t.dll == d) return true;
    }
    return false;
}

size_t X64HybridExecutor::PatchImportSlots(const std::string& function, uint64_t value) {
    data_import_patches_[function] = value;
    size_t n = 0;
    for (const auto& [slot, tramp] : pe_iat_slots_) {
        const uint64_t idx = (tramp - kTrampolineBase) / kTrampolineStride;
        if (idx < trampolines_.size() && trampolines_[idx].function == function && WriteU64(slot, value)) ++n;
    }
    return n;
}

uint64_t X64HybridExecutor::TrampolineFor(const std::string& dll, const std::string& function) const {
    auto it = trampoline_by_key_.find(ImportKey(dll, function));
    return it == trampoline_by_key_.end() ? 0 : it->second;
}

bool X64HybridExecutor::LoadPe(const Pe64Image& pe, uint64_t stack_size) {
    if (!Reset(stack_size)) return false;
    image_base_ = pe.ImageBase();
    entry_point_ = pe.EntryPointVa();
    if (pe.StackReserve() != 0) default_stack_reserve_ = (pe.StackReserve() + 0xFFFF) & ~0xFFFFull;
    const uint64_t image_size = (static_cast<uint64_t>(pe.SizeOfImage()) + 0xFFF) & ~0xFFFull;
    if (!mem_.Map(image_base_, image_size, "image")) {
        error_ = "cannot map image";
        return false;
    }
    const std::vector<uint8_t>& raw = pe.RawBytes();
    const size_t hdr = std::min<size_t>(pe.SizeOfHeaders(), raw.size());
    mem_.Write(image_base_, raw.data(), hdr);
    for (const Pe64Section& s : pe.Sections()) {
        if (s.raw_size == 0 || s.raw_offset >= raw.size()) continue;
        uint64_t n = std::min<uint64_t>({s.raw_size, raw.size() - s.raw_offset,
                                         s.virtual_size ? std::max<uint64_t>(s.virtual_size, 0) : s.raw_size});
        if (s.virtual_size && s.raw_size > s.virtual_size) n = std::min<uint64_t>(n, s.virtual_size);
        if (static_cast<uint64_t>(s.virtual_address) + n > image_size) n = image_size - s.virtual_address;
        if (!mem_.Write(image_base_ + s.virtual_address, raw.data() + s.raw_offset, n)) {
            error_ = "section " + s.name + " outside the image";
            return false;
        }
    }
    // One trampoline per (dll, function); every IAT slot of that import points at it.
    pe_import_first_ = trampolines_.size();
    imports_reported_ = false;
    pe_iat_slots_.clear();
    for (const Pe64Import& imp : pe.Imports()) {
        std::string fn = imp.by_ordinal ? "#" + std::to_string(imp.ordinal) : imp.function_name;
        uint64_t va = NewTrampoline(imp.dll_name, fn);
        if (va == 0 || !WriteU64(imp.iat_va, va)) {
            error_ = "cannot bind import " + imp.dll_name + "!" + fn;
            return false;
        }
        pe_iat_slots_.emplace_back(imp.iat_va, va);
    }
    pe_import_end_ = trampolines_.size();
    WriteU64(kPebVa + 0x10, image_base_); // PEB.ImageBaseAddress
    image_sections_ = pe.Sections();
    image_size_ = image_size;
    const Pe64Tls& tls = pe.Tls();
    if (tls.present && tls.end_raw_data_va >= tls.start_raw_data_va) {
        const uint64_t raw_len = tls.end_raw_data_va - tls.start_raw_data_va;
        tls_block_ = HeapAlloc(raw_len + tls.size_of_zero_fill, true);
        std::vector<uint8_t> tmpl(raw_len);
        if (tls_block_ == 0 || !ReadMem(tls.start_raw_data_va, tmpl.data(), tmpl.size()) ||
            !WriteMem(tls_block_, tmpl.data(), tmpl.size()) || (tls.index_va && !WriteU32(tls.index_va, 0)) ||
            !WriteU64(kTebVa + 0x1000, tls_block_)) {
            error_ = "cannot set up static TLS";
            return false;
        }
        tls_callbacks_ = tls.callbacks;
        // Every later thread gets its own copy of the template as the loader made it (LdrpAllocateTls).
        tls_template_ = std::move(tmpl);
        tls_template_.resize(raw_len + tls.size_of_zero_fill, 0);
        threads_[0]->tls_block = tls_block_;
    }
    if (!InitLoader()) {
        error_ = "cannot map the loader data";
        return false;
    }
    return true;
}


// ---------------------------------------------------------------------------------------------
// Loader view: PEB->Ldr and synthetic DLL images

namespace {
constexpr uint64_t kLdrDataOffset = X64HybridExecutor::kModuleRegionSize - X64HybridExecutor::kModuleSlot;
constexpr uint64_t kLdrEntrySize = 0x140;
constexpr uint64_t kLdrEntriesOffset = 0x100;
constexpr uint64_t kLdrNamesOffset = 0x80000;
constexpr uint64_t kLdrNameSlot = 0x400;
constexpr uint64_t kExportDirRva = 0x1000;

bool IsApiSet(const std::string& dll) { return dll.rfind("api-ms-", 0) == 0 || dll.rfind("ext-ms-", 0) == 0; }
} // namespace

bool X64HybridExecutor::InitLoader() {
    if (!loader_modules_.empty()) return true;
    if (!mem_.IsMapped(kModuleBase, 1) && !mem_.Map(kModuleBase, kModuleRegionSize, "modules")) return false;
    const uint64_t ldr = kModuleBase + kLdrDataOffset;
    WriteU32(ldr + 0x00, 0x58); // PEB_LDR_DATA.Length
    uint8_t one = 1;
    WriteMem(ldr + 0x04, &one, 1); // Initialized
    WriteU64(kPebVa + 0x18, ldr);  // PEB.Ldr
    if (image_base_ != 0) {
        LoaderModule main;
        main.name = Lower(main_module_path_.substr(main_module_path_.find_last_of('\\') + 1));
        main.base = image_base_;
        loader_modules_.push_back(main);
    }
    for (const char* sys : {"ntdll.dll", "kernel32.dll", "kernelbase.dll", "ucrtbase.dll"}) {
        LoaderModule m;
        m.name = sys;
        if (m.name == "ntdll.dll") {
            for (const std::string& nt : NtSyscallNames()) {
                m.exports.push_back(nt);
                m.exports.push_back("Zw" + nt.substr(2));
            }
            m.exports.push_back("KiUserExceptionDispatcher");
            // Entry points AoMRT_s.exe's anti-tamper looks up by name hash in the same export walk
            // (0x14389a195..0x14389a26c); import trampolines: calling one without a shim stops the run.
            for (const char* f : {"DbgUiRemoteBreakin", "RtlAddVectoredExceptionHandler", "RtlExitUserThread",
                                  "RtlRemoveVectoredExceptionHandler", "RtlUserThreadStart"}) {
                m.exports.push_back(f);
            }
        }
        if (m.name == "kernel32.dll" || m.name == "kernelbase.dll") {
            // Time family (x64_time.cpp): a guest may resolve these by name hash without importing them.
            for (const char* f : {"GetSystemTime", "GetLocalTime", "SetSystemTime", "SetLocalTime", "SystemTimeToFileTime",
                                  "FileTimeToSystemTime", "FileTimeToLocalFileTime", "LocalFileTimeToFileTime",
                                  "CompareFileTime", "GetSystemTimeAsFileTime", "GetSystemTimePreciseAsFileTime",
                                  "GetTimeZoneInformation", "GetDynamicTimeZoneInformation",
                                  "SystemTimeToTzSpecificLocalTime", "TzSpecificLocalTimeToSystemTime",
                                  // Volume enumeration & drive info family (x64_shims_crt.cpp).
                                  "FindFirstVolumeW", "FindFirstVolumeA", "FindNextVolumeW", "FindNextVolumeA",
                                  "FindVolumeClose", "GetVolumeNameForVolumeMountPointW", "GetVolumeNameForVolumeMountPointA",
                                  "GetVolumePathNamesForVolumeNameW", "GetVolumePathNamesForVolumeNameA",
                                  "GetVolumeInformationW", "GetVolumeInformationA",
                                  "GetLogicalDriveStringsW", "GetLogicalDriveStringsA",
                                  "GetDriveTypeW", "GetDriveTypeA",
                                  "GetComputerNameW", "GetComputerNameA",
                                  "GetComputerNameExW", "GetComputerNameExA",
                                  "GetProductInfo"}) {
                m.exports.push_back(f);
            }
        }
        if (m.name == "ntdll.dll") {
            for (const char* f : {"RtlTimeToTimeFields", "RtlTimeFieldsToTime", "RtlLocalTimeToSystemTime", "RtlSystemTimeToLocalTime"})
                m.exports.push_back(f);
        }
        loader_modules_.push_back(m);
    }
    // Exports known from the image's own imports; api sets resolve to their host DLL.
    for (const Trampoline& t : trampolines_) {
        if (t.function.empty() || t.function[0] == '#') continue;
        std::string host = t.dll;
        if (IsApiSet(host)) host = host.rfind("api-ms-win-crt-", 0) == 0 ? "ucrtbase.dll" : "kernelbase.dll";
        auto it = std::find_if(loader_modules_.begin(), loader_modules_.end(), [&](const LoaderModule& m) { return m.name == host; });
        if (it == loader_modules_.end()) {
            if (loader_modules_.size() >= kModuleRegionSize / kModuleSlot - 1) continue;
            LoaderModule m;
            m.name = host;
            loader_modules_.push_back(m);
            it = std::prev(loader_modules_.end());
        }
        it->exports.push_back(t.function);
    }
    size_t slot = 0;
    for (size_t i = 0; i < loader_modules_.size(); ++i) {
        LoaderModule& m = loader_modules_[i];
        m.entry = ldr + kLdrEntriesOffset + kLdrEntrySize * i;
        if (m.base == 0) m.base = kModuleBase + kModuleSlot * slot++;
        WriteLoaderModule(m);
    }
    LinkLoaderEntries();
    return true;
}

void X64HybridExecutor::WriteLoaderModule(LoaderModule& m) {
    if (concurrent_) StopNative(); // the guest walks these tables by itself (exports by name hash, PEB->Ldr), without the lock
    // Randomness family (x64_random.cpp): a guest may resolve these by name hash without importing them.
    if (const char* const* extra = X64RandomExports(m.name.c_str())) {
        for (; *extra; ++extra) m.exports.push_back(*extra);
    }
    if (const char* const* extra = X64BcryptExports(m.name.c_str())) { // bcrypt.dll (x64_shims_bcrypt.cpp)
        for (; *extra; ++extra) m.exports.push_back(*extra);
    }
    if (const char* const* extra = X64Crypt32Exports(m.name.c_str())) { // crypt32.dll (x64_shims_crypt32.cpp)
        for (; *extra; ++extra) m.exports.push_back(*extra);
    }
    if (const char* const* extra = X64SspiExports(m.name.c_str())) { // sspicli.dll / secur32.dll (x64_shims_sspi.cpp)
        for (; *extra; ++extra) m.exports.push_back(*extra);
    }
    if (m.name == "advapi32.dll") {
        for (const char* f : {"GetCurrentHwProfileW", "GetCurrentHwProfileA", "LookupPrivilegeValueW",
                               "LookupPrivilegeValueA", "AdjustTokenPrivileges", "LookupPrivilegeNameW",
                               "LookupPrivilegeNameA"}) m.exports.push_back(f);
    }
    if (m.name == "wintrust.dll") {
        for (const char* f : {"WinVerifyTrust", "WinVerifyTrustEx", "WTHelperProvDataFromStateData",
                               "WTHelperGetProvSignerFromChain", "WTHelperGetProvCertFromChain"})
            m.exports.push_back(f);
    }
    // Exception family (x64_exceptions.cpp): VEH, RaiseException, unwinding, NtContinue's neighbours.
    if (const char* const* extra = X64ExceptionExports(m.name.c_str())) {
        for (; *extra; ++extra) m.exports.push_back(*extra);
    }
    std::sort(m.exports.begin(), m.exports.end());
    m.exports.erase(std::unique(m.exports.begin(), m.exports.end()), m.exports.end());
    const bool synthetic = m.base >= kModuleBase && m.base < kModuleBase + kModuleRegionSize;
    uint32_t size_of_image = static_cast<uint32_t>(kModuleSlot);
    if (synthetic) {
        // Headers: DOS stub -> PE32+ with one data directory (exports), no sections.
        std::vector<uint8_t> img(kModuleSlot, 0);
        auto put16 = [&](size_t o, uint16_t v) { std::memcpy(&img[o], &v, 2); };
        auto put32 = [&](size_t o, uint32_t v) { std::memcpy(&img[o], &v, 4); };
        img[0] = 'M'; img[1] = 'Z';
        put32(0x3C, 0x40);
        img[0x40] = 'P'; img[0x41] = 'E';
        put16(0x44, 0x8664);  // Machine
        put16(0x54, 0xF0);    // SizeOfOptionalHeader
        put16(0x56, 0x2022);  // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DLL
        put16(0x58, 0x20B);   // PE32+
        put32(0x58 + 32, 0x1000);       // SectionAlignment
        put32(0x58 + 36, 0x200);        // FileAlignment
        put32(0x58 + 56, size_of_image); // SizeOfImage
        put32(0x58 + 60, 0x400);        // SizeOfHeaders
        put32(0x58 + 108, 16);          // NumberOfRvaAndSizes
        // Export directory + tables.
        const uint32_t n = static_cast<uint32_t>(m.exports.size());
        uint32_t cur = kExportDirRva + 40;
        const uint32_t funcs = cur; cur += 4 * n;
        const uint32_t names = cur; cur += 4 * n;
        const uint32_t ords = cur; cur += 2 * n;
        const uint32_t dll_name = cur;
        std::memcpy(&img[cur], m.name.c_str(), m.name.size() + 1);
        cur += static_cast<uint32_t>(m.name.size() + 1);
        const bool ntdll = m.name == "ntdll.dll";
        const uint32_t names_end = ntdll ? kSyscallStubRva : static_cast<uint32_t>(kModuleSlot);
        for (uint32_t i = 0; i < n; ++i) {
            const std::string& f = m.exports[i];
            if (cur + f.size() + 1 >= names_end) break;
            const int service = ntdll ? SyscallNumber(f) : -1;
            if (service >= 0) {
                // Nt<X> and Zw<X> share one stub, as in the real ntdll.
                put32(funcs + 4 * i, kSyscallStubRva + kSyscallStubStride * static_cast<uint32_t>(service));
            } else if (ntdll && f == "KiUserExceptionDispatcher") {
                put32(funcs + 4 * i, kKiUserExceptionDispatcherRva);
            } else {
                const uint64_t tramp = NewTrampoline(m.name, f);
                put32(funcs + 4 * i, static_cast<uint32_t>(tramp - m.base));
            }
            put32(names + 4 * i, cur);
            put16(ords + 2 * i, static_cast<uint16_t>(i));
            std::memcpy(&img[cur], f.c_str(), f.size() + 1);
            cur += static_cast<uint32_t>(f.size() + 1);
        }
        put32(kExportDirRva + 12, dll_name);
        put32(kExportDirRva + 16, 1); // Base
        put32(kExportDirRva + 20, n);
        put32(kExportDirRva + 24, n);
        put32(kExportDirRva + 28, funcs);
        put32(kExportDirRva + 32, names);
        put32(kExportDirRva + 36, ords);
        put32(0x58 + 112, kExportDirRva);           // DataDirectory[EXPORT].VirtualAddress
        put32(0x58 + 116, cur - kExportDirRva);     // .Size
        WriteMem(m.base, img.data(), cur);
        if (ntdll) {
            // Windows 10/11 x64 ntdll system-call stub (32 bytes with its padding); SharedUserData
            // ->SystemCall (0x7FFE0308) is 0, so the SYSCALL path runs, never INT 2Eh.
            const auto& services = NtSyscallNames();
            for (uint32_t k = 0; k < services.size(); ++k) {
                uint8_t stub[kSyscallStubStride] = {0x4C, 0x8B, 0xD1,                   // mov r10, rcx
                                                    0xB8, 0, 0, 0, 0,                   // mov eax, k
                                                    0xF6, 0x04, 0x25, 0x08, 0x03, 0xFE, 0x7F, 0x01, // test byte [7FFE0308h], 1
                                                    0x75, 0x03,                         // jne +3
                                                    0x0F, 0x05,                         // syscall
                                                    0xC3,                               // ret
                                                    0xCD, 0x2E,                         // int 2Eh
                                                    0xC3,                               // ret
                                                    0x0F, 0x1F, 0x84, 0, 0, 0, 0, 0};   // nop (padding)
                std::memcpy(stub + 4, &k, 4);
                WriteMem(m.base + kSyscallStubRva + kSyscallStubStride * k, stub, sizeof(stub));
            }
            // KiUserExceptionDispatcher, entered with CONTEXT at rsp and EXCEPTION_RECORD at rsp + 0x4F0
            // (x64_exceptions.cpp). Same instructions as Windows 10/11 and Wine's ntdll (byte for byte
            // up to the dispatch call): the Wow64PrepareForException hook runs here, in guest code,
            // with (ExceptionRecord, ContextRecord); then RtlDispatchException + NtContinue / second
            // chance, which the import trampoline "ntdll.dll!KiUserExceptionDispatcher" implements.
            uint8_t ki[0x2B] = {0xFC,                                           // cld
                                0x48, 0x8B, 0x05, 0, 0, 0, 0,                   // mov rax, [rip + Wow64PrepareForException]
                                0x48, 0x85, 0xC0,                               // test rax, rax
                                0x74, 0x0D,                                     // je +0x0D
                                0x48, 0x89, 0xE2,                               // mov rdx, rsp            (ContextRecord)
                                0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x04, 0x00, 0x00, // lea rcx, [rsp + 0x4F0]  (ExceptionRecord)
                                0xFF, 0xD0,                                     // call rax
                                0x48, 0x89, 0xE2,                               // mov rdx, rsp
                                0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x04, 0x00, 0x00, // lea rcx, [rsp + 0x4F0]
                                0xE8, 0, 0, 0, 0,                               // call dispatch (trampoline)
                                0xCC};                                          // int3 (never returns)
            const int32_t disp = static_cast<int32_t>(kWow64PrepareForExceptionRva) - static_cast<int32_t>(kKiUserExceptionDispatcherRva + 8);
            std::memcpy(ki + 4, &disp, 4);
            const uint64_t ki_tramp = NewTrampoline(m.name, "KiUserExceptionDispatcher");
            const int64_t rel = static_cast<int64_t>(ki_tramp) - static_cast<int64_t>(m.base + kKiUserExceptionDispatcherRva + 0x2A);
            const int32_t rel32 = static_cast<int32_t>(rel);
            std::memcpy(ki + 0x26, &rel32, 4);
            WriteMem(m.base + kKiUserExceptionDispatcherRva, ki, sizeof(ki));
        }
    } else if (m.is_guest_dll) {
        size_of_image = m.guest_size;
    } else {
        size_of_image = static_cast<uint32_t>(image_size_);
    }
    // LDR_DATA_TABLE_ENTRY fields (links are set by LinkLoaderEntries).
    const uint64_t names_va = kModuleBase + kLdrDataOffset + kLdrNamesOffset + kLdrNameSlot * ((m.entry - (kModuleBase + kLdrDataOffset + kLdrEntriesOffset)) / kLdrEntrySize);
    const std::string full = synthetic ? "C:\\Windows\\System32\\" + m.name : (m.is_guest_dll ? m.full_path : main_module_path_);
    const std::string base_name = full.substr(full.find_last_of('\\') + 1);
    auto put_ustr = [&](uint64_t field, uint64_t buf, const std::string& str) {
        std::vector<uint16_t> w(str.begin(), str.end());
        w.push_back(0);
        WriteMem(buf, w.data(), 2 * w.size());
        const uint16_t len = static_cast<uint16_t>(2 * str.size()), max = static_cast<uint16_t>(len + 2);
        WriteMem(field, &len, 2);
        WriteMem(field + 2, &max, 2);
        WriteU64(field + 8, buf);
    };
    WriteU64(m.entry + 0x30, m.base);                  // DllBase
    WriteU64(m.entry + 0x38, synthetic ? 0 : (m.is_guest_dll ? m.guest_entry : entry_point_)); // EntryPoint
    WriteU32(m.entry + 0x40, size_of_image);           // SizeOfImage
    put_ustr(m.entry + 0x48, names_va, full);          // FullDllName
    put_ustr(m.entry + 0x58, names_va + 0x300, base_name); // BaseDllName
    WriteU32(m.entry + 0x68, (synthetic || m.is_guest_dll) ? 0x000CC2C4u : 0x0000C2CCu); // Flags (image dll / entry processed)
    const uint16_t load_count = 0xFFFF;
    WriteMem(m.entry + 0x6C, &load_count, 2);
    WriteU64(m.entry + 0x70, m.entry + 0x70);          // HashLinks: self
    WriteU64(m.entry + 0x78, m.entry + 0x70);
}

void X64HybridExecutor::LinkLoaderEntries() {
    if (concurrent_) StopNative();
    const uint64_t ldr = kModuleBase + kLdrDataOffset;
    // (list offset in the entry, list head in PEB_LDR_DATA, skips the main image)
    const struct { uint64_t off, head; bool skip_main; } lists[] = {{0x00, 0x10, false}, {0x10, 0x20, false}, {0x20, 0x30, true}};
    for (const auto& l : lists) {
        std::vector<uint64_t> nodes;
        for (const LoaderModule& m : loader_modules_) {
            if (l.skip_main && m.base == image_base_ && image_base_ != 0) continue;
            nodes.push_back(m.entry + l.off);
        }
        const uint64_t head = ldr + l.head;
        if (nodes.empty()) { WriteU64(head, head); WriteU64(head + 8, head); continue; }
        WriteU64(head, nodes.front());
        WriteU64(head + 8, nodes.back());
        for (size_t i = 0; i < nodes.size(); ++i) {
            WriteU64(nodes[i], i + 1 < nodes.size() ? nodes[i + 1] : head);   // Flink
            WriteU64(nodes[i] + 8, i > 0 ? nodes[i - 1] : head);              // Blink
        }
    }
}

void X64HybridExecutor::FlushLoader() {
    if (!loader_dirty_) return;
    loader_dirty_ = false;
    for (LoaderModule& m : loader_modules_) {
        if (m.base != image_base_) WriteLoaderModule(m);
    }
}

uint64_t X64HybridExecutor::LoaderModuleBase(const std::string& dll) const {
    const std::string d = Lower(dll);
    for (const LoaderModule& m : loader_modules_) {
        if (m.name == d) return m.base;
    }
    return 0;
}

std::string X64HybridExecutor::LoaderModuleName(uint64_t base) const {
    for (const LoaderModule& m : loader_modules_) {
        if (m.base == base) return m.name;
    }
    for (const GuestDll& g : guest_dlls_) {
        if (g.base == base) return g.name;
    }
    return std::string();
}

std::vector<uint64_t> X64HybridExecutor::LoaderModuleBases() const {
    std::vector<uint64_t> out;
    out.reserve(loader_modules_.size());
    for (const LoaderModule& m : loader_modules_) out.push_back(m.base);
    return out;
}

uint64_t X64HybridExecutor::AddLoaderModule(const std::string& dll) {
    if (!InitLoader()) return 0;
    const std::string d = Lower(dll);
    if (uint64_t b = LoaderModuleBase(d)) return b;
    size_t synthetic = 0;
    for (const LoaderModule& m : loader_modules_) synthetic += m.base != image_base_ ? 1 : 0;
    if (synthetic >= kModuleRegionSize / kModuleSlot - 1) return 0;
    LoaderModule m;
    m.name = d;
    m.base = kModuleBase + kModuleSlot * synthetic;
    m.entry = kModuleBase + kLdrDataOffset + kLdrEntriesOffset + kLdrEntrySize * loader_modules_.size();
    loader_modules_.push_back(m);
    WriteLoaderModule(loader_modules_.back());
    LinkLoaderEntries();
    return loader_modules_.back().base;
}

void X64HybridExecutor::RegisterGuestDllInLdr(const std::string& dll, uint64_t base, uint32_t size, uint64_t entry) {
    if (!InitLoader()) return;
    // On Windows, loading WinHTTP / PlayFab / signed DLLs pulls in wintrust.dll (WinVerifyTrust).
    if (!LoaderModuleBase("wintrust.dll")) AddLoaderModule("wintrust.dll");
    const std::string d = Lower(dll);
    const size_t slash = main_module_path_.find_last_of('\\');
    const std::string dir = slash == std::string::npos ? "C:\\" : main_module_path_.substr(0, slash + 1);
    const std::string full = dir + dll;
    for (LoaderModule& m : loader_modules_) {
        if (m.name == d) {
            m.base = base;
            m.is_guest_dll = true;
            m.guest_size = size;
            m.guest_entry = entry;
            m.full_path = full;
            WriteLoaderModule(m);
            return;
        }
    }
    LoaderModule m;
    m.name = d;
    m.base = base;
    m.entry = kModuleBase + kLdrDataOffset + kLdrEntriesOffset + kLdrEntrySize * loader_modules_.size();
    m.is_guest_dll = true;
    m.guest_size = size;
    m.guest_entry = entry;
    m.full_path = full;
    loader_modules_.push_back(std::move(m));
    WriteLoaderModule(loader_modules_.back());
    LinkLoaderEntries();
}

void X64HybridExecutor::AddLoaderExport(const std::string& dll, const std::string& function) {
    if (!InitLoader()) return;
    const std::string d = Lower(dll);
    if (!LoaderModuleBase(d)) AddLoaderModule(d);
    for (LoaderModule& m : loader_modules_) {
        if (m.name == d) {
            if (std::find(m.exports.begin(), m.exports.end(), function) != m.exports.end()) return; // already exported
            m.exports.push_back(function);
            loader_dirty_ = true;
            return;
        }
    }
}

void X64HybridExecutor::SetMainModulePath(const std::string& windows_path) {
    main_module_path_ = windows_path;
    for (LoaderModule& m : loader_modules_) {
        if (m.base == image_base_ && image_base_ != 0) {
            m.name = Lower(windows_path.substr(windows_path.find_last_of('\\') + 1));
            WriteLoaderModule(m);
        }
    }
}

void X64HybridExecutor::RegisterImport(const std::string& name, ImportHandler handler) {
    auto bang = name.find('!');
    std::string key = bang == std::string::npos ? name : Lower(name.substr(0, bang)) + name.substr(bang);
    handlers_[key] = std::move(handler);
    ++handlers_gen_;
    inline_by_name_.erase(key);
    DropInlineTable(); // also when only one DLL's `name` changes: its trampolines ran the inline version of the generic one
}

// RunInlineImport uses the table without asking FindHandler, which fills it again as each import goes through its handler.
void X64HybridExecutor::DropInlineTable() {
    if (!inline_table_ || !inline_table_used_) return;
    for (size_t i = 0; i < kInlineSlots; ++i) inline_table_[i].store(nullptr, std::memory_order_relaxed);
    inline_table_used_ = false;
}

void X64HybridExecutor::SetInlineImport(const std::string& name, InlineImport fn) {
    const size_t bang = name.find('!');
    const std::string key = bang == std::string::npos ? name : Lower(name.substr(0, bang)) + name.substr(bang);
    if (!handlers_.count(key)) return;
    inline_by_name_[key] = &inline_fns_.emplace_back(std::move(fn));
    ++handlers_gen_;
    DropInlineTable();
}

// ---------------------------------------------------------------------------------------------
// Direct NT system calls

const std::vector<std::string>& X64HybridExecutor::NtSyscallNames() {
    // Append-only: a service's number is its index. The first block, alphabetical, is the set of
    // services AoMRT_s.exe's anti-tamper issues directly (53 SYSCALL wrappers at 0x1438b797e and
    // 0x1438c5cxx..0x1438c85xx, each passing the hash of an Nt name to the lookup at 0x14389ddc4).
    static const std::vector<std::string> names = {
        "NtAllocateVirtualMemory", "NtAllocateVirtualMemoryEx", "NtClose", "NtCreateEvent", "NtCreateFile",
        "NtCreateSection", "NtCreateSemaphore", "NtCreateThreadEx", "NtDeviceIoControlFile", "NtDuplicateObject",
        "NtEnumerateKey", "NtFlushInstructionCache", "NtFreeVirtualMemory", "NtGetContextThread", "NtGetWriteWatch",
        "NtMapViewOfSection", "NtOpenKey", "NtOpenProcess", "NtOpenThread", "NtProtectVirtualMemory",
        "NtQueryInformationFile", "NtQueryInformationProcess", "NtQueryInformationThread", "NtQueryKey",
        "NtQueryPerformanceCounter", "NtQuerySystemInformation", "NtQuerySystemTime", "NtQueryValueKey",
        "NtQueryVirtualMemory", "NtRaiseHardError", "NtReadVirtualMemory", "NtReleaseSemaphore",
        "NtRemoveProcessDebug", "NtResetEvent", "NtResetWriteWatch", "NtResumeProcess", "NtResumeThread",
        "NtSetContextThread", "NtSetDebugFilterState", "NtSetEvent", "NtSetInformationDebugObject",
        "NtSetInformationFile", "NtSetInformationProcess", "NtSetInformationThread", "NtSuspendProcess",
        "NtSuspendThread", "NtTerminateProcess", "NtUnloadDriver", "NtUnmapViewOfSection", "NtWaitForMultipleObjects",
        "NtWaitForSingleObject", "NtYieldExecution",
        // Appended (numbers 0x34+): file I/O that the first block's NtCreateFile / NtQueryInformationFile
        // need around them (CreateFileW-style open, ReadFile).
        "NtOpenFile", "NtReadFile",
        // 0x36+: exception delivery (x64_exceptions.cpp). AoMRT_s.exe's exception hook resumes with a direct
        // NtContinue (its 53rd SYSCALL wrapper, 0x1438b79f1, hash 0xea7d07e4bae3f1cc).
        "NtContinue", "NtRaiseException",
        // 0x38+: the rest of the NT synchronization family around the first block's NtCreateEvent /
        // NtCreateSemaphore / NtWaitFor* (x64_shims_crt.cpp, RegisterNtSync).
        "NtDelayExecution", "NtOpenEvent", "NtClearEvent", "NtPulseEvent", "NtQueryEvent", "NtOpenSemaphore",
        "NtQuerySemaphore", "NtCreateMutant", "NtOpenMutant", "NtReleaseMutant", "NtQueryMutant",
        // 0x43+: registry keys beyond the first block's NtOpenKey / NtQueryKey / NtQueryValueKey /
        // NtEnumerateKey (x64_nt_registry.cpp).
        "NtOpenKeyEx", "NtCreateKey", "NtEnumerateValueKey",
        // 0x46+: volume / filesystem queries around NtCreateFile on a volume device (\??\C:).
        "NtQueryVolumeInformationFile", "NtFsControlFile", "NtQueryAttributesFile",
        "NtQueryFullAttributesFile", "NtQueryDirectoryFile",
    };
    return names;
}

int X64HybridExecutor::SyscallNumber(const std::string& name) {
    if (name.size() < 3 || !((name[0] == 'N' && name[1] == 't') || (name[0] == 'Z' && name[1] == 'w'))) return -1;
    static const std::unordered_map<std::string, int> index = [] {
        std::unordered_map<std::string, int> m;
        const auto& n = NtSyscallNames();
        for (size_t i = 0; i < n.size(); ++i) m.emplace(n[i].substr(2), static_cast<int>(i));
        return m;
    }();
    auto it = index.find(name.substr(2));
    return it == index.end() ? -1 : it->second;
}

void X64HybridExecutor::RegisterSyscall(const std::string& nt_name, SyscallHandler handler) {
    const int n = SyscallNumber(nt_name);
    if (n < 0) return;
    syscalls_[static_cast<uint32_t>(n)] = handler;
    // Called through an import trampoline: the Windows x64 call ABI puts arg 0 in RCX; the stub would
    // have copied it to R10, and stack arguments sit at the same offsets.
    ImportHandler via_import = [handler](X64CpuState& cpu, X64HybridExecutor& e) {
        cpu.gpr[X64CpuState::R10] = cpu.gpr[X64CpuState::RCX];
        e.T().syscall_stop.clear();
        const uint32_t status = handler(e);
        if (!e.T().syscall_stop.empty()) return false; // ShimFailed (the text is in the handler's case)
        if (!e.T().context_replaced && !e.T().pending_stop) cpu.gpr[X64CpuState::RAX] = status;
        return true;
    };
    const std::string tail = nt_name.substr(2);
    RegisterImport("ntdll.dll!Nt" + tail, via_import);
    RegisterImport("ntdll.dll!Zw" + tail, via_import);
}

uint64_t X64HybridExecutor::SyscallArg(int index) const {
    switch (index) {
        case 0: return T().cpu.gpr[X64CpuState::R10];
        case 1: return T().cpu.gpr[X64CpuState::RDX];
        case 2: return T().cpu.gpr[X64CpuState::R8];
        case 3: return T().cpu.gpr[X64CpuState::R9];
        default: {
            uint64_t v = 0;
            ReadU64(T().cpu.gpr[X64CpuState::RSP] + 0x28 + 8 * static_cast<uint64_t>(index - 4), v);
            return v;
        }
    }
}

uint64_t X64HybridExecutor::SyscallStub(const std::string& name) const {
    const int n = SyscallNumber(name);
    const uint64_t base = LoaderModuleBase("ntdll.dll");
    if (n < 0 || base == 0) return 0;
    return base + kSyscallStubRva + kSyscallStubStride * static_cast<uint64_t>(n);
}

bool X64HybridExecutor::DispatchSyscall(uint64_t syscall_rip, uint64_t next_rip, std::string& error) {
    using R = X64CpuState;
    const uint32_t n = static_cast<uint32_t>(T().cpu.gpr[R::RAX]);
    const auto& names = NtSyscallNames();
    auto it = syscalls_.find(n);
    if (it == syscalls_.end()) {
        char text[192];
        if (n < names.size()) {
            std::snprintf(text, sizeof(text), "syscall 0x%x (%s) not implemented, at 0x%llx", n, names[n].c_str(),
                          static_cast<unsigned long long>(syscall_rip));
        } else {
            std::snprintf(text, sizeof(text), "unknown syscall number 0x%x at 0x%llx (the synthetic ntdll exports 0..0x%zx)", n,
                          static_cast<unsigned long long>(syscall_rip), names.size() - 1);
        }
        error = text;
        return false;
    }
    // What the SYSCALL instruction itself leaves (the kernel returns with SYSRET).
    const uint64_t saved_rcx = T().cpu.gpr[R::RCX], saved_r11 = T().cpu.gpr[R::R11];
    T().cpu.gpr[R::RCX] = next_rip;
    T().cpu.gpr[R::R11] = T().cpu.rflags;
    if (n >= quiet_syscalls_.size() || !quiet_syscalls_[n]) {
        ++imports_dispatched_;
        if (import_logging_) {
            uint64_t ret = 0;
            ReadU64(T().cpu.gpr[R::RSP], ret);
            import_log_.push_back(X64ImportCall{"syscall", names[n], syscall_rip, ret, StepsExecuted(), last_tid_cache_});
        }
    }
    T().syscall_stop.clear();
    const uint32_t status = it->second(*this);
    if (T().pending_stop) { // StopRun (second chance of an exception): the caller throws with T().pending_reason
        error = T().pending_error;
        return false;
    }
    if (T().context_replaced) return true; // NtContinue: the CONTEXT holds RAX, RCX, R11 and rip
    if (!T().syscall_stop.empty()) {
        T().cpu.gpr[R::RCX] = saved_rcx;
        T().cpu.gpr[R::R11] = saved_r11;
        char text[96];
        std::snprintf(text, sizeof(text), "syscall 0x%x (%s) at 0x%llx: ", n, names[n].c_str(),
                      static_cast<unsigned long long>(syscall_rip));
        error = text + T().syscall_stop;
        T().syscall_stop.clear();
        return false;
    }
    T().cpu.gpr[R::RAX] = status; // NTSTATUS, zero-extended
    if (concurrent_) WakeReady(T());
    return true;
}

X64HybridExecutor::ImportCoverage X64HybridExecutor::CheckImportCoverage() const {
    ImportCoverage cov;
    std::unordered_set<std::string> dlls;
    for (size_t i = pe_import_first_; i < pe_import_end_ && i < trampolines_.size(); ++i) {
        const Trampoline& t = trampolines_[i];
        ++cov.total;
        dlls.insert(t.dll);
        if (!FindHandler(t)) cov.missing.push_back(t.dll + "!" + t.function);
    }
    cov.dlls = dlls.size();
    return cov;
}

const X64HybridExecutor::ImportHandler* X64HybridExecutor::FindHandler(const Trampoline& t) const {
    if (t.handler_gen == handlers_gen_) return t.handler;
    auto it = handlers_.find(t.dll + "!" + t.function);
    if (it == handlers_.end()) it = handlers_.find(t.function);
    t.handler = it != handlers_.end() ? &it->second : nullptr; // unordered_map nodes are stable
    t.handler_gen = handlers_gen_;
    if (inline_table_) {
        const auto in = it != handlers_.end() ? inline_by_name_.find(it->first) : inline_by_name_.end();
        const InlineImport* const fn = in != inline_by_name_.end() ? in->second : nullptr;
        const size_t idx = static_cast<size_t>((trampoline_by_key_.at(ImportKey(t.dll, t.function)) - kTrampolineBase) / kTrampolineStride);
        if (idx < kInlineSlots) inline_table_[idx].store(fn, std::memory_order_release);
        if (fn) inline_table_used_ = true;
    }
    return t.handler;
}

uint64_t X64HybridExecutor::Arg(int index) const {
    switch (index) {
        case 0: return T().cpu.gpr[X64CpuState::RCX];
        case 1: return T().cpu.gpr[X64CpuState::RDX];
        case 2: return T().cpu.gpr[X64CpuState::R8];
        case 3: return T().cpu.gpr[X64CpuState::R9];
        default: {
            uint64_t v = 0;
            ReadU64(T().cpu.gpr[X64CpuState::RSP] + 8 + 32 + 8 * static_cast<uint64_t>(index - 4), v);
            return v;
        }
    }
}

std::string X64HybridExecutor::ReadCString(uint64_t va, size_t max_len) const {
    std::string s;
    for (size_t i = 0; i < max_len; ++i) {
        char c = 0;
        if (!mem_.Read(va + i, &c, 1) || c == 0) break;
        s.push_back(c);
    }
    return s;
}

bool X64HybridExecutor::Push64(uint64_t v) {
    if (!WriteU64(T().cpu.gpr[X64CpuState::RSP] - 8, v)) return false;
    T().cpu.gpr[X64CpuState::RSP] -= 8;
    return true;
}

bool X64HybridExecutor::Pop64(uint64_t& out) {
    if (!ReadU64(T().cpu.gpr[X64CpuState::RSP], out)) return false;
    T().cpu.gpr[X64CpuState::RSP] += 8;
    return true;
}

namespace {

// Diagnostic: MACKY_X64_DLL_TRACE=<dll>[,<dll>...] prints the exe's calls into those guest DLLs with their result.
bool DllTraced(const std::string& dll) {
    static const std::string list = [] {
        const char* v = std::getenv("MACKY_X64_DLL_TRACE");
        std::string s = v && *v ? "," + std::string(v) + "," : "";
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }();
    if (list.empty()) return false;
    std::string name = "," + dll + ",";
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return list.find(name) != std::string::npos;
}

} // namespace

// The call goes through CallGuest so that its result can be read. A line repeats only when something in it changed for the
// same function and first argument (a per-frame getter prints its transitions): the integer arguments, a string argument,
// XMM1/XMM2 as floats, RAX and the u32 the second and third arguments point to after the call. Arguments past the eighth
// are not passed on, and neither are changes the callee makes to its own stack arguments.
void X64HybridExecutor::TraceGuestDllCall(const std::string& function, uint64_t export_va) {
    const uint64_t a[8] = {Arg(0), Arg(1), Arg(2), Arg(3), Arg(4), Arg(5), Arg(6), Arg(7)};
    auto text = [&](uint64_t va) {
        const std::string s = va >= 0x10000 ? ReadCString(va, 120) : std::string();
        const bool printable = s.size() >= 3 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7F; });
        return printable ? " \"" + s + "\"" : std::string();
    };
    float f1 = 0, f2 = 0;
    std::memcpy(&f1, T().cpu.ymm[1], 4);
    std::memcpy(&f2, T().cpu.ymm[2], 4);
    char line[512];
    std::snprintf(line, sizeof line, "0x%llx, 0x%llx, 0x%llx, 0x%llx; xmm1=%g xmm2=%g%s", static_cast<unsigned long long>(a[0]),
                  static_cast<unsigned long long>(a[1]), static_cast<unsigned long long>(a[2]), static_cast<unsigned long long>(a[3]), f1, f2,
                  text(a[1]).c_str());
    const uint64_t rax = CallGuest(export_va, {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]});
    if (T().guest_call_failed) return;
    uint32_t out1 = 0, out2 = 0;
    ReadU32(a[1], out1);
    ReadU32(a[2], out2);
    char result[96];
    std::snprintf(result, sizeof result, " -> %lld, [rdx]=0x%x [r8]=0x%x", static_cast<long long>(rax), out1, out2);
    static std::unordered_map<std::string, std::string> last; // under the executor's lock, like every import
    const std::string now = line + std::string(result);
    std::string& was = last[function + std::to_string(a[0])];
    if (was == now) return;
    was = now;
    std::fprintf(stderr, "[dll_trace] step=%llu %s(%s\n", static_cast<unsigned long long>(StepsExecuted()), function.c_str(), now.c_str());
}

bool X64HybridExecutor::DispatchImport(X64RunResult& result) {
    const uint64_t off = T().cpu.rip - kTrampolineBase;
    const size_t idx = static_cast<size_t>(off / kTrampolineStride);
    uint64_t ret = 0;
    ReadU64(T().cpu.gpr[X64CpuState::RSP], ret);
    if (off % kTrampolineStride != 0 || idx >= trampolines_.size()) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "jump into the trampoline region outside any import";
        return false;
    }
    const Trampoline& t = trampolines_[idx];
    const ImportHandler* h = FindHandler(t);
    if (!h) {
        // Save caller argument registers in case lazy LoadGuestDll runs TLS callbacks / DllMain via CallGuest.
        const X64CpuState saved_regs = T().cpu;
        const uint64_t export_va = ResolveGuestDllExport(t.dll, t.function);
        if (export_va != 0) {
            T().cpu = saved_regs;
            if (!t.quiet) {
                ++imports_dispatched_;
                if (import_logging_) import_log_.push_back(X64ImportCall{t.dll, t.function, T().prev_rip, ret, StepsExecuted(), last_tid_cache_});
            }
            if (DllTraced(t.dll)) TraceGuestDllCall(t.function, export_va);
            else {
                T().cpu.rip = export_va;
                return true;
            }
            if (!T().guest_call_failed) {
                uint64_t back = 0;
                Pop64(back);
                T().cpu.rip = back;
                return true;
            }
        }
        if (T().guest_call_failed) {
            T().guest_call_failed = false;
            const X64RunResult& g = T().guest_call_result;
            result.reason = g.reason;
            result.error = g.error + " (inside guest DLL init for " + t.dll + "!" + t.function + ")";
            result.import_dll = g.import_dll;
            result.import_function = g.import_function;
            result.import_caller_rip = g.import_caller_rip;
            result.import_return_address = g.import_return_address;
            result.exit_code = g.exit_code;
            if (g.reason == X64StopReason::ExitRequested) exit_requested_ = true;
            return false;
        }
        result.reason = X64StopReason::UnsupportedImport;
        result.import_dll = t.dll;
        result.import_function = t.function;
        result.import_caller_rip = T().prev_rip;
        result.import_return_address = ret;
        result.error = "unsupported import " + t.dll + "!" + t.function;
        return false;
    }
    if (!t.quiet) {
        ++imports_dispatched_;
        if (import_logging_) import_log_.push_back(X64ImportCall{t.dll, t.function, T().prev_rip, ret, StepsExecuted(), last_tid_cache_});
        // Diagnostic: MACKY_X64_IMPORT_TRACE_FROM=<steps> prints every dispatched import from that step on (stderr).
        static const uint64_t trace_from = [] {
            const char* v = std::getenv("MACKY_X64_IMPORT_TRACE_FROM");
            return v && *v ? std::strtoull(v, nullptr, 0) : ~0ull;
        }();
        // Diagnostic: MACKY_X64_WATCH_U32=<watch>[,<watch>...] prints the first import dispatched after a watched u32 changes.
        // <watch> is <va>, or a pointer chain <va>><offset>[><offset>...]: a u64 read at each step, plus the offset.
        struct Watch { std::string text; std::vector<uint64_t> chain; uint32_t last = 0; bool primed = false; };
        static std::vector<Watch> watches = [] {
            std::vector<Watch> out;
            const char* v = std::getenv("MACKY_X64_WATCH_U32");
            std::string all = v ? v : "";
            for (size_t at = 0; at < all.size();) {
                const size_t end = std::min(all.find(',', at), all.size());
                Watch w;
                w.text = all.substr(at, end - at);
                for (size_t q = 0; q < w.text.size();) {
                    const size_t gt = std::min(w.text.find('>', q), w.text.size());
                    w.chain.push_back(std::strtoull(w.text.substr(q, gt - q).c_str(), nullptr, 0));
                    q = gt + 1;
                }
                if (!w.chain.empty()) out.push_back(std::move(w));
                at = end + 1;
            }
            return out;
        }();
        for (Watch& w : watches) {
            uint64_t va = w.chain[0];
            bool readable = true;
            for (size_t i = 1; i < w.chain.size() && readable; ++i) {
                uint64_t p = 0;
                readable = ReadU64(va, p) && p != 0;
                va = p + w.chain[i];
            }
            uint32_t now = 0;
            if (!readable || !ReadU32(va, now) || (w.primed && now == w.last)) continue;
            if (w.primed || w.chain.size() > 1)
                std::fprintf(stderr, "[watch_u32] %s: 0x%x -> 0x%x at step=%llu tid=0x%x next import %s!%s ret=0x%llx\n", w.text.c_str(), w.last, now,
                             static_cast<unsigned long long>(StepsExecuted()), last_tid_cache_, t.dll.c_str(), t.function.c_str(),
                             static_cast<unsigned long long>(ret));
            w.last = now;
            w.primed = true;
        }
        if (trace_from != ~0ull && StepsExecuted() >= trace_from)
            std::fprintf(stderr, "[import_trace] step=%llu tid=0x%x %s!%s ret=0x%llx rcx=0x%llx rdx=0x%llx\n",
                         static_cast<unsigned long long>(StepsExecuted()), last_tid_cache_, t.dll.c_str(), t.function.c_str(),
                         static_cast<unsigned long long>(ret), static_cast<unsigned long long>(T().cpu.gpr[X64CpuState::RCX]),
                         static_cast<unsigned long long>(T().cpu.gpr[X64CpuState::RDX]));
    }
    const uint64_t import_from = token_trace_ns_ ? HostNs() : 0;
    static const bool lock_trace = std::getenv("MACKY_X64_LOCK_TRACE") != nullptr;
    const uint64_t from = lock_trace ? HostNs() : 0;
    const bool ok = [&] {
        try {
            return (*h)(T().cpu, *this);
        } catch (const std::exception& e) { // a handler's own bug, not GuestResume or ThreadUnwind: it ends the process, so say whose it is
            const X64CpuState& c = T().cpu;
            std::fprintf(stderr, "[x64] %s!%s threw \"%s\" (rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx, returns to 0x%llx)\n", t.dll.c_str(), t.function.c_str(), e.what(),
                         (unsigned long long)c.gpr[1], (unsigned long long)c.gpr[2], (unsigned long long)c.gpr[8], (unsigned long long)c.gpr[9], (unsigned long long)ret);
            throw;
        }
    }();
    if (concurrent_ && !t.never_wakes) WakeReady(T());
    if (lock_trace) NoteImportHold(t, HostNs() - from);
    if (token_trace_ns_) {
        // Its last stretch: a shim that waited or called the guest passed scheduling points on the way.
        const uint64_t ns = HostNs() - std::max(import_from, token_point_ns_);
        if (ns > token_import_ns_) {
            token_import_ns_ = ns;
            token_import_ = idx;
            token_import_ret_ = ret;
        }
    }
    static const uint64_t ret_trace_from = [] {
        const char* v = std::getenv("MACKY_X64_IMPORT_TRACE_FROM");
        return v && *v ? std::strtoull(v, nullptr, 0) : ~0ull;
    }();
    if (ret_trace_from != ~0ull && !t.quiet && StepsExecuted() >= ret_trace_from)
        std::fprintf(stderr, "[import_trace]   -> rax=0x%llx (%s)\n", static_cast<unsigned long long>(T().cpu.gpr[X64CpuState::RAX]),
                     t.function.c_str());
    if (T().guest_call_failed) {
        // A guest function the shim called (CallGuest) stopped: report that stop, not the shim.
        T().guest_call_failed = false;
        const X64RunResult& g = T().guest_call_result;
        result.reason = g.reason;
        result.error = g.error + " (inside a guest call made by " + t.dll + "!" + t.function + ")";
        result.import_dll = g.import_dll;
        result.import_function = g.import_function;
        result.import_caller_rip = g.import_caller_rip;
        result.import_return_address = g.import_return_address;
        result.exit_code = g.exit_code;
        if (g.reason == X64StopReason::ExitRequested) exit_requested_ = true;
        return false;
    }
    if (T().pending_stop) { // StopRun from the shim
        T().pending_stop = false;
        T().context_replaced = false;
        result.reason = T().pending_reason;
        result.error = T().pending_error;
        result.exception_code = T().pending_code;
        result.exception_address = T().pending_address;
        result.import_dll = t.dll;
        result.import_function = t.function;
        result.import_caller_rip = T().prev_rip;
        result.import_return_address = ret;
        return false;
    }
    if (!ok) {
        result.reason = X64StopReason::ShimFailed;
        result.import_dll = t.dll;
        result.import_function = t.function;
        result.import_caller_rip = T().prev_rip;
        result.import_return_address = ret;
        result.error = "shim failed: " + t.dll + "!" + t.function;
        return false;
    }
    if (ConsumeContextReplaced()) { // NtContinue / RtlRestoreContext / RtlUnwindEx: the CPU is already where it resumes
        if (exit_requested_) {
            result.reason = X64StopReason::ExitRequested;
            result.exit_code = exit_code_;
            return false;
        }
        return true;
    }
    // The shim returns like a Windows x64 callee: pop the return address (args stay, caller cleans).
    uint64_t back = 0;
    if (!Pop64(back)) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "import return: stack unmapped";
        return false;
    }
    T().cpu.rip = back;
    if (exit_requested_) {
        result.reason = X64StopReason::ExitRequested;
        result.exit_code = exit_code_;
        return false;
    }
    return true;
}

void RaiseHostPriority();

X64RunResult X64HybridExecutor::Run(uint64_t start_rip, uint64_t max_steps) {
    RaiseHostPriority();
    X64RunResult result;
    if (!imports_reported_ && pe_import_end_ > pe_import_first_) { // one line up front, as in the x86 executor
        imports_reported_ = true;
        const ImportCoverage cov = CheckImportCoverage();
        std::string list;
        for (size_t i = 0; i < cov.missing.size() && i < 12; ++i) list += (i ? ", " : "") + cov.missing[i];
        if (cov.missing.size() > 12) list += ", ...";
        std::fprintf(stderr, "[imports] %zu imports from %zu DLLs, %zu without shim%s%s\n", cov.total, cov.dlls,
                     cov.missing.size(), cov.missing.empty() ? "" : " (fail when called): ", list.c_str());
    }
    X64Thread& t = T(); // the main thread (Run is not called from guest threads)
    X64CpuState& cpu = t.cpu;
    exit_requested_ = false;
    t.guest_call_failed = false;
    t.call_depth = 0;
    // Enter as if CALLed: RSP is 16-byte aligned before the return address is pushed.
    cpu.gpr[X64CpuState::RSP] &= ~0xFull;
    if (!Push64(kReturnSentinel)) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "stack unmapped";
        result.final_cpu = cpu;
        result.thread_id = t.id;
        return result;
    }
    cpu.rip = start_rip;
    FlushLoader();
    const uint64_t first = StepsExecuted();
    step_end_ = max_steps != 0 ? first + max_steps : 0;
    const bool was_in_run = in_run_;
    run_stop_pending_ = false;
    in_run_ = t.index == 0;
    if (concurrent_ && in_run_ && !was_in_run) {
        ++run_serial_;
        for (const auto& w : threads_) Unpark(*w); // they start once this thread lets go of the lock
    }
    t.steps_in = first;
    UpdateQuantum();
    bool aborted = false;
    for (;;) {
        try {
            RunLoop(kReturnSentinel, result);
            break;
        } catch (const GuestResume&) {
            t.call_depth = 0; // every nested guest call was abandoned; cpu holds the resumed state
        } catch (const ThreadUnwind& u) {
            if (u.kind != ThreadUnwind::Abort) {
                if (concurrent_) StopNative();
                in_run_ = was_in_run;
                throw;
            }
            // Another thread stopped the run (or every thread waits forever): report that stop. This thread's
            // own wait or quantum in progress is abandoned, as is the import it was in.
            aborted = true;
            result = run_stop_;
            run_stop_pending_ = false;
            t.call_depth = 0;
            t.guest_call_failed = t.pending_stop = t.context_replaced = false;
            t.syscall_stop.clear();
            t.state = X64Thread::State::Runnable;
            t.wait_ready = nullptr;
            break;
        }
    }
    if (concurrent_ && !was_in_run) StopNative(); // from here on the host is alone: the others wait for the next Run
    in_run_ = was_in_run;
    const uint64_t now = StepsExecuted();
    if (!concurrent_) t.steps += now - t.steps_in;
    t.steps_in = now;
    result.steps = now - first;
    if (!aborted) {
        result.rip = cpu.rip;
        result.final_cpu = cpu;
        result.thread_id = t.id;
    }
    PublishProgress(t, result.rip);
    if (!aborted) last_tid_.store(last_tid_cache_ = result.thread_id, std::memory_order_relaxed);
    return result;
}

X64RunResult X64HybridExecutor::RunTlsCallbacks(uint32_t reason, uint64_t max_steps) {
    X64RunResult total;
    total.reason = X64StopReason::Returned;
    for (uint64_t cb : tls_callbacks_) {
        T().cpu.gpr[X64CpuState::RCX] = image_base_;
        T().cpu.gpr[X64CpuState::RDX] = reason;
        T().cpu.gpr[X64CpuState::R8] = 0;
        X64RunResult r = Run(cb, max_steps);
        r.steps += total.steps;
        if (r.reason != X64StopReason::Returned) return r;
        total = r;
    }
    total.final_cpu = T().cpu;
    return total;
}

void X64HybridExecutor::RunLoop(uint64_t stop_rip, X64RunResult& result, uint64_t stop_rsp) {
    X64Thread& th = T();
    X64CpuState& cpu = th.cpu;
    Interp interp(*this);
    unsigned stretch = 0;         // concurrent: instructions and imports since the lock was last let go
    uint64_t native_skip = ~0ull; // translated code asked the interpreter to run this instruction first
    for (;;) {
        const uint64_t steps = StepsExecuted();
        if (step_end_ != 0 && steps >= step_end_) {
            result.reason = X64StopReason::StepLimit;
            break;
        }
        if (cpu.rip == stop_rip && (stop_rsp == ~0ull || cpu.gpr[X64CpuState::RSP] == stop_rsp)) {
            result.reason = X64StopReason::Returned;
            break;
        }
        if (stop_rsp != ~0ull && cpu.gpr[X64CpuState::RSP] > stop_rsp) { // longjmp / unwind past the native caller
            th.nested_abandoned = true;
            result.reason = X64StopReason::None;
            break;
        }
        if (concurrent_) {
            if (++stretch % 256 == 0) {
                ConcurrentTick(th);
                if (stretch >= 1024) {
                    stretch = 0;
                    GiveWay(th);
                }
            }
            if (StopRequested()) {
                result.reason = X64StopReason::HostStop;
                break;
            }
            if (th.index == 0) CheckUnwind(th);
        } else if (steps - last_refresh_step_ >= 4096) {
            if (WallSync()) SyncToWall(); // KUSER_SHARED_DATA readers see the wall too (rules 1 and 3)
            RefreshSharedData();
            MaybeReportPerf();
            MaybeReportWaits();
            PublishProgress(th, cpu.rip);
            if (StopRequested()) {
                result.reason = X64StopReason::HostStop;
                break;
            }
        }
        if (steps >= quantum_end_) QuantumYield(th); // a safe point: the CPU state is complete
        if (cpu.rip >= kTrampolineBase && cpu.rip < kTrampolineBase + kTrampolineRegionSize) {
            BumpStep(th);
            if (!DispatchImport(result)) break;
            continue;
        }
        if (native_ && cpu.rip != native_skip && !(cpu.rflags & x64flags::TF) && NativeEntryBit(cpu.rip)) {
            const int st = EnterNative(th);
            if (st >= 0) {
                stretch = 0;
                if (st == macky_x64::kX64Stop) {
                    result.reason = th.native_stop.reason;
                    result.error = th.native_stop.error;
                    result.exception_code = th.native_stop.exception_code;
                    result.exception_address = th.native_stop.exception_address;
                    result.exit_code = th.native_stop.exit_code;
                    result.import_dll = th.native_stop.import_dll;
                    result.import_function = th.native_stop.import_function;
                    result.import_caller_rip = th.native_stop.import_caller_rip;
                    result.import_return_address = th.native_stop.import_return_address;
                    break;
                }
                native_skip = st == macky_x64::kX64ExitInterp ? cpu.rip : ~0ull;
                continue;
            }
        }
        native_skip = ~0ull;
        ++interp_steps_;
        if (native_) NoteInterpStep(cpu.rip);
        const uint64_t at = cpu.rip;
        const uint64_t rsp_before = cpu.gpr[X64CpuState::RSP];
        const bool trap_flag = (cpu.rflags & x64flags::TF) != 0;
        try {
            if (!rip_history_.empty()) {
                rip_history_[rip_history_pos_] = at;
                rip_history_pos_ = (rip_history_pos_ + 1) % rip_history_.size();
            }
            interp.Step();
            if (interp.Trapped()) {
                // Same as a Fault with a code below, without the C++ throw (the CPU is untouched).
                const X64CpuException& t = interp.Trap();
                if (DeliverException(t)) {
                    BumpStep(th);
                    continue;
                }
                result.reason = interp.TrapReason();
                result.error = interp.TrapMessage() ? interp.TrapMessage() : DescribeUndecodable(at);
                result.exception_code = t.code;
                result.exception_address = t.address;
                break;
            }
            th.prev_rip = at;
            BumpStep(th);
        } catch (const Fault& f) {
            if (f.exception.code != 0 && !f.keep_cpu) {
                // A fault leaves no architectural effect: back to the instruction (a PUSH may have moved RSP).
                cpu.rip = at;
                cpu.gpr[X64CpuState::RSP] = rsp_before;
                if (DeliverException(f.exception)) {
                    BumpStep(th);
                    continue;
                }
            }
            result.reason = f.reason;
            result.error = f.message.empty() ? DescribeUndecodable(at) : f.message;
            result.exception_code = f.exception.code;
            result.exception_address = f.exception.address;
            break;
        }
        // TF was set when the instruction began: single-step trap after it (EXCEPTION_SINGLE_STEP at the
        // next instruction; Windows hands the handlers a CONTEXT with TF clear). Ignored, as before, when
        // exceptions cannot be delivered.
        if (trap_flag) {
            X64CpuException e;
            e.code = kX64StatusSingleStep;
            e.address = e.context_rip = cpu.rip;
            cpu.rflags &= ~x64flags::TF;
            if (!DeliverException(e)) cpu.rflags |= x64flags::TF;
        }
    }
    result.rip = cpu.rip;
}

// The step hook of translated code (x64_native.cpp): one instruction in the interpreter, as RunLoop runs it.
// 0: it went on to next_rip; kX64Exit: control went elsewhere (a branch, a delivered exception);
// kX64Stop: the run stops (X64Thread::native_stop).
int X64HybridExecutor::NativeStep(uint64_t next_rip, uint64_t epoch) {
    X64Thread& th = T();
    X64CpuState& cpu = th.cpu;
    macky_x64::X64State& s = NativeState(th);
    NativeFlush(s);
    NoteNativeStep(s.rip);
    const uint64_t at = cpu.rip; // NativeHooks::Locked put the registers there
    const uint64_t rsp_before = cpu.gpr[X64CpuState::RSP];
    int code = 0;
    auto stop = [&](X64StopReason reason, const std::string& error, uint32_t exc, uint64_t addr) {
        th.native_stop = X64RunResult{};
        th.native_stop.reason = reason;
        th.native_stop.error = error;
        th.native_stop.exception_code = exc;
        th.native_stop.exception_address = addr;
        code = macky_x64::kX64Stop;
    };
    Interp interp(*this);
    try {
        interp.Step();
        if (interp.Trapped()) {
            const X64CpuException& t = interp.Trap();
            if (DeliverException(t)) {
                BumpStep(th);
                code = macky_x64::kX64Exit;
            } else {
                stop(interp.TrapReason(), interp.TrapMessage() ? interp.TrapMessage() : DescribeUndecodable(at), t.code, t.address);
            }
        } else {
            th.prev_rip = at;
            BumpStep(th); // the translated code does not count stepped instructions (RunLoop's accounting)
            code = (cpu.rip == next_rip && !(cpu.rflags & x64flags::TF)) ? 0 : macky_x64::kX64Exit;
            // The stepped instruction (rep stos, a syscall...) rewrote or unprotected code a native frame is running:
            // continue in the executor, whose entry check sees the new bytes.
            if (code == 0 && NativeFramesStale(epoch)) {
                NoteStaleNativeExit();
                code = macky_x64::kX64Exit;
            }
        }
    } catch (const Fault& f) {
        if (f.exception.code != 0 && !f.keep_cpu) {
            cpu.rip = at;
            cpu.gpr[X64CpuState::RSP] = rsp_before;
            if (DeliverException(f.exception)) {
                BumpStep(th);
                code = macky_x64::kX64Exit;
            } else stop(f.reason, f.message.empty() ? DescribeUndecodable(at) : f.message, f.exception.code, f.exception.address);
        } else {
            stop(f.reason, f.message.empty() ? DescribeUndecodable(at) : f.message, f.exception.code, f.exception.address);
        }
    }
    NativeResume(th);
    return code;
}

std::string X64HybridExecutor::DescribeUndecodable(uint64_t rip) const {
    uint8_t b[12]{};
    size_t n = 0;
    while (n < sizeof(b) && mem_.Read(rip + n, &b[n], 1)) ++n;
    char text[160];
    int len = std::snprintf(text, sizeof(text), "unsupported instruction at 0x%llx:", static_cast<unsigned long long>(rip));
    for (size_t i = 0; i < n && len < 150; ++i) len += std::snprintf(text + len, sizeof(text) - len, " %02x", b[i]);
    return text;
}

void X64HybridExecutor::ResumeGuest(const X64CpuState& state) {
    T().cpu = state;
    // The new RSP is above the innermost CallGuest's sentinel: that call (and maybe outer ones) is over.
    if (T().call_depth > 0 && state.gpr[X64CpuState::RSP] > T().guest_call_slot[T().call_depth - 1]) throw GuestResume{state.gpr[X64CpuState::RSP]};
    T().context_replaced = true;
}

void X64HybridExecutor::StopRun(X64StopReason reason, const std::string& why, uint32_t exception_code, uint64_t exception_address) {
    T().pending_stop = true;
    T().pending_reason = reason;
    T().pending_error = why;
    T().pending_code = exception_code;
    T().pending_address = exception_address;
}

uint64_t X64HybridExecutor::GuestCallerRsp(int depth) const {
    return depth >= 0 && depth < T().call_depth ? T().guest_call_rsp[depth] : 0;
}

void X64HybridExecutor::SetQuietImport(const std::string& dll, const std::string& function) {
    const std::string key = ImportKey(dll, function);
    quiet_imports_.insert(key);
    auto it = trampoline_by_key_.find(key);
    if (it != trampoline_by_key_.end()) trampolines_[static_cast<size_t>((it->second - kTrampolineBase) / kTrampolineStride)].quiet = true;
}

void X64HybridExecutor::SetQuietSyscall(const std::string& nt_name) {
    const int n = SyscallNumber(nt_name);
    if (n < 0) return;
    if (quiet_syscalls_.size() <= static_cast<size_t>(n)) quiet_syscalls_.resize(static_cast<size_t>(n) + 1, false);
    quiet_syscalls_[static_cast<size_t>(n)] = true;
}

void X64HybridExecutor::UpdateGuardPages(uint64_t first, uint64_t last, uint32_t protect) {
    for (uint64_t p = first & ~(kPageSize - 1); p < last; p += kPageSize) {
        if (protect & kPageGuard) {
            if (guard_pages_.insert(p).second) DropWindows(p, p + kPageSize);
            continue;
        }
        if (guard_pages_.erase(p) == 0) continue;
        // The guard dropped by an access: the page keeps the rest of its protection.
        auto it = vregions_.upper_bound(p);
        if (it == vregions_.begin()) continue;
        --it;
        if (p < it->first + it->second.size) it->second.page_protect[static_cast<size_t>((p - it->first) / kPageSize)] &= ~kPageGuard;
    }
}

std::vector<uint64_t> X64HybridExecutor::RipHistory() const {
    std::vector<uint64_t> out;
    for (size_t i = 0; i < rip_history_.size(); ++i) {
        const uint64_t v = rip_history_[(rip_history_pos_ + i) % rip_history_.size()];
        if (v != 0) out.push_back(v);
    }
    return out;
}

uint64_t X64HybridExecutor::CallGuest(uint64_t fn_addr, std::initializer_list<uint64_t> args) {
    using R = X64CpuState;
    if (T().guest_call_failed) return 0;
    auto fail = [&](X64StopReason reason, const std::string& msg) {
        T().guest_call_failed = true;
        T().guest_call_result = X64RunResult{};
        T().guest_call_result.reason = reason;
        T().guest_call_result.error = msg;
        T().guest_call_result.rip = T().cpu.rip;
        return uint64_t{0};
    };
    if (T().call_depth >= kMaxGuestCallDepth) return fail(X64StopReason::ShimFailed, "CallGuest: nesting too deep");
    FlushLoader(); // exports published by a shim (AddLoaderExport) before this call are visible to the callee's name-hash walks
    const uint64_t saved_rsp = T().cpu.gpr[R::RSP];
    const uint64_t saved_rip = T().cpu.rip;
    const uint64_t sentinel = kGuestCallSentinelBase + kTrampolineStride * static_cast<uint64_t>(T().call_depth);
    const size_t stack_args = args.size() > 4 ? args.size() - 4 : 0;
    // Below the import's own return address; aligned so that RSP % 16 == 0 at the CALL.
    uint64_t rsp = (saved_rsp - 0x10) & ~0xFull;
    rsp -= (32 + 8 * stack_args + 15) & ~0xFull; // shadow space + stack arguments
    size_t i = 0;
    for (uint64_t a : args) {
        switch (i) {
            case 0: T().cpu.gpr[R::RCX] = a; break;
            case 1: T().cpu.gpr[R::RDX] = a; break;
            case 2: T().cpu.gpr[R::R8] = a; break;
            case 3: T().cpu.gpr[R::R9] = a; break;
            default:
                if (!WriteU64(rsp + 32 + 8 * (i - 4), a)) return fail(X64StopReason::MemoryFault, "CallGuest: stack unmapped");
                break;
        }
        ++i;
    }
    rsp -= 8;
    if (!WriteU64(rsp, sentinel)) return fail(X64StopReason::MemoryFault, "CallGuest: stack unmapped");
    T().cpu.gpr[R::RSP] = rsp;
    T().cpu.rip = fn_addr;
    T().guest_call_rsp[T().call_depth] = saved_rsp;
    T().guest_call_slot[T().call_depth] = rsp;
    ++T().call_depth;
    X64RunResult r;
    for (;;) {
        try {
            RunLoop(sentinel, r);
            break;
        } catch (const GuestResume& g) {
            // ResumeGuest (an unwind or NtContinue) to a frame older than this call: it is over too.
            if (g.rsp > rsp) {
                --T().call_depth;
                throw;
            }
            // Otherwise it resumes inside this call: keep running toward the same sentinel.
        }
    }
    --T().call_depth;
    if (r.reason != X64StopReason::Returned) {
        // Keep the CPU at the stop point so Run reports where the callee actually stopped.
        T().guest_call_failed = true;
        T().guest_call_result = r;
        return 0;
    }
    const uint64_t rax = T().cpu.gpr[R::RAX];
    T().cpu.gpr[R::RSP] = saved_rsp;
    T().cpu.rip = saved_rip;
    return rax;
}

// ---------------------------------------------------------------------------------------------
// Guest threads (docs/hilos-invitados-estudio.md, steps 1-3): one host pthread per guest thread and, in
// MACKY_THREADS=serial, one execution token. Every scheduling decision is taken by the token holder, so the
// shims' state (handles, objects, guest memory) is only ever touched by one host thread at a time, and the
// handoff through sched_mu_ is the full barrier between two of them.

namespace {
thread_local X64Thread* t_cur = nullptr; // the guest thread this host thread runs (null: callers of Run)
} // namespace

X64ThreadMode X64ThreadModeFromEnv() {
    const char* v = std::getenv("MACKY_THREADS");
    if (!v || !*v || std::strcmp(v, "serial") == 0) return X64ThreadMode::Serial;
    if (std::strcmp(v, "concurrent") == 0) return X64ThreadMode::Concurrent;
    static std::once_flag said;
    std::call_once(said, [v] { std::fprintf(stderr, "[x64 threads] MACKY_THREADS=%s is neither serial nor concurrent; running serial\n", v); });
    return X64ThreadMode::Serial;
}

X64HybridExecutor::X64HybridExecutor() {
    if (const char* e = std::getenv("MACKY_X64_TOKEN_TRACE")) token_trace_ns_ = std::max<uint64_t>(std::strtoull(e, nullptr, 10), 1) * 1000;
    auto m = std::make_unique<X64Thread>();
    m->owner = this;
    m->id = kGuestThreadId;
    m->state = X64Thread::State::Runnable;
    threads_.push_back(std::move(m));
    running_ = main_ = threads_[0].get();
    last_tid_cache_ = kGuestThreadId;
    last_tid_.store(kGuestThreadId, std::memory_order_relaxed);
    SetThreadMode(X64ThreadModeFromEnv());
}

X64HybridExecutor::~X64HybridExecutor() {
    StopThreads();
    slow_quit_ = true;
    if (slow_watch_.joinable()) slow_watch_.join();
}

X64Thread& X64HybridExecutor::T() const {
    X64Thread* t = t_cur;
    return t && t->owner == this ? *t : *main_;
}

X64Thread* X64HybridExecutor::CurrentHostThread() { return t_cur; }
X64CpuState& X64HybridExecutor::Cpu() { return T().cpu; }
const X64CpuState& X64HybridExecutor::Cpu() const { return T().cpu; }
X64Thread& X64HybridExecutor::CurrentThread() { return T(); }
const X64Thread& X64HybridExecutor::CurrentThread() const { return T(); }
uint32_t X64HybridExecutor::CurrentThreadId() const { return T().id; }
uint64_t X64HybridExecutor::Teb() const { return T().teb; }
uint32_t X64HybridExecutor::ThreadIdOf(const X64Thread& t) { return t.id; }
bool X64HybridExecutor::GuestCallFailed() const { return T().guest_call_failed; }
int X64HybridExecutor::GuestCallDepth() const { return T().call_depth; }
void X64HybridExecutor::StopSyscall(const std::string& why) { T().syscall_stop = why; }

bool X64HybridExecutor::ConsumeContextReplaced() {
    X64Thread& t = T();
    const bool r = t.context_replaced;
    t.context_replaced = false;
    return r;
}

X64Thread* X64HybridExecutor::FindThread(uint32_t id) const {
    for (const auto& t : threads_)
        if (t->id == id) return t.get();
    return nullptr;
}

std::vector<X64Thread*> X64HybridExecutor::Threads() const {
    std::vector<X64Thread*> out;
    for (const auto& t : threads_) out.push_back(t.get());
    return out;
}

constexpr uint64_t kHostCallSliceUs = 100000;
constexpr useconds_t kHostWakeSliceUs = 500; // AddHostWakeSource: a tenth of the shortest audio period in use
long PageIns() {
    struct rusage u {};
    ::getrusage(RUSAGE_SELF, &u);
    return u.ru_majflt;
}

void X64HybridExecutor::MarkTokenPoint() {
    token_point_ns_ = HostNs();
    token_point_steps_ = StepsExecuted();
    token_point_cpu_ = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    token_point_pageins_ = PageIns();
}

void X64HybridExecutor::TokenPoint(X64Thread& t) {
    const uint64_t now = HostNs();
    if (token_point_ns_ && now - token_point_ns_ >= token_trace_ns_)
        std::fprintf(stderr, "[token] %llu..%llu held %.1f ms by 0x%x (start 0x%llx, CPU %.1f ms, %ld page-ins), %llu steps; longest import %s!%s %.1f ms, returns to 0x%llx\n",
                     static_cast<unsigned long long>(token_point_ns_ / 1000), static_cast<unsigned long long>(now / 1000),
                     static_cast<double>(now - token_point_ns_) / 1e6, t.id, static_cast<unsigned long long>(t.start),
                     static_cast<double>(static_cast<int64_t>(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - token_point_cpu_)) / 1e6,
                     PageIns() - token_point_pageins_, static_cast<unsigned long long>(StepsExecuted() - token_point_steps_), token_import_ < trampolines_.size() ? trampolines_[token_import_].dll.c_str() : "-",
                     token_import_ < trampolines_.size() ? trampolines_[token_import_].function.c_str() : "-", static_cast<double>(token_import_ns_) / 1e6,
                     static_cast<unsigned long long>(token_import_ret_));
    token_import_ = ~size_t{0};
    token_import_ns_ = 0;
}


bool X64HybridExecutor::Scheduling(const X64Thread& t) const { return threads_.size() > 1 && (t.index != 0 || in_run_); }

void X64HybridExecutor::UpdateQuantum() {
    size_t live = 0;
    for (const auto& t : threads_)
        if (t->state != X64Thread::State::Finished && t->state != X64Thread::State::Halted) ++live;
    quantum_end_ = live > 1 && !concurrent_ ? StepsExecuted() + kThreadQuantum : ~0ull;
    live_threads_.store(static_cast<uint32_t>(live), std::memory_order_relaxed);
}

X64Thread* X64HybridExecutor::CreateGuestThread(uint64_t start, uint64_t param, const ThreadOptions& options) {
    const size_t index = threads_.size();
    if (index >= kMaxThreads) return nullptr;
    const uint64_t teb = kTebVa - kTebStride * index;
    if (!mem_.Map(teb, kTebStride, "teb")) return nullptr;
    uint64_t size = options.stack_size ? std::max<uint64_t>(options.stack_size, 0x10000) : default_stack_reserve_;
    size = (size + 0xFFFF) & ~0xFFFFull;
    // The whole reserve committed, with a guard page at the bottom: an overflow faults instead of running into
    // the next allocation (Windows commits on demand below its guard page; nothing here reads the difference).
    const uint64_t base = VirtualAlloc(0, size, kMemReserve | kMemCommit, 0x04 /*PAGE_READWRITE*/);
    if (base == 0) {
        if (concurrent_) StopNative();
        UnmapSegment(teb);
        return nullptr;
    }
    uint32_t old = 0;
    VirtualProtect(base, kPageSize, 0x04 | kPageGuard, &old);
    auto owned = std::make_unique<X64Thread>();
    X64Thread& t = *owned;
    t.owner = this;
    t.index = index;
    t.id = kGuestThreadId + 4 * static_cast<uint32_t>(index);
    t.start = start;
    t.param = param;
    t.skip_attach = options.skip_attach;
    t.stack_alloc = base;
    if (!InitThreadTeb(t, teb, base + kPageSize, base + size) || !WriteU64(teb + 0x1478, base)) { // DeallocationStack
        VirtualFree(base, 0, kMemRelease);
        if (concurrent_) StopNative();
        UnmapSegment(teb);
        return nullptr;
    }
    if (!tls_template_.empty()) {
        t.tls_block = HeapAlloc(tls_template_.size(), true);
        if (t.tls_block) {
            WriteMem(t.tls_block, tls_template_.data(), tls_template_.size());
            WriteU64(teb + 0x1000, t.tls_block);
        }
    }
    for (const GuestDllTls& tls : guest_dll_tls_)
        if (!AddThreadTlsBlock(teb, tls)) return nullptr;
    // RtlUserThreadStart(start, param) calls start(param) with RSP % 16 == 8 and returns into RtlExitUserThread.
    uint64_t rsp = ((base + size - 0x100) & ~0xFull) - 8;
    WriteU64(rsp, kThreadExitSentinel);
    t.cpu.gpr[X64CpuState::RSP] = rsp;
    t.cpu.gpr[X64CpuState::RCX] = param;
    t.cpu.rip = start;
    t.suspend_count = options.suspended ? 1 : 0;
    t.state = X64Thread::State::Created;
    threads_.push_back(std::move(owned));
    X64Thread* raw = &t;
    raw->host = std::thread([this, raw] { ThreadHost(raw); });
    UpdateQuantum();
    if (std::getenv("MACKY_TRACE_THREADS"))
        std::fprintf(stderr, "[x64 threads] create 0x%x start 0x%llx param 0x%llx teb 0x%llx stack 0x%llx-0x%llx%s\n", t.id,
                     static_cast<unsigned long long>(start), static_cast<unsigned long long>(param),
                     static_cast<unsigned long long>(teb), static_cast<unsigned long long>(base),
                     static_cast<unsigned long long>(base + size), options.suspended ? " suspended" : "");
    return raw;
}

void X64HybridExecutor::StopThreads() {
    if (threads_.size() <= 1) return;
    if (concurrent_) { // the caller has the lock; one at a time, as below
        StopNative();
        shutdown_ = true;
        for (auto& t : threads_) {
            if (!t->host.joinable()) continue;
            kill_turn_ = t.get();
            Unpark(*t);
            UnlockExec();
            t->host.join();
            LockExec();
        }
        kill_turn_ = nullptr;
        shutdown_ = false;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sched_mu_);
        shutdown_ = true;
    }
    // One at a time, each with the token: unwinding runs the shims' destructors and the native entry's rethrow, over state
    // that only the token holder may touch.
    for (auto& t : threads_) {
        if (!t->host.joinable()) continue;
        {
            std::lock_guard<std::mutex> lock(sched_mu_);
            running_ = t.get();
        }
        t->cv.notify_all();
        t->host.join();
    }
    std::lock_guard<std::mutex> lock(sched_mu_);
    shutdown_ = false;
    running_ = threads_[0].get();
}

void X64HybridExecutor::WaitForToken(X64Thread& t) {
    {
        std::unique_lock<std::mutex> lock(sched_mu_);
        t.cv.wait(lock, [&] { return running_ == &t; });
        if (shutdown_ && t.index != 0) throw ThreadUnwind{ThreadUnwind::Kill, 0};
    }
    if (token_trace_ns_) {
        MarkTokenPoint();
    }
    t.steps_in = StepsExecuted();
    if (t.runnable_since_ns) t.token_wait_ns += HostNs() - t.runnable_since_ns;
    t.runnable_since_ns = 0;
    UpdateQuantum();
    PublishProgress(t, t.cpu.rip);
    if (t.index == 0 && run_stop_pending_ && in_run_) throw ThreadUnwind{ThreadUnwind::Abort, 0};
}

void X64HybridExecutor::SwitchTo(X64Thread& cur, X64Thread& next) {
    if (&next == &cur) return;
    const uint64_t now = StepsExecuted();
    cur.steps += now - cur.steps_in;
    cur.runnable_since_ns = cur.state == X64Thread::State::Runnable ? HostNs() : 0; // a blocked one: set when its wait ends
    {
        std::lock_guard<std::mutex> lock(sched_mu_);
        running_ = &next;
    }
    next.cv.notify_one();
    WaitForToken(cur);
}

bool X64HybridExecutor::Eligible(X64Thread& t, uint64_t now) {
    if (t.suspend_count > 0) return false;
    switch (t.state) {
        case X64Thread::State::Created:
        case X64Thread::State::Runnable: return true;
        case X64Thread::State::Blocked:
            if (t.wait_ready && t.wait_ready()) {
                t.wait_result = WaitResult::Ready;
            } else if (!t.wait_infinite && (now ? now : VirtualNow()) >= t.wait_deadline) {
                t.wait_result = WaitResult::Timeout;
            } else {
                return false;
            }
            t.state = X64Thread::State::Runnable;
            t.runnable_since_ns = HostNs();
            t.woken_steps = StepsExecuted();
            return true;
        default: return false;
    }
}

bool X64HybridExecutor::HostWakeable(const X64Thread& t) const {
    if (t.host_call) return true;
    for (const auto& f : host_wake_)
        if (f(t.id)) return true;
    return false;
}

uint64_t X64HybridExecutor::CurrentThreadSteps() const {
    const X64Thread& t = T();
    return concurrent_ ? t.steps : t.steps + (StepsExecuted() - t.steps_in);
}

void X64HybridExecutor::BoostCurrentThread() { T().boost_end = CurrentThreadSteps() + kIoBoostSteps; }

uint64_t X64HybridExecutor::CurrentThreadTokenWaitNs() const { return T().token_wait_ns; }

X64Thread* X64HybridExecutor::PickNext(X64Thread& cur, bool cur_runnable) {
    if (!token_trace_ns_) return PickNextThread(cur, cur_runnable);
    TokenPoint(cur);
    X64Thread* next = PickNextThread(cur, cur_runnable);
    MarkTokenPoint();
    return next;
}

X64Thread* X64HybridExecutor::PickNextThread(X64Thread& cur, bool cur_runnable) {
    // kWallSync rule (1) at every switch: a sleeper wakes on real time even while another thread keeps the
    // virtual CPU busy below 100 steps/us; rule (3) holds back what a faster host ran ahead.
    if (WallSync()) SyncToWall();
    const size_t n = threads_.size();
    static const bool honor_priority = [] { const char* e = std::getenv("MACKY_X64_PRIORITY"); return !e || std::strcmp(e, "0") != 0; }();
    if (honor_priority && critical_quanta_ < kMaxCriticalQuanta) {
        for (size_t k = 1; k <= n; ++k) { // time-critical threads first, round robin among them
            X64Thread& t = *threads_[(cur.index + k) % n];
            if (t.priority < kPriorityTimeCritical) continue;
            if (&t == &cur ? cur_runnable : Eligible(t)) {
                if (critical_quanta_++ == 0) interrupted_ = cur.index;
                return &t;
            }
        }
    }
    size_t from = critical_quanta_ ? interrupted_ : cur.index;
    critical_quanta_ = 0;
    if (boost_turn_) {
        boost_turn_ = false;
        from = boost_interrupted_;
    } else if (honor_priority) {
        for (size_t k = 1; k <= n; ++k) {
            X64Thread& t = *threads_[(from + k) % n];
            if (t.boost_end <= (&t == &cur ? CurrentThreadSteps() : t.steps)) continue;
            if (&t == &cur ? cur_runnable : Eligible(t)) {
                boost_turn_ = true;
                boost_interrupted_ = from;
                return &t;
            }
        }
    }
    for (size_t k = 1; k <= n; ++k) {
        X64Thread& t = *threads_[(from + k) % n];
        if (&t == &cur && cur_runnable) return &cur;
        if (Eligible(t)) return &t;
    }
    // Nobody can run now: the clock jumps to the nearest deadline of a timed wait (all threads sleep).
    X64Thread* best = nullptr;
    for (size_t k = 1; k <= n; ++k) {
        X64Thread& t = *threads_[(cur.index + k) % n];
        if (t.state == X64Thread::State::Blocked && t.suspend_count == 0 && !t.wait_infinite &&
            (!best || t.wait_deadline < best->wait_deadline))
            best = &t;
    }
    // A thread waiting for a host event (AddHostWakeSource): real time decides, not a jump of the clock. An infinite wait
    // sleeps until the event; a timed one, at most its own duration, then the clock jumps as below.
    // With no timed wait left and a host call pending, that call ends the wait in every clock mode.
    if ((!host_wake_.empty() || host_calls_) && (!WallSync() || (!best && host_calls_))) {
        bool host = false;
        if (best) host = HostWakeable(*best);
        else
            for (const auto& t : threads_) host |= t->state == X64Thread::State::Blocked && t->suspend_count == 0 && HostWakeable(*t);
        if (host) {
            const uint64_t now = VirtualNow();
            const uint64_t span = best ? (best->wait_deadline > now ? best->wait_deadline - now : 0) * 1000 : ~0ull;
            const uint64_t from = HostNs();
            while (!StopRequested() && HostNs() - from < span) {
                usleep(kHostWakeSliceUs);
                for (size_t k = 1; k <= n; ++k) {
                    X64Thread& t = *threads_[(cur.index + k) % n];
                    if (Eligible(t)) return &t;
                }
            }
        }
    }
    if (!best) return nullptr;
    if (WallSync()) {
        // Rule (2): the jump waits on the host until the wall reaches the deadline, in short sleeps; between
        // them any wait may have been satisfied (host input), and that thread runs first.
        for (;;) {
            if (IdleUntil(best->wait_deadline) >= best->wait_deadline) break;
            for (size_t k = 1; k <= n; ++k) {
                X64Thread& t = *threads_[(cur.index + k) % n];
                if (Eligible(t)) return &t;
            }
        }
    } else {
        const uint64_t now = VirtualNow();
        if (best->wait_deadline > now) AdvanceVirtualClock(best->wait_deadline - now);
    }
    Eligible(*best);
    return best;
}

void X64HybridExecutor::QuantumYield(X64Thread& cur) {
    if (Scheduling(cur)) {
        X64Thread* next = PickNext(cur, true);
        if (next != &cur) SwitchTo(cur, *next);
    }
    UpdateQuantum();
}

X64HybridExecutor::WaitResult X64HybridExecutor::BlockCurrentThread(const std::function<bool()>& ready, bool infinite,
                                                                   uint64_t micros, const std::string& what, uint64_t key) {
    X64Thread& t = T();
    if (ready()) return WaitResult::Ready;
    if (!infinite && micros == 0) return WaitResult::Timeout;
    // kWallSync: a busy lead (rule 3) is not part of the wait: drop it before fixing the deadline, or the
    // waiter would sit the lead out on top of what it asked.
    if (WallSync()) HoldLeadToWall(WallVirtualMicros());
    if (concurrent_) return BlockConcurrent(t, ready, infinite, micros, what, key);
    if (!Scheduling(t)) { // the only thread: nobody else can satisfy it (as before threads ran)
        if (!WallSync() && HostWakeable(t)) {
            const uint64_t from = HostNs();
            while (!StopRequested() && (infinite || HostNs() - from < micros * 1000)) {
                usleep(kHostWakeSliceUs);
                if (ready()) return WaitResult::Ready;
            }
        }
        if (infinite) return WaitResult::Deadlock;
        if (!WallSync()) {
            AdvanceVirtualClock(micros);
            return WaitResult::Timeout;
        }
        // Rule (2) on the only thread: the wait takes its real time, re-checking the object between host
        // sleeps (a host thread may signal it); a wait the host already covered (rule 1) ends at once.
        const uint64_t deadline = micros >= UINT64_MAX - VirtualNow() ? UINT64_MAX : VirtualNow() + micros;
        SyncToWall();
        while (IdleUntil(deadline) < deadline)
            if (ready()) return WaitResult::Ready;
        return WaitResult::Timeout;
    }
    t.state = X64Thread::State::Blocked;
    t.wait_ready = ready;
    t.wait_infinite = infinite;
    t.wait_deadline = VirtualNow() + micros;
    t.wait_what = what;
    // A wait: the time the host spent beyond the virtual clock passes now. The deadline was fixed first, so
    // a wait that real time already covered times out at the next pick, as a late wait on Windows does.
    if (WallSync()) SyncToWall();
    for (;;) {
        X64Thread* next = PickNext(t, false);
        if (next) {
            SwitchTo(t, *next); // returns with the token once Eligible made this thread runnable again
            break;
        }
        if (t.index == 0) { // every other thread waits forever too: the caller reports it as before
            t.state = X64Thread::State::Runnable;
            t.wait_ready = nullptr;
            return WaitResult::Deadlock;
        }
        // A secondary thread found the deadlock: the main thread's Run reports it.
        X64RunResult r;
        r.reason = X64StopReason::Deadlock;
        r.error = "every guest thread waits forever:";
        for (const auto& w : threads_) {
            if (w->state != X64Thread::State::Blocked) continue;
            char head[32];
            std::snprintf(head, sizeof(head), " [thread 0x%x] ", w->id);
            r.error += head + w->wait_what;
        }
        r.rip = t.cpu.rip;
        r.final_cpu = t.cpu;
        r.thread_id = t.id;
        run_stop_ = r;
        run_stop_pending_ = true;
        SwitchTo(t, *threads_[0]);
    }
    t.wait_ready = nullptr;
    return t.wait_result;
}

bool X64HybridExecutor::RunOnHost(std::function<void()> work, const std::string& what) {
    const auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([work = std::move(work), done] {
        work();
        done->store(true, std::memory_order_release);
    }).detach();
    return WaitOnHost([done] { return done->load(std::memory_order_acquire); }, what);
}

bool X64HybridExecutor::WaitOnHost(const std::function<bool()>& ready, const std::string& what) {
    X64Thread& t = T();
    struct Mark { // also on the unwind of a killed thread (with the token)
        X64Thread& t;
        int& calls;
        Mark(X64Thread& th, int& n) : t(th), calls(n) { t.host_call = true; ++calls; }
        ~Mark() { t.host_call = false; --calls; }
    } mark(t, host_calls_);
    // In slices of the guest's clock: the host ends the wait, so it must never count as a deadlock of the guest.
    bool ok = ready();
    while (!ok && !StopRequested()) ok = BlockCurrentThread(ready, false, kHostCallSliceUs, what) == WaitResult::Ready;
    if (ok) BoostCurrentThread();
    return ok;
}

void X64HybridExecutor::RunMaybeSlow(const std::function<void()>& work, const std::string& what) {
    X64Thread& t = T();
    if (concurrent_) { // slow or not, the others need not wait for it
        WakeReady(t);
        UnlockExec();
        work();
        Reacquire(t);
        return;
    }
    if (!Scheduling(t)) return work();
    if (!slow_watch_.joinable()) slow_watch_ = std::thread([this] { WatchSlowWork(); });
    t.slow_done.store(false, std::memory_order_relaxed);
    t.slow_what = what;
    slow_since_.store(HostNs(), std::memory_order_relaxed);
    slow_.store(&t, std::memory_order_release);
    work();
    X64Thread* mine = &t;
    if (slow_.compare_exchange_strong(mine, nullptr, std::memory_order_acq_rel)) return; // the token never left
    t.slow_done.store(true, std::memory_order_release);
    struct Back { // with the token, also when the thread is being killed
        X64Thread& t;
        int& calls;
        ~Back() {
            t.host_call = false;
            t.state = X64Thread::State::Runnable;
            t.wait_ready = nullptr;
            --calls;
        }
    } back{t, host_calls_};
    WaitForToken(t);
}

// Takes the token from a thread whose RunMaybeSlow work goes on too long, on that thread's behalf: blocks it until its work
// ends and gives the token to the next one, as the thread would have done itself.
void X64HybridExecutor::WatchSlowWork() {
    while (!slow_quit_) {
        usleep(1000);
        X64Thread* s = slow_.load(std::memory_order_acquire);
        if (!s || HostNs() - slow_since_.load(std::memory_order_relaxed) < kSlowWorkNs) continue;
        if (!slow_.compare_exchange_strong(s, nullptr, std::memory_order_acq_rel)) continue;
        {
            std::lock_guard<std::mutex> lock(sched_mu_);
            running_ = nullptr; // `s` may end meanwhile: it waits for its turn
        }
        t_cur = s;
        s->host_call = true;
        ++host_calls_;
        s->wait_ready = [s] { return s->slow_done.load(std::memory_order_acquire); };
        s->wait_infinite = true;
        s->wait_what = s->slow_what;
        s->state = X64Thread::State::Blocked;
        X64Thread* next = PickNext(*s, false);
        if (!next) next = s; // the run is stopping
        s->steps += StepsExecuted() - s->steps_in;
        s->steps_in = StepsExecuted();
        t_cur = nullptr;
        {
            std::lock_guard<std::mutex> lock(sched_mu_);
            running_ = next;
        }
        next->cv.notify_one();
    }
}

bool X64HybridExecutor::YieldCurrentThread() {
    X64Thread& t = T();
    if (concurrent_) {
        UnlockExec();
        sched_yield();
        Reacquire(t);
        return true;
    }
    if (!Scheduling(t)) return false;
    // SwitchToThread only gives way to a thread ready on this processor, and the thread the caller has just woken starts
    // microseconds later on another one: work that ends in a yield goes on first. With a single token that thread got a whole
    // turn here instead, and libHttpClient's queue workers (yield, then look at `running`) found the queue closed under them.
    // A caller that spins (yield after yield) gives way at once.
    const uint64_t own = CurrentThreadSteps();
    const bool spinning = own - t.last_yield < kSpinYieldSteps;
    t.last_yield = own;
    if (!spinning) {
        const uint64_t now = StepsExecuted();
        bool woken = false, critical = false;
        for (auto& w : threads_) {
            if (w.get() == &t || !Eligible(*w)) continue;
            woken |= w->woken_steps && now - w->woken_steps < kWakeLatencySteps;
            critical |= w->priority >= kPriorityTimeCritical;
        }
        if (woken && !critical) return false;
    }
    X64Thread* next = PickNext(t, true);
    if (next == &t) return false;
    SwitchTo(t, *next);
    return true;
}

void X64HybridExecutor::ExitCurrentThread(uint32_t code) {
    X64Thread& t = T();
    if (t.index == 0) {
        RequestExit(code);
        return;
    }
    throw ThreadUnwind{ThreadUnwind::Exit, code};
}

void X64HybridExecutor::TerminateGuestThread(X64Thread& t, uint32_t code) {
    if (&t == &T()) {
        ExitCurrentThread(code);
        return;
    }
    if (t.state == X64Thread::State::Finished) return;
    if (t.index == 0) {
        RequestExit(code);
        return;
    }
    if (concurrent_) StopNative(&t); // it never gets the lock again
    t.exit_code = code;
    t.state = X64Thread::State::Finished;
    t.wait_ready = nullptr;
    t.wait_deadline = 0;
    t.wait_what.clear();
    if (std::getenv("MACKY_TRACE_THREADS")) {
        std::fprintf(stderr, "[x64 threads] terminated 0x%x code 0x%x at step %llu\n", t.id, t.exit_code,
                     static_cast<unsigned long long>(StepsExecuted()));
    }
    if (thread_exit_hook_) thread_exit_hook_(t);
}

uint32_t X64HybridExecutor::SuspendGuestThread(X64Thread& t) {
    const uint32_t previous = t.suspend_count++;
    if (concurrent_) StopNative(&t); // at a safe point: its context can be read
    if (&t == &T()) { // parks here until another thread resumes it
        BlockCurrentThread([&t] { return t.suspend_count == 0; }, true, 0, "suspended (NtSuspendThread on itself)");
    }
    return previous;
}

uint32_t X64HybridExecutor::ResumeGuestThread(X64Thread& t) {
    const uint32_t previous = t.suspend_count;
    if (t.suspend_count > 0) --t.suspend_count;
    if (concurrent_ && t.suspend_count == 0) Unpark(t);
    return previous;
}

void X64HybridExecutor::ReportThreadStop(X64Thread& t, const X64RunResult& r, bool fatal) {
    if (concurrent_) {
        if (!run_stop_pending_) { // the first stop is the one reported
            run_stop_ = r;
            run_stop_.thread_id = t.id;
            run_stop_.rip = t.cpu.rip;
            run_stop_.final_cpu = t.cpu;
            if (r.reason == X64StopReason::ExitRequested) run_stop_.exit_code = exit_code_;
            run_stop_pending_ = true;
        }
        if (fatal) t.state = X64Thread::State::Halted;
        t.held_run = run_serial_;
        StopNative(main_);
        Unpark(*main_);
        UnlockExec();
        Reacquire(t); // the next Run, or the end
        return;
    }
    run_stop_ = r;
    run_stop_.thread_id = t.id;
    run_stop_.rip = t.cpu.rip;
    run_stop_.final_cpu = t.cpu;
    if (r.reason == X64StopReason::ExitRequested) run_stop_.exit_code = exit_code_;
    run_stop_pending_ = true;
    if (fatal) t.state = X64Thread::State::Halted;
    SwitchTo(t, *threads_[0]); // the main thread's Run returns this stop; a halted thread never gets the token again
}

// Whoever holds the token holds up the whole guest, the audio mixer too, so no host thread that runs guest code may be left
// waiting for a core behind other programs (default priority: 48 ms held with 4 ms of CPU). Guest priorities decide who gets
// the token, not the host's.
void RaiseHostPriority() {
    thread_local bool raised = false;
    if (!raised) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    raised = true;
}

void X64HybridExecutor::ThreadHost(X64Thread* tp) {
    X64Thread& t = *tp;
    t_cur = &t;
    RaiseHostPriority();
    struct Release { // however it ends, with the lock
        X64HybridExecutor* ex;
        ~Release() { if (ex) ex->UnlockExec(); }
    } release{nullptr};
    if (concurrent_) {
        AcquireExec(t);
        release.ex = this;
    }
    try {
        if (concurrent_) {
            CheckUnwind(t);
            UpdateQuantum();
        } else WaitForToken(t);
        t.state = X64Thread::State::Runnable;
        if (std::getenv("MACKY_TRACE_THREADS"))
            std::fprintf(stderr, "[x64 threads] start 0x%x at step %llu\n", t.id, static_cast<unsigned long long>(StepsExecuted()));
        RunThreadBody(t);
    } catch (const ThreadUnwind& u) {
        if (u.kind == ThreadUnwind::Kill) return;
        t.exit_code = u.code; // ExitThread / RtlExitUserThread / NtTerminateThread on itself
    }
    try {
        FinishThread(t);
    } catch (const ThreadUnwind&) {
        return; // Kill while running DLL_THREAD_DETACH
    }
}

void X64HybridExecutor::RunThreadBody(X64Thread& t) {
    using R = X64CpuState;
    const uint64_t rsp0 = t.cpu.gpr[R::RSP];
    if (!t.skip_attach) {
        for (uint64_t cb : tls_callbacks_) { // DLL_THREAD_ATTACH, on this thread, before its start routine
            CallGuest(cb, {image_base_, 2, 0});
            if (t.guest_call_failed) {
                t.guest_call_failed = false;
                ReportThreadStop(t, t.guest_call_result, true);
                return;
            }
        }
    }
    t.cpu.gpr[R::RSP] = rsp0;
    t.cpu.gpr[R::RCX] = t.param;
    t.cpu.rip = t.start;
    for (;;) {
        X64RunResult r;
        try {
            RunLoop(kThreadExitSentinel, r);
        } catch (const GuestResume&) {
            t.call_depth = 0;
            continue;
        }
        if (r.reason == X64StopReason::Returned) {
            t.exit_code = static_cast<uint32_t>(t.cpu.gpr[R::RAX]);
            return;
        }
        // The step budget ends the run, not the thread: it goes on at the next Run.
        ReportThreadStop(t, r, r.reason != X64StopReason::StepLimit);
    }
}

void X64HybridExecutor::FinishThread(X64Thread& t) {
    t.call_depth = 0;
    t.guest_call_failed = t.pending_stop = t.context_replaced = false;
    t.syscall_stop.clear();
    if (!t.skip_attach && !tls_callbacks_.empty()) {
        // DLL_THREAD_DETACH on a fresh frame below the start routine's.
        t.cpu.gpr[X64CpuState::RSP] = ((t.stack_top - 0x100) & ~0xFull) - 8;
        for (uint64_t cb : tls_callbacks_) {
            CallGuest(cb, {image_base_, 3, 0});
            if (t.guest_call_failed) {
                t.guest_call_failed = false;
                ReportThreadStop(t, t.guest_call_result, true);
                return;
            }
        }
    }
    t.state = X64Thread::State::Finished;
    if (std::getenv("MACKY_TRACE_THREADS"))
        std::fprintf(stderr, "[x64 threads] exit 0x%x code 0x%x at step %llu (%llu steps)\n", t.id, t.exit_code,
                     static_cast<unsigned long long>(StepsExecuted()), static_cast<unsigned long long>(t.steps + StepsExecuted() - t.steps_in));
    if (thread_exit_hook_) thread_exit_hook_(t);
    if (concurrent_) {
        UpdateQuantum();
        WakeReady(t);
        if (OnlyWaitersLeft()) ReportDeadlock(t);
        return;
    }
    X64Thread* next = PickNext(t, false);
    if (!next) { // the others all wait forever: the main thread's Run reports it
        run_stop_ = X64RunResult{};
        run_stop_.reason = X64StopReason::Deadlock;
        run_stop_.error = "every guest thread waits forever:";
        for (const auto& w : threads_) {
            if (w->state != X64Thread::State::Blocked) continue;
            char head[32];
            std::snprintf(head, sizeof(head), " [thread 0x%x] ", w->id);
            run_stop_.error += head + w->wait_what;
        }
        run_stop_.thread_id = threads_[0]->id;
        run_stop_.rip = threads_[0]->cpu.rip;
        run_stop_.final_cpu = threads_[0]->cpu;
        run_stop_pending_ = true;
        next = threads_[0].get();
    }
    const uint64_t now = StepsExecuted();
    t.steps += now - t.steps_in;
    {
        std::lock_guard<std::mutex> lock(sched_mu_);
        running_ = next;
    }
    next->cv.notify_one();
}

// ---------------------------------------------------------------------------------------------
// Guest heap

uint64_t X64HybridExecutor::HeapAlloc(uint64_t size, bool zero) {
    if (size > kHeapMaxSize) return 0;
    const uint64_t cap = std::max<uint64_t>(16, (size + 15) & ~0xFull);
    auto fl = heap_free_.find(cap);
    if (fl != heap_free_.end() && !fl->second.empty()) {
        const uint64_t va = fl->second.back();
        fl->second.pop_back();
        if (zero) {
            if (uint8_t* p = mem_.Translate(va, cap)) std::memset(p, 0, cap);
        }
        heap_live_[va] = size;
        WriteU64(va - 16, size);
        return va;
    }
    const uint64_t need = cap + 16; // header: requested size, then padding
    if (heap_next_ + need > heap_mapped_end_) {
        const uint64_t chunk = std::max<uint64_t>(kHeapChunk, (need + kHeapChunk - 1) & ~(kHeapChunk - 1));
        if (heap_mapped_end_ + chunk > kHeapBase + kHeapMaxSize) return 0;
        if (!mem_.Map(heap_mapped_end_, chunk, "heap")) return 0;
        // A block never straddles two chunks (one segment = one Translate): skip the old tail.
        heap_next_ = heap_mapped_end_;
        heap_mapped_end_ += chunk;
    }
    const uint64_t va = heap_next_ + 16;
    heap_next_ += need;
    heap_live_[va] = size;
    heap_class_[va] = cap;
    WriteU64(va - 16, size);
    return va; // fresh chunk memory is already zero
}

bool X64HybridExecutor::HeapFree(uint64_t va) {
    auto it = heap_live_.find(va);
    if (it == heap_live_.end()) return false;
    heap_live_.erase(it);
    heap_free_[heap_class_[va]].push_back(va);
    return true;
}

uint64_t X64HybridExecutor::HeapReAlloc(uint64_t va, uint64_t size, bool zero) {
    if (va == 0) return HeapAlloc(size, zero);
    auto it = heap_live_.find(va);
    if (it == heap_live_.end()) return 0;
    const uint64_t old = it->second;
    const uint64_t cap = heap_class_[va];
    if (size <= cap) {
        if (zero && size > old) {
            if (uint8_t* p = mem_.Translate(va + old, size - old)) std::memset(p, 0, size - old);
        }
        it->second = size;
        WriteU64(va - 16, size);
        return va;
    }
    const uint64_t nv = HeapAlloc(size, zero);
    if (nv == 0) return 0;
    const uint8_t* src = mem_.Translate(va, old);
    uint8_t* dst = mem_.Translate(nv, old);
    if (src && dst && old) std::memmove(dst, src, old);
    HeapFree(va);
    return nv;
}

uint64_t X64HybridExecutor::HeapSize(uint64_t va) const {
    auto it = heap_live_.find(va);
    return it == heap_live_.end() ? ~0ull : it->second;
}

// ---------------------------------------------------------------------------------------------
// VirtualAlloc family

namespace {
constexpr uint32_t kPageNoAccess = 0x01, kPageReadOnly = 0x02, kPageReadWrite = 0x04, kPageExecuteRead = 0x20,
                   kPageExecuteReadWrite = 0x40, kPageExecuteWriteCopy = 0x80;

uint32_t SectionProtect(const Pe64Section& s) {
    if (s.IsExecutable()) return s.IsWritable() ? kPageExecuteReadWrite : kPageExecuteRead;
    if (s.IsWritable()) return kPageReadWrite;
    return s.IsReadable() ? kPageReadOnly : kPageNoAccess;
}
} // namespace

namespace {
// Zero host bytes. Large page-aligned stretches are swapped for fresh anonymous pages (mmap MAP_FIXED) instead of being written, so
// reserving or releasing a multi-GiB VirtualAlloc block does not make the host commit that much RAM.
void ZeroHostBytes(uint8_t* p, uint64_t n) {
    constexpr uint64_t kHostPage = 0x4000; // Apple Silicon
    if (n >= 0x100000) {
        const uint64_t a = (reinterpret_cast<uint64_t>(p) + kHostPage - 1) & ~(kHostPage - 1);
        const uint64_t b = (reinterpret_cast<uint64_t>(p) + n) & ~(kHostPage - 1);
        if (b > a && mmap(reinterpret_cast<void*>(a), b - a, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0) != MAP_FAILED) {
            std::memset(p, 0, a - reinterpret_cast<uint64_t>(p));
            std::memset(reinterpret_cast<void*>(b), 0, reinterpret_cast<uint64_t>(p) + n - b);
            return;
        }
    }
    std::memset(p, 0, n);
}
} // namespace

uint64_t X64HybridExecutor::VirtualAlloc(uint64_t addr, uint64_t size, uint32_t type, uint32_t protect) {
    if (size == 0) return 0;
    if (type & kMemReset) return addr;
    if (!varena_mapped_) {
        if (!mem_.Map(kVirtualBase, kVirtualSize, "virtual")) return 0;
        varena_mapped_ = true;
    }
    const uint64_t arena_end = kVirtualBase + kVirtualSize;
    // MEM_COMMIT with no address reserves implicitly, as on Windows.
    const bool reserve = (type & kMemReserve) || addr == 0;
    const bool commit = (type & kMemCommit) != 0;
    if (!reserve && !commit) return 0;
    auto zero_pages = [&](uint64_t va, uint64_t n) {
        if (uint8_t* p = mem_.Translate(va, n)) ZeroHostBytes(p, n);
    };
    if (reserve) {
        uint64_t base = 0, len = 0;
        if (addr != 0) {
            base = addr & ~(kAllocationGranularity - 1);
            len = ((addr + size + kPageSize - 1) & ~(kPageSize - 1)) - base;
            if (base + len < base) return 0;
            if (base < kVirtualBase || base + len > arena_end) {
                // Outside the arena: any free user-mode range, in a segment of its own.
                constexpr uint64_t kUserLimit = 0x00007FFF'FFFF0000ull;
                const bool in_heap = base < kHeapBase + kHeapMaxSize && kHeapBase < base + len;
                const bool in_arena = base < arena_end && kVirtualBase < base + len;
                if (base < kAllocationGranularity || base + len > kUserLimit || in_heap || in_arena) return 0;
                if (!mem_.Map(base, len, "virtual")) return 0; // overlaps a mapped range
            }
            auto next = vregions_.lower_bound(base);
            if (next != vregions_.end() && next->first < base + len) return 0;
            if (next != vregions_.begin()) {
                auto prev = std::prev(next);
                if (prev->first + prev->second.size > base) return 0;
            }
        } else {
            len = (size + kPageSize - 1) & ~(kPageSize - 1);
            if (len < size) return 0;
            const uint64_t span = (len + kAllocationGranularity - 1) & ~(kAllocationGranularity - 1);
            // First fit (bottom-up, or top-down with MEM_TOP_DOWN) over the gaps between regions.
            std::vector<std::pair<uint64_t, uint64_t>> gaps; // [start, end)
            uint64_t cursor = kVirtualBase;
            for (const auto& [b, r] : vregions_) {
                // Reservations a guest made outside the arena (fixed addresses) are not in its gaps.
                if (b + r.size <= kVirtualBase) continue;
                if (b >= arena_end) break;
                if (b > cursor) gaps.emplace_back(cursor, b);
                cursor = (b + r.size + kAllocationGranularity - 1) & ~(kAllocationGranularity - 1);
            }
            if (cursor < arena_end) gaps.emplace_back(cursor, arena_end);
            bool found = false;
            if (type & kMemTopDown) {
                for (auto g = gaps.rbegin(); g != gaps.rend() && !found; ++g) {
                    if (g->second - g->first >= span) { base = (g->second - span) & ~(kAllocationGranularity - 1); found = base >= g->first; }
                }
            } else {
                for (const auto& g : gaps) {
                    if (g.second - g.first >= span) { base = g.first; found = true; break; }
                }
            }
            if (!found) return 0;
        }
        VRegion r;
        r.size = len;
        r.allocation_protect = protect;
        r.write_watch = (type & kMemWriteWatch) != 0;
        if (r.write_watch) {
            has_write_watch_ = true;
            ww_low_ = std::min(ww_low_, base);
            ww_high_ = std::max(ww_high_, base + len);
            DropWindows(base, base + len);
        }
        const size_t pages = static_cast<size_t>(len / kPageSize);
        r.page_state.assign(pages, commit ? kMemCommit : kMemReserve);
        r.page_protect.assign(pages, commit ? protect : 0);
        zero_pages(base, len);
        vregions_.emplace(base, std::move(r));
        if (commit && (protect & kPageGuard)) UpdateGuardPages(base, base + len, protect);
        return base;
    }
    // Commit inside an existing reservation.
    auto it = vregions_.upper_bound(addr);
    if (it == vregions_.begin()) return 0;
    --it;
    const uint64_t first = addr & ~(kPageSize - 1);
    const uint64_t last = (addr + size + kPageSize - 1) & ~(kPageSize - 1);
    if (last > it->first + it->second.size) return 0;
    for (uint64_t p = first; p < last; p += kPageSize) {
        const size_t idx = static_cast<size_t>((p - it->first) / kPageSize);
        if (it->second.page_state[idx] != kMemCommit) zero_pages(p, kPageSize);
        it->second.page_state[idx] = kMemCommit;
        it->second.page_protect[idx] = protect;
    }
    if ((protect & kPageGuard) || !guard_pages_.empty()) UpdateGuardPages(first, last, protect);
    return first;
}

bool X64HybridExecutor::VirtualFree(uint64_t addr, uint64_t size, uint32_t type) {
    auto it = vregions_.upper_bound(addr);
    if (it == vregions_.begin()) return false;
    --it;
    VRegion& r = it->second;
    if (addr >= it->first + r.size) return false;
    if (type & kMemRelease) {
        if (size != 0 || addr != it->first) return false; // ERROR_INVALID_PARAMETER
        if (!guard_pages_.empty()) UpdateGuardPages(it->first, it->first + r.size, 0);
        if (it->first < kVirtualBase || it->first >= kVirtualBase + kVirtualSize) {
            UnmapSegment(it->first); // a reservation outside the arena owns its segment
        } else if (uint8_t* p = mem_.Translate(it->first, r.size)) {
            ZeroHostBytes(p, r.size);
        }
        if (r.write_watch) {
            const uint64_t first = it->first, last = first + r.size;
            ww_dirty_.erase(ww_dirty_.lower_bound(first), ww_dirty_.lower_bound(last));
            vregions_.erase(it);
            has_write_watch_ = false;
            ww_low_ = ~0ull;
            ww_high_ = 0;
            for (const auto& kv : vregions_) {
                if (!kv.second.write_watch) continue;
                has_write_watch_ = true;
                ww_low_ = std::min(ww_low_, kv.first);
                ww_high_ = std::max(ww_high_, kv.first + kv.second.size);
            }
            DropWindows(first, last); // its dirty pages were cached as plain memory
        } else {
            vregions_.erase(it);
        }
        return true;
    }
    if (type & kMemDecommit) {
        const uint64_t first = addr & ~(kPageSize - 1);
        const uint64_t last = size == 0 ? it->first + r.size : ((addr + size + kPageSize - 1) & ~(kPageSize - 1));
        if (last > it->first + r.size) return false;
        if (!guard_pages_.empty()) UpdateGuardPages(first, last, 0);
        for (uint64_t p = first; p < last; p += kPageSize) {
            const size_t idx = static_cast<size_t>((p - it->first) / kPageSize);
            r.page_state[idx] = kMemReserve;
            r.page_protect[idx] = 0;
        }
        if (uint8_t* p = mem_.Translate(first, last - first)) std::memset(p, 0, last - first);
        return true;
    }
    return false;
}

void X64HybridExecutor::MarkWriteWatch(uint64_t va, size_t size) {
    if (size == 0 || va >= ww_high_ || va < ww_low_) return;
    auto it = vregions_.upper_bound(va);
    if (it == vregions_.begin()) return;
    --it;
    if (!it->second.write_watch) return;
    const uint64_t end = std::min<uint64_t>(va + size, it->first + it->second.size);
    for (uint64_t p = va & ~(kPageSize - 1); p < end; p += kPageSize) ww_dirty_.insert(p);
}

bool X64HybridExecutor::IsWriteWatchRange(uint64_t addr, uint64_t size) const {
    if (size == 0 || addr + size < addr) return false;
    auto it = vregions_.upper_bound(addr);
    if (it == vregions_.begin()) return false;
    --it;
    return it->second.write_watch && addr + size <= it->first + it->second.size;
}

void X64HybridExecutor::ResetWriteWatch(uint64_t addr, uint64_t size) {
    ww_dirty_.erase(ww_dirty_.lower_bound(addr & ~(kPageSize - 1)), ww_dirty_.lower_bound(addr + size));
    DropWindows(addr, addr + size); // the next write of each page must be recorded again
}

std::vector<uint64_t> X64HybridExecutor::GetWriteWatch(uint64_t addr, uint64_t size, size_t max_entries, bool reset) {
    std::vector<uint64_t> out;
    auto first = ww_dirty_.lower_bound(addr & ~(kPageSize - 1));
    auto last = ww_dirty_.lower_bound(addr + size);
    auto it = first;
    for (; it != last && out.size() < max_entries; ++it) out.push_back(*it);
    if (reset && !out.empty()) {
        ww_dirty_.erase(first, it);
        DropWindows(out.front(), out.back() + kPageSize);
    }
    return out;
}

bool X64HybridExecutor::VirtualProtect(uint64_t addr, uint64_t size, uint32_t protect, uint32_t* old_protect) {
    if (size == 0) return false;
    auto it = vregions_.upper_bound(addr);
    if (it != vregions_.begin()) {
        --it;
        VRegion& r = it->second;
        if (addr < it->first + r.size) {
            const uint64_t first = addr & ~(kPageSize - 1);
            const uint64_t last = (addr + size + kPageSize - 1) & ~(kPageSize - 1);
            if (last > it->first + r.size) return false;
            for (uint64_t p = first; p < last; p += kPageSize) {
                if (r.page_state[static_cast<size_t>((p - it->first) / kPageSize)] != kMemCommit) return false;
            }
            if (old_protect) *old_protect = r.page_protect[static_cast<size_t>((first - it->first) / kPageSize)];
            for (uint64_t p = first; p < last; p += kPageSize) r.page_protect[static_cast<size_t>((p - it->first) / kPageSize)] = protect;
            if ((protect & kPageGuard) || !guard_pages_.empty()) UpdateGuardPages(first, last, protect);
            return true;
        }
    }
    // Image, stack, heap: report the current protection and accept (not enforced).
    MemoryInfo info;
    if (!VirtualQuery(addr, info) || info.state != kMemCommit) return false;
    if (old_protect) *old_protect = info.protect;
    if (native_) NativeProtectChanged(addr & ~(kPageSize - 1), (addr + size + kPageSize - 1) & ~(kPageSize - 1), protect);
    return true;
}

bool X64HybridExecutor::VirtualQuery(uint64_t addr, MemoryInfo& info) const {
    info = MemoryInfo{};
    const uint64_t page = addr & ~(kPageSize - 1);
    const bool in_arena = varena_mapped_ && addr >= kVirtualBase && addr < kVirtualBase + kVirtualSize;
    auto region_it = vregions_.upper_bound(addr);
    const bool in_region = region_it != vregions_.begin() && addr < std::prev(region_it)->first + std::prev(region_it)->second.size;
    if (in_arena || in_region) {
        auto it = region_it;
        if (it != vregions_.begin()) {
            auto r = std::prev(it);
            if (addr < r->first + r->second.size) {
                const VRegion& v = r->second;
                size_t idx = static_cast<size_t>((page - r->first) / kPageSize);
                const uint32_t st = v.page_state[idx], pr = v.page_protect[idx];
                size_t end = idx;
                while (end < v.page_state.size() && v.page_state[end] == st && v.page_protect[end] == pr) ++end;
                info.base = page;
                info.allocation_base = r->first;
                info.allocation_protect = v.allocation_protect;
                info.region_size = (end - idx) * kPageSize;
                info.state = st;
                info.protect = st == kMemCommit ? pr : 0;
                info.type = kMemPrivate;
                return true;
            }
        }
        // Free gap up to the next reservation.
        const uint64_t next = it == vregions_.end() ? kVirtualBase + kVirtualSize : it->first;
        info.base = page;
        info.region_size = next - page;
        info.state = kMemFree;
        info.protect = kPageNoAccess;
        return true;
    }
    if (image_size_ != 0 && addr >= image_base_ && addr < image_base_ + image_size_) {
        info.allocation_base = image_base_;
        info.allocation_protect = kPageExecuteWriteCopy;
        info.state = kMemCommit;
        info.type = kMemImage;
        uint64_t lo = image_base_, hi = image_base_ + kPageSize;
        uint32_t prot = kPageReadOnly; // headers
        for (const Pe64Section& s : image_sections_) {
            const uint64_t sb = image_base_ + s.virtual_address;
            const uint64_t se = sb + ((std::max<uint64_t>(s.virtual_size, s.raw_size) + kPageSize - 1) & ~(kPageSize - 1));
            if (addr >= sb && addr < se) { lo = sb; hi = se; prot = SectionProtect(s); break; }
        }
        info.base = page;
        info.region_size = hi - page;
        info.protect = prot;
        (void)lo;
        return true;
    }
    for (const GuestDll& g : guest_dlls_) {
        if (g.size != 0 && addr >= g.base && addr < g.base + g.size) {
            info.allocation_base = g.base;
            info.allocation_protect = kPageExecuteWriteCopy;
            info.state = kMemCommit;
            info.type = kMemImage;
            uint64_t hi = g.base + kPageSize;
            uint32_t prot = kPageReadOnly;
            for (const Pe64Section& s : g.sections) {
                const uint64_t sb = g.base + s.virtual_address;
                const uint64_t se = sb + ((std::max<uint64_t>(s.virtual_size, s.raw_size) + kPageSize - 1) & ~(kPageSize - 1));
                if (addr >= sb && addr < se) { hi = se; prot = SectionProtect(s); break; }
            }
            if (hi > g.base + g.size) hi = g.base + g.size;
            info.base = page;
            info.region_size = hi > page ? hi - page : kPageSize;
            info.protect = prot;
            return true;
        }
    }
    if (addr >= kModuleBase && addr < kModuleBase + kModuleRegionSize && mem_.IsMapped(kModuleBase, 1)) {
        const uint64_t slot = (addr - kModuleBase) & ~(kModuleSlot - 1);
        info.base = page;
        info.allocation_base = kModuleBase + slot;
        info.allocation_protect = kPageExecuteWriteCopy;
        info.region_size = kModuleBase + slot + kModuleSlot - page;
        info.state = kMemCommit;
        info.protect = kPageReadOnly;
        info.type = slot == kLdrDataOffset ? kMemPrivate : kMemImage;
        return true;
    }
    struct Fixed { uint64_t base, size; };
    const Fixed fixed[] = {{kStackLimit, stack_top_ - kStackLimit}, {kTebVa, 0x2000}, {kPebVa, 0x1000}, {kHeapHeaderVa, kHeapHeaderSlot * kHeapHeaderSlots},
                           {kProcessParamsVa, kProcessParamsSize},
                           {kHeapBase, heap_mapped_end_ - kHeapBase}};
    for (const Fixed& f : fixed) {
        if (f.size != 0 && addr >= f.base && addr < f.base + f.size) {
            info.base = page;
            info.allocation_base = f.base;
            info.allocation_protect = kPageReadWrite;
            info.region_size = f.base + f.size - page;
            info.state = kMemCommit;
            info.protect = kPageReadWrite;
            info.type = kMemPrivate;
            return true;
        }
    }
    return false;
}

} // namespace macky
