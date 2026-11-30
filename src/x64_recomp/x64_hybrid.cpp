#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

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
        case X64StopReason::ShimFailed: return "ShimFailed";
        case X64StopReason::ExitRequested: return "ExitRequested";
        case X64StopReason::StepLimit: return "StepLimit";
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

void X64GuestMemory::Clear() {
    segs_.clear();
    last_ = 0;
}

const X64GuestMemory::Segment* X64GuestMemory::Find(uint64_t va, size_t size) const {
    auto fits = [&](const Segment& s) { return va >= s.base && va - s.base <= s.size && size <= s.size - (va - s.base); };
    if (last_ < segs_.size() && fits(segs_[last_])) return &segs_[last_];
    for (size_t i = 0; i < segs_.size(); ++i) {
        if (fits(segs_[i])) {
            last_ = i;
            return &segs_[i];
        }
    }
    return nullptr;
}

bool X64GuestMemory::Read(uint64_t va, void* dst, size_t size) const {
    if (size == 0) return true;
    if (const Segment* s = Find(va, size)) {
        std::memcpy(dst, s->bytes.get() + (va - s->base), size);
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
        std::memcpy(s->bytes.get() + (va - s->base), src, size);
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

std::string X64GuestMemory::SegmentName(uint64_t va) const {
    const Segment* s = Find(va, 1);
    return s ? s->name : std::string();
}

// ---------------------------------------------------------------------------------------------
// Interpreter

class X64HybridExecutor::Interp {
public:
    Interp(X64HybridExecutor& exec) : ex_(exec), cpu_(exec.cpu_) {}

    // Executes one instruction at cpu.rip. Throws Fault on a stop.
    void Step();

private:
    using Fault = X64HybridExecutor::Fault;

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
    [[noreturn]] void Unsupported() {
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
        Throw(X64StopReason::MemoryFault, text);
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
        uint64_t v = 0;
        if (!ex_.mem_.Read(va, &v, static_cast<size_t>(size))) MemFault(va, size, false);
        return v;
    }
    void Store(uint64_t va, uint64_t v, int size) {
        if (!ex_.mem_.Write(va, &v, static_cast<size_t>(size))) MemFault(va, size, true);
    }
    void LoadBytes(uint64_t va, void* dst, size_t n) { if (!ex_.mem_.Read(va, dst, n)) MemFault(va, n, false); }
    void StoreBytes(uint64_t va, const void* src, size_t n) { if (!ex_.mem_.Write(va, src, n)) MemFault(va, n, true); }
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
    void Sse(uint8_t op);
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
            if (d == 0) Throw(X64StopReason::DivideError, "divide by zero");
            if (size == 8) {
                unsigned __int128 n = (static_cast<unsigned __int128>(cpu_.gpr[R::RDX]) << 64) | cpu_.gpr[R::RAX];
                if (sign) {
                    __int128 sn = static_cast<__int128>(n);
                    __int128 q = sn / static_cast<int64_t>(d), rm = sn % static_cast<int64_t>(d);
                    if (q > INT64_MAX || q < INT64_MIN) Throw(X64StopReason::DivideError, "idiv overflow");
                    cpu_.gpr[R::RAX] = static_cast<uint64_t>(q);
                    cpu_.gpr[R::RDX] = static_cast<uint64_t>(rm);
                } else {
                    unsigned __int128 q = n / d, rm = n % d;
                    if (q >> 64) Throw(X64StopReason::DivideError, "div overflow");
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
                if (sq != SignExtend(static_cast<uint64_t>(sq) & Mask(size), size)) Throw(X64StopReason::DivideError, "idiv overflow");
                q = static_cast<uint64_t>(sq);
                rm = static_cast<uint64_t>(sn % sd);
            } else {
                q = n / d;
                rm = n % d;
                if (q > Mask(size)) Throw(X64StopReason::DivideError, "div overflow");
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
    // A plain x86-64 CPU with SSE..SSE4.2 and POPCNT, no AVX/OSXSAVE: the CRT
    // (__isa_available_init) then never runs XGETBV and picks its SSE2/SSE4.2 paths.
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
            b = 0x00010800;
            c = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23); // SSE3 SSSE3 CX16 SSE4.1 SSE4.2 POPCNT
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

void X64HybridExecutor::Interp::Sse(uint8_t op) {
    // Legacy-SSE subset: moves, logic and the integer compares the CRT string routines use.
    // Writes keep ymm bits 128..255, as legacy SSE encodings do.
    DecodeModRM();
    auto load128 = [&](uint8_t out[16]) {
        if (RmIsReg()) std::memcpy(out, Xmm(rm_), 16);
        else LoadBytes(Ea(), out, 16);
    };
    uint8_t* dst = Xmm(reg_);
    uint8_t src[16];
    switch (op) {
        case 0x10: case 0x11: { // MOVUPS/MOVUPD/MOVSS/MOVSD
            const int n = rep_ ? 4 : (repne_ ? 8 : 16);
            if (op == 0x10) {
                if (RmIsReg()) {
                    std::memcpy(dst, Xmm(rm_), n);
                } else {
                    uint8_t tmp[16]{};
                    LoadBytes(Ea(), tmp, n);
                    std::memcpy(dst, tmp, 16); // scalar loads zero the rest
                }
            } else {
                if (RmIsReg()) std::memcpy(Xmm(rm_), dst, n);
                else StoreBytes(Ea(), dst, n);
            }
            return;
        }
        case 0x28: load128(src); std::memcpy(dst, src, 16); return; // MOVAPS/MOVAPD
        case 0x29:
            if (RmIsReg()) std::memcpy(Xmm(rm_), dst, 16);
            else StoreBytes(Ea(), dst, 16);
            return;
        case 0x6F: // MOVDQA/MOVDQU
            if (!opsz16_ && !rep_) Unsupported();
            load128(src);
            std::memcpy(dst, src, 16);
            return;
        case 0x7F:
            if (!opsz16_ && !rep_) Unsupported();
            if (RmIsReg()) std::memcpy(Xmm(rm_), dst, 16);
            else StoreBytes(Ea(), dst, 16);
            return;
        case 0x54: case 0x55: case 0x56: case 0x57: // ANDPS ANDNPS ORPS XORPS (+PD)
        case 0xDB: case 0xDF: case 0xEB: case 0xEF: // PAND PANDN POR PXOR
            if (op >= 0xDB && !opsz16_) Unsupported();
            load128(src);
            for (int i = 0; i < 16; ++i) {
                switch (op) {
                    case 0x54: case 0xDB: dst[i] &= src[i]; break;
                    case 0x55: case 0xDF: dst[i] = static_cast<uint8_t>(~dst[i] & src[i]); break;
                    case 0x56: case 0xEB: dst[i] |= src[i]; break;
                    default: dst[i] ^= src[i]; break;
                }
            }
            return;
        case 0x74: case 0x75: case 0x76: { // PCMPEQB/W/D
            if (!opsz16_) Unsupported();
            load128(src);
            const int w = op == 0x74 ? 1 : (op == 0x75 ? 2 : 4);
            for (int i = 0; i < 16; i += w) {
                bool eq = std::memcmp(dst + i, src + i, w) == 0;
                std::memset(dst + i, eq ? 0xFF : 0, w);
            }
            return;
        }
        case 0xD7: { // PMOVMSKB r32, xmm
            if (!opsz16_ || !RmIsReg()) Unsupported();
            uint32_t m = 0;
            for (int i = 0; i < 16; ++i) m |= static_cast<uint32_t>(Xmm(rm_)[i] >> 7) << i;
            cpu_.gpr[reg_] = m;
            return;
        }
        case 0x6E: { // MOVD/MOVQ xmm, r/m
            if (!opsz16_) Unsupported();
            const int n = RexW() ? 8 : 4;
            uint64_t v = ReadRM(n);
            std::memset(dst, 0, 16);
            std::memcpy(dst, &v, n);
            return;
        }
        case 0x7E: {
            if (rep_) { // MOVQ xmm, xmm/m64
                uint64_t v = 0;
                if (RmIsReg()) std::memcpy(&v, Xmm(rm_), 8);
                else v = Load(Ea(), 8);
                std::memset(dst, 0, 16);
                std::memcpy(dst, &v, 8);
                return;
            }
            if (!opsz16_) Unsupported();
            const int n = RexW() ? 8 : 4; // MOVD/MOVQ r/m, xmm
            uint64_t v = 0;
            std::memcpy(&v, dst, n);
            WriteRM(n, v);
            return;
        }
        case 0xD6: { // MOVQ xmm/m64, xmm
            if (!opsz16_) Unsupported();
            uint64_t v = 0;
            std::memcpy(&v, dst, 8);
            if (RmIsReg()) {
                std::memset(Xmm(rm_), 0, 16);
                std::memcpy(Xmm(rm_), &v, 8);
            } else {
                Store(Ea(), v, 8);
            }
            return;
        }
        case 0x6C: case 0x6D: { // PUNPCKLQDQ / PUNPCKHQDQ
            if (!opsz16_) Unsupported();
            load128(src);
            if (op == 0x6C) std::memcpy(dst + 8, src, 8);
            else { std::memcpy(dst, dst + 8, 8); std::memcpy(dst + 8, src + 8, 8); }
            return;
        }
        case 0x60: case 0x61: case 0x62: { // PUNPCKLBW/WD/DQ
            if (!opsz16_) Unsupported();
            load128(src);
            const int w = op == 0x60 ? 1 : (op == 0x61 ? 2 : 4);
            uint8_t out[16];
            for (int i = 0, o = 0; o < 16; i += w) {
                std::memcpy(out + o, dst + i, w); o += w;
                std::memcpy(out + o, src + i, w); o += w;
            }
            std::memcpy(dst, out, 16);
            return;
        }
        case 0x70: { // PSHUFD
            if (!opsz16_) Unsupported();
            uint8_t imm = 0;
            // The immediate follows ModRM/displacement: fetch before Ea().
            if (RmIsReg()) { imm = F8(); std::memcpy(src, Xmm(rm_), 16); }
            else { imm = F8(); LoadBytes(Ea(), src, 16); }
            uint8_t out[16];
            for (int i = 0; i < 4; ++i) std::memcpy(out + 4 * i, src + 4 * ((imm >> (2 * i)) & 3), 4);
            std::memcpy(dst, out, 16);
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
        case 0x0B: Throw(X64StopReason::Breakpoint, "ud2");
        case 0x05: Unsupported(); // syscall: never from user code we run
        case 0x0D: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
            DecodeModRM(); // prefetch / multi-byte NOP / endbr64 (F3 0F 1E FA)
            break;
        case 0x01:
            if (F8() == 0xD0) { // XGETBV: x87 + SSE state only (no AVX advertised)
                cpu_.gpr[R::RAX] = 3;
                cpu_.gpr[R::RDX] = 0;
                break;
            }
            Unsupported();
        case 0x31: { // RDTSC: derived from the step count, deterministic
            uint64_t t = ex_.steps_ * 3;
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
            if (cpu_.Flag(x64flags::ZF)) WriteRM(size, GetReg(size, reg_));
            else SetReg(size, R::RAX, dest);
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
            if (count == 0) break;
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
        case 0xAE: { // fences, LDMXCSR / STMXCSR
            DecodeModRM();
            if (RmIsReg()) break; // LFENCE / MFENCE / SFENCE
            switch (reg_ & 7) {
                case 2: cpu_.mxcsr = static_cast<uint32_t>(Load(Ea(), 4)); break;
                case 3: Store(Ea(), cpu_.mxcsr, 4); break;
                default: Unsupported();
            }
            break;
        }
        default:
            Sse(op);
            break;
    }
    cpu_.rip = NextRip();
}

void X64HybridExecutor::Interp::Step() {
    using R = X64CpuState;
    start_ = cpu_.rip;
    // Up to 15 bytes, fewer at the end of a segment.
    avail_ = 0;
    while (avail_ < 15 && ex_.mem_.Read(start_ + avail_, &buf_[avail_], 1)) ++avail_;
    if (avail_ == 0) MemFault(start_, 1, false);
    pos_ = 0;
    opsz16_ = addr32_ = rep_ = repne_ = false;
    seg_ = -1;
    rex_ = 0;

    uint8_t op = 0;
    for (;;) {
        op = F8();
        switch (op) {
            case 0x66: opsz16_ = true; continue;
            case 0x67: addr32_ = true; continue;
            case 0xF2: repne_ = true; rep_ = false; continue;
            case 0xF3: rep_ = true; repne_ = false; continue;
            case 0xF0: continue; // LOCK: one guest thread, already atomic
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
        case 0xCC: Throw(X64StopReason::Breakpoint, "int3");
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
        default: Unsupported();
    }
    cpu_.rip = NextRip();
}

// ---------------------------------------------------------------------------------------------
// X64HybridExecutor

bool X64HybridExecutor::InitSystemSegments(uint64_t stack_size) {
    stack_size = (stack_size + 0xFFFF) & ~0xFFFFull;
    if (stack_size == 0) stack_size = 0x100000;
    if (!mem_.Map(kStackLimit, stack_size, "stack") || !mem_.Map(kTebVa, 0x2000, "teb") ||
        !mem_.Map(kPebVa, 0x1000, "peb") || !mem_.Map(kTrampolineBase, kTrampolineRegionSize, "trampolines")) {
        error_ = "cannot map system segments";
        return false;
    }
    stack_top_ = kStackLimit + stack_size;
    // Each trampoline is HLT-filled (0xF4): reaching one is caught before decoding, so the
    // bytes only matter to a guest that reads its own IAT targets.
    std::vector<uint8_t> hlt(kTrampolineRegionSize, 0xF4);
    mem_.Write(kTrampolineBase, hlt.data(), hlt.size());

    // NT_TIB64 / TEB64 fields the CRT startup reads through gs:.
    WriteU64(kTebVa + 0x00, 0);              // ExceptionList (unused on x64)
    WriteU64(kTebVa + 0x08, stack_top_);     // StackBase
    WriteU64(kTebVa + 0x10, kStackLimit);    // StackLimit
    WriteU64(kTebVa + 0x30, kTebVa);         // Self
    WriteU64(kTebVa + 0x40, kGuestProcessId); // ClientId.UniqueProcess
    WriteU64(kTebVa + 0x48, kGuestThreadId);  // ClientId.UniqueThread
    WriteU64(kTebVa + 0x58, kTebVa + 0x1000); // ThreadLocalStoragePointer (array, filled by TLS setup)
    WriteU64(kTebVa + 0x60, kPebVa);          // ProcessEnvironmentBlock
    cpu_ = X64CpuState{};
    cpu_.gs_base = kTebVa;
    cpu_.gpr[X64CpuState::RSP] = stack_top_ - 0x100;
    return true;
}

bool X64HybridExecutor::Reset(uint64_t stack_size) {
    mem_.Clear();
    trampolines_.clear();
    trampoline_by_key_.clear();
    import_log_.clear();
    image_base_ = entry_point_ = 0;
    steps_ = 0;
    prev_rip_ = 0;
    exit_requested_ = false;
    exit_code_ = 0;
    error_.clear();
    return InitSystemSegments(stack_size);
}

uint64_t X64HybridExecutor::NewTrampoline(const std::string& dll, const std::string& function) {
    const std::string key = ImportKey(dll, function);
    auto it = trampoline_by_key_.find(key);
    if (it != trampoline_by_key_.end()) return it->second;
    const uint64_t va = kTrampolineBase + trampolines_.size() * kTrampolineStride;
    if (va >= kReturnSentinel) return 0;
    trampolines_.push_back(Trampoline{Lower(dll), function});
    trampoline_by_key_.emplace(key, va);
    return va;
}

uint64_t X64HybridExecutor::AddImportTrampoline(const std::string& dll, const std::string& function) {
    return NewTrampoline(dll, function);
}

uint64_t X64HybridExecutor::TrampolineFor(const std::string& dll, const std::string& function) const {
    auto it = trampoline_by_key_.find(ImportKey(dll, function));
    return it == trampoline_by_key_.end() ? 0 : it->second;
}

bool X64HybridExecutor::LoadPe(const Pe64Image& pe, uint64_t stack_size) {
    if (!Reset(stack_size)) return false;
    image_base_ = pe.ImageBase();
    entry_point_ = pe.EntryPointVa();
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
    for (const Pe64Import& imp : pe.Imports()) {
        std::string fn = imp.by_ordinal ? "#" + std::to_string(imp.ordinal) : imp.function_name;
        uint64_t va = NewTrampoline(imp.dll_name, fn);
        if (va == 0 || !WriteU64(imp.iat_va, va)) {
            error_ = "cannot bind import " + imp.dll_name + "!" + fn;
            return false;
        }
    }
    WriteU64(kPebVa + 0x10, image_base_); // PEB.ImageBaseAddress
    return true;
}

void X64HybridExecutor::RegisterImport(const std::string& name, ImportHandler handler) {
    auto bang = name.find('!');
    std::string key = bang == std::string::npos ? name : Lower(name.substr(0, bang)) + name.substr(bang);
    handlers_[key] = std::move(handler);
}

const X64HybridExecutor::ImportHandler* X64HybridExecutor::FindHandler(const Trampoline& t) const {
    auto it = handlers_.find(t.dll + "!" + t.function);
    if (it != handlers_.end()) return &it->second;
    it = handlers_.find(t.function);
    return it != handlers_.end() ? &it->second : nullptr;
}

uint64_t X64HybridExecutor::Arg(int index) const {
    switch (index) {
        case 0: return cpu_.gpr[X64CpuState::RCX];
        case 1: return cpu_.gpr[X64CpuState::RDX];
        case 2: return cpu_.gpr[X64CpuState::R8];
        case 3: return cpu_.gpr[X64CpuState::R9];
        default: {
            uint64_t v = 0;
            ReadU64(cpu_.gpr[X64CpuState::RSP] + 8 + 32 + 8 * static_cast<uint64_t>(index - 4), v);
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
    if (!WriteU64(cpu_.gpr[X64CpuState::RSP] - 8, v)) return false;
    cpu_.gpr[X64CpuState::RSP] -= 8;
    return true;
}

bool X64HybridExecutor::Pop64(uint64_t& out) {
    if (!ReadU64(cpu_.gpr[X64CpuState::RSP], out)) return false;
    cpu_.gpr[X64CpuState::RSP] += 8;
    return true;
}

bool X64HybridExecutor::DispatchImport(X64RunResult& result) {
    const uint64_t off = cpu_.rip - kTrampolineBase;
    const size_t idx = static_cast<size_t>(off / kTrampolineStride);
    uint64_t ret = 0;
    ReadU64(cpu_.gpr[X64CpuState::RSP], ret);
    if (off % kTrampolineStride != 0 || idx >= trampolines_.size()) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "jump into the trampoline region outside any import";
        return false;
    }
    const Trampoline& t = trampolines_[idx];
    const ImportHandler* h = FindHandler(t);
    if (!h) {
        result.reason = X64StopReason::UnsupportedImport;
        result.import_dll = t.dll;
        result.import_function = t.function;
        result.import_caller_rip = prev_rip_;
        result.import_return_address = ret;
        result.error = "unsupported import " + t.dll + "!" + t.function;
        return false;
    }
    import_log_.push_back(X64ImportCall{t.dll, t.function, prev_rip_, ret, steps_});
    if (!(*h)(cpu_, *this)) {
        result.reason = X64StopReason::ShimFailed;
        result.import_dll = t.dll;
        result.import_function = t.function;
        result.import_caller_rip = prev_rip_;
        result.import_return_address = ret;
        result.error = "shim failed: " + t.dll + "!" + t.function;
        return false;
    }
    // The shim returns like a Windows x64 callee: pop the return address (args stay, caller cleans).
    uint64_t back = 0;
    if (!Pop64(back)) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "import return: stack unmapped";
        return false;
    }
    cpu_.rip = back;
    if (exit_requested_) {
        result.reason = X64StopReason::ExitRequested;
        result.exit_code = exit_code_;
        return false;
    }
    return true;
}

X64RunResult X64HybridExecutor::Run(uint64_t start_rip, uint64_t max_steps) {
    X64RunResult result;
    exit_requested_ = false;
    // Enter as if CALLed: RSP is 16-byte aligned before the return address is pushed.
    cpu_.gpr[X64CpuState::RSP] &= ~0xFull;
    if (!Push64(kReturnSentinel)) {
        result.reason = X64StopReason::MemoryFault;
        result.error = "stack unmapped";
        result.final_cpu = cpu_;
        return result;
    }
    cpu_.rip = start_rip;
    const uint64_t first = steps_;
    Interp interp(*this);
    for (;;) {
        if (max_steps != 0 && steps_ - first >= max_steps) {
            result.reason = X64StopReason::StepLimit;
            break;
        }
        if (cpu_.rip == kReturnSentinel) {
            result.reason = X64StopReason::Returned;
            break;
        }
        if (cpu_.rip >= kTrampolineBase && cpu_.rip < kTrampolineBase + kTrampolineRegionSize) {
            ++steps_;
            if (!DispatchImport(result)) break;
            continue;
        }
        try {
            const uint64_t at = cpu_.rip;
            interp.Step();
            prev_rip_ = at;
            ++steps_;
        } catch (const Fault& f) {
            result.reason = f.reason;
            result.error = f.message;
            break;
        }
    }
    result.steps = steps_ - first;
    result.rip = cpu_.rip;
    result.final_cpu = cpu_;
    return result;
}

} // namespace macky
