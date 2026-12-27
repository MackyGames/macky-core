// x86-64 -> C++ lifter for X64HybridExecutor native modules. Design: docs/x64-aot.md.
//
// Generated function contract (RuntimePrelude):
//   int F_<va>(X64State* s): entered with s->rip at one of its block starts and the full guest state in
//   *s. Returns kX64Ret (a RET popped s->rip), kX64Exit (continue in the executor at s->rip),
//   kX64ExitInterp (the executor interprets the instruction at s->rip first) or kX64Stop (a nested run
//   stopped the program). Registers live in locals r0..r15 and the arithmetic flags in six bools; they
//   are written back to *s at every boundary (hooks, exits, returns).

#include "macky/x64_recomp/x64_lifter.hpp"

#include "macky/x64_recomp/x64_native_abi.hpp"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace macky {

namespace {

// ---------------------------------------------------------------------------------------------
// Image bytes as mapped (executable sections only).
struct ExecSection {
    uint64_t begin = 0, end = 0; // VA, end = begin + mapped bytes
    const uint8_t* data = nullptr;
};

class Image {
public:
    explicit Image(const Pe64Image& pe) : base_(pe.ImageBase()) {
        const auto& raw = pe.RawBytes();
        for (const auto& s : pe.Sections()) {
            if (!s.IsExecutable() && !s.ContainsCode()) continue;
            if (s.raw_size == 0 || s.raw_offset >= raw.size()) continue;
            uint64_t n = std::min<uint64_t>(s.raw_size, raw.size() - s.raw_offset);
            if (s.virtual_size) n = std::min<uint64_t>(n, s.virtual_size);
            secs_.push_back({base_ + s.virtual_address, base_ + s.virtual_address + n, raw.data() + s.raw_offset});
        }
    }
    // Pointer to va and how many bytes follow it inside the same section; null if va is not code.
    const uint8_t* At(uint64_t va, size_t& avail) const {
        for (const auto& s : secs_) {
            if (va >= s.begin && va < s.end) {
                avail = static_cast<size_t>(s.end - va);
                return s.data + (va - s.begin);
            }
        }
        avail = 0;
        return nullptr;
    }
    bool IsCode(uint64_t va) const {
        size_t n;
        return At(va, n) != nullptr;
    }
    uint64_t Base() const { return base_; }
    const std::vector<ExecSection>& Sections() const { return secs_; }

private:
    uint64_t base_;
    std::vector<ExecSection> secs_;
};

// ---------------------------------------------------------------------------------------------
// Decoder (lengths for all of x86-64 that compilers emit; operands for the translated subset).
struct Insn {
    uint64_t va = 0;
    int len = 0; // 0: unknown length (leave to the interpreter)
    bool o16 = false, a32 = false, rep = false, repne = false, lock = false;
    uint8_t rex = 0;
    bool has_rex = false;
    int seg = -1;  // 4 fs, 5 gs
    int map = 0;   // 0 one-byte, 1 0F, 2 0F38, 3 0F3A, 5.. VEX (4 + mmmmm)
    int vvvv = 0;  // VEX: extra source register (already un-inverted)
    int pp = 0;    // VEX: implied prefix (0 none, 1 66, 2 F3, 3 F2)
    bool vl = false; // VEX.L: 256-bit operation
    uint8_t op = 0;
    bool modrm = false;
    int mod = 0, reg = 0, rm = 0; // reg with REX.R; rm with REX.B (register form)
    int base = -1, index = -1, scale = 0;
    int64_t disp = 0;
    bool riprel = false;
    int64_t imm = 0; // sign-extended from its size
    int immsz = 0;
    bool fall_tail = false; // falls through to code outside this function

    uint64_t Next() const { return va + static_cast<uint64_t>(len); }
    bool W() const { return (rex & 8) != 0; }
    bool Mem() const { return modrm && mod != 3; }
};

bool Invalid64(uint8_t o) {
    switch (o) {
        case 0x06: case 0x07: case 0x0E: case 0x16: case 0x17: case 0x1E: case 0x1F: case 0x27: case 0x2F:
        case 0x37: case 0x3F: case 0x60: case 0x61: case 0x62: case 0x82: case 0x9A: case 0xCE: case 0xD4:
        case 0xD5: case 0xD6: case 0xEA:
            return true;
        default:
            return false;
    }
}

bool HasModrm0(uint8_t o) {
    if (o < 0x40) return (o & 7) < 4;
    if (o >= 0x80 && o <= 0x8F) return true;
    if (o >= 0xD0 && o <= 0xD3) return true;
    if (o >= 0xD8 && o <= 0xDF) return true;
    switch (o) {
        case 0x63: case 0x69: case 0x6B: case 0xC0: case 0xC1: case 0xC6: case 0xC7: case 0xF6: case 0xF7: case 0xFE: case 0xFF:
            return true;
        default:
            return false;
    }
}

bool Invalid0F(uint8_t o) {
    switch (o) {
        case 0x04: case 0x0A: case 0x0C: case 0x0F: case 0x24: case 0x25: case 0x26: case 0x27: case 0x36: case 0x39:
        case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0xA6: case 0xA7:
            return true;
        default:
            return false;
    }
}

bool HasModrm0F(uint8_t o) {
    if (o >= 0x30 && o <= 0x37) return false;
    if (o >= 0x80 && o <= 0x8F) return false;
    if (o >= 0xC8 && o <= 0xCF) return false;
    switch (o) {
        case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0B: case 0x0E: case 0x77: case 0xA0: case 0xA1:
        case 0xA2: case 0xA8: case 0xA9: case 0xAA:
            return false;
        default:
            return true;
    }
}

bool Imm8_0F(uint8_t o) {
    return (o >= 0x70 && o <= 0x73) || o == 0xA4 || o == 0xAC || o == 0xBA || o == 0xC2 || o == 0xC4 || o == 0xC5 || o == 0xC6;
}

bool Decode(const uint8_t* p, size_t avail, uint64_t va, Insn& d) {
    d = Insn{};
    d.va = va;
    size_t i = 0;
    const size_t lim = std::min<size_t>(avail, 15);
    auto more = [&](size_t n) { return i + n <= lim; };
    // Legacy prefixes, then at most one REX right before the opcode.
    for (;;) {
        if (!more(1)) return false;
        const uint8_t b = p[i];
        if (b == 0x66) d.o16 = true;
        else if (b == 0x67) d.a32 = true;
        else if (b == 0xF2) { d.repne = true; d.rep = false; }
        else if (b == 0xF3) { d.rep = true; d.repne = false; }
        else if (b == 0xF0) d.lock = true;
        else if (b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36) {}
        else if (b == 0x64) d.seg = 4;
        else if (b == 0x65) d.seg = 5;
        else break;
        ++i;
    }
    if (more(1) && (p[i] & 0xF0) == 0x40) {
        d.rex = p[i] & 0x0F;
        d.has_rex = true;
        ++i;
    }
    if (!more(1)) return false;
    uint8_t o = p[i++];
    int immsz = 0;
    bool imm_extra_byte = false; // ENTER: imm16 + imm8
    if (o == 0x0F) {
        if (!more(1)) return false;
        o = p[i++];
        if (o == 0x38 || o == 0x3A) {
            d.map = o == 0x38 ? 2 : 3;
            if (!more(1)) return false;
            d.op = p[i++];
            d.modrm = true;
            immsz = d.map == 3 ? 1 : 0;
        } else {
            if (Invalid0F(o)) return false;
            d.map = 1;
            d.op = o;
            d.modrm = HasModrm0F(o);
            if (o >= 0x80 && o <= 0x8F) immsz = 4;
            else if (Imm8_0F(o)) immsz = 1;
        }
    } else if (o == 0xC4 || o == 0xC5) {
        if (d.has_rex || d.o16 || d.rep || d.repne || d.lock) return false; // VEX after these is #UD
        int mmmmm = 1;
        uint8_t last = 0; // byte with vvvv, L and pp
        if (o == 0xC5) {
            if (!more(1)) return false;
            const uint8_t v1 = p[i++];
            if (!(v1 & 0x80)) d.rex |= 4;
            last = v1;
        } else {
            if (!more(2)) return false;
            const uint8_t v1 = p[i++], v2 = p[i++];
            if (!(v1 & 0x80)) d.rex |= 4;
            if (!(v1 & 0x40)) d.rex |= 2;
            if (!(v1 & 0x20)) d.rex |= 1;
            if (v2 & 0x80) d.rex |= 8;
            mmmmm = v1 & 0x1F;
            if (mmmmm < 1 || mmmmm > 3) return false;
            last = v2;
        }
        d.vvvv = (~last >> 3) & 15;
        d.vl = (last & 4) != 0;
        d.pp = last & 3;
        if (!more(1)) return false;
        d.map = 4 + mmmmm;
        d.op = p[i++];
        d.modrm = !(mmmmm == 1 && d.op == 0x77);
        if (mmmmm == 3) immsz = 1;
        else if (mmmmm == 1 && Imm8_0F(d.op) && d.op != 0xA4 && d.op != 0xAC && d.op != 0xBA) immsz = 1;
    } else {
        if (Invalid64(o)) return false;
        d.map = 0;
        d.op = o;
        d.modrm = HasModrm0(o);
        if (o == 0x8F && more(1) && ((p[i] >> 3) & 7) != 0) return false; // XOP
        const int z = d.o16 ? 2 : 4;
        if (o < 0x40 && (o & 7) == 4) immsz = 1;
        else if (o < 0x40 && (o & 7) == 5) immsz = z;
        else if (o >= 0x70 && o <= 0x7F) immsz = 1;
        else if (o >= 0xB0 && o <= 0xB7) immsz = 1;
        else if (o >= 0xB8 && o <= 0xBF) immsz = (d.rex & 8) ? 8 : z;
        else if (o >= 0xE0 && o <= 0xE7) immsz = 1;
        else if (o >= 0xA0 && o <= 0xA3) immsz = d.a32 ? 4 : 8;
        else {
            switch (o) {
                case 0x68: case 0x69: case 0x81: case 0xA9: case 0xC7: immsz = z; break;
                case 0x6A: case 0x6B: case 0x80: case 0x83: case 0xA8: case 0xC0: case 0xC1: case 0xC6: case 0xCD: case 0xEB:
                    immsz = 1; break;
                case 0xC2: case 0xCA: immsz = 2; break;
                case 0xC8: immsz = 2; imm_extra_byte = true; break;
                case 0xE8: case 0xE9: immsz = 4; break;
                default: break;
            }
        }
    }
    if (d.modrm) {
        if (!more(1)) return false;
        const uint8_t m = p[i++];
        d.mod = m >> 6;
        d.reg = ((m >> 3) & 7) | ((d.rex & 4) ? 8 : 0);
        const int rml = m & 7;
        if (d.mod == 3) {
            d.rm = rml | ((d.rex & 1) ? 8 : 0);
        } else {
            if (rml == 4) {
                if (!more(1)) return false;
                const uint8_t sib = p[i++];
                d.scale = sib >> 6;
                const int idx = ((sib >> 3) & 7) | ((d.rex & 2) ? 8 : 0);
                d.index = idx == 4 ? -1 : idx;
                const int bl = sib & 7;
                if (bl == 5 && d.mod == 0) {
                    d.base = -1;
                    if (!more(4)) return false;
                    int32_t v;
                    std::memcpy(&v, p + i, 4);
                    d.disp = v;
                    i += 4;
                } else {
                    d.base = bl | ((d.rex & 1) ? 8 : 0);
                }
            } else if (rml == 5 && d.mod == 0) {
                d.riprel = true;
                if (!more(4)) return false;
                int32_t v;
                std::memcpy(&v, p + i, 4);
                d.disp = v;
                i += 4;
            } else {
                d.base = rml | ((d.rex & 1) ? 8 : 0);
            }
            if (d.mod == 1) {
                if (!more(1)) return false;
                d.disp = static_cast<int8_t>(p[i++]);
            } else if (d.mod == 2) {
                if (!more(4)) return false;
                int32_t v;
                std::memcpy(&v, p + i, 4);
                d.disp = v;
                i += 4;
            }
        }
        if (d.map == 0 && (d.op == 0xF6 || d.op == 0xF7) && (d.reg & 7) < 2) immsz = d.op == 0xF6 ? 1 : (d.o16 ? 2 : 4);
    }
    if (immsz) {
        if (!more(static_cast<size_t>(immsz))) return false;
        uint64_t v = 0;
        std::memcpy(&v, p + i, static_cast<size_t>(immsz));
        i += static_cast<size_t>(immsz);
        if (immsz < 8) {
            const int sh = 64 - 8 * immsz;
            d.imm = static_cast<int64_t>(v << sh) >> sh;
        } else {
            d.imm = static_cast<int64_t>(v);
        }
        d.immsz = immsz;
    }
    if (imm_extra_byte) {
        if (!more(1)) return false;
        ++i;
    }
    d.len = static_cast<int>(i);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Control-flow classification.
enum class Flow { Normal, Jcc, Jmp, Call, CallInd, JmpInd, Ret, Exit, Loop };

Flow Classify(const Insn& d, uint64_t& target) {
    target = 0;
    if (d.len == 0) return Flow::Exit;
    if (d.map == 0) {
        const uint8_t o = d.op;
        if (o >= 0x70 && o <= 0x7F) { target = d.Next() + d.imm; return Flow::Jcc; }
        if (o >= 0xE0 && o <= 0xE3) { target = d.Next() + d.imm; return Flow::Loop; }
        switch (o) {
            case 0xEB: case 0xE9: target = d.Next() + d.imm; return Flow::Jmp;
            case 0xE8: target = d.Next() + d.imm; return Flow::Call;
            case 0xC2: case 0xC3: return Flow::Ret;
            case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCF: case 0xF4: return Flow::Exit;
            case 0xFF:
                switch (d.reg & 7) {
                    case 2: return Flow::CallInd;
                    case 4: return Flow::JmpInd;
                    case 3: case 5: case 7: return Flow::Exit;
                    default: break;
                }
                break;
            default: break;
        }
        return Flow::Normal;
    }
    if (d.map == 1) {
        if (d.op >= 0x80 && d.op <= 0x8F) { target = d.Next() + d.imm; return Flow::Jcc; }
        if (d.op == 0x0B || d.op == 0xB9 || d.op == 0xFF || d.op == 0x07 || d.op == 0x35 || d.op == 0x34) return Flow::Exit; // ud2 ud1 ud0 sysret sysexit sysenter
    }
    return Flow::Normal;
}

// ---------------------------------------------------------------------------------------------
// Roots and function decoding.
struct Roots {
    std::map<uint64_t, uint64_t> range; // entry -> end (pdata end, or 0 = up to the next root)
    std::set<uint64_t> pdata;           // entries that came from .pdata
    std::set<uint64_t> relocs;          // ... from DIR64 relocation targets (use_relocs)
    std::set<uint64_t> calls;           // ... from call rel32 targets (follow_calls)
    std::set<uint64_t> leas;            // ... from RIP-relative lea targets (follow_lea_targets)
    // Places inside a root that another one jumps to. The compiler splits a function into several .pdata chunks, and each is
    // translated as a function of its own: such a jump stays in the same guest frame, so it is not a tail call.
    std::map<uint64_t, std::set<uint64_t>> entered;

    // The root that holds va past its start; 0 if none is known to.
    uint64_t Holder(uint64_t va) const {
        auto it = range.upper_bound(va);
        if (it == range.begin()) return 0;
        --it;
        return it->first != va && it->second && va < it->second ? it->first : 0;
    }
    uint64_t EnteredHolder(uint64_t va) const { // only once `entered` has it: then its holder has a label there
        const uint64_t h = Holder(va);
        const auto it = h ? entered.find(h) : entered.end();
        return it != entered.end() && it->second.count(va) ? h : 0;
    }

    uint64_t EndOf(uint64_t entry) const {
        auto it = range.find(entry);
        if (it == range.end()) return entry;
        if (it->second) return it->second;
        auto nx = std::next(it);
        return nx == range.end() ? ~0ull : nx->first;
    }
    bool IsRoot(uint64_t va) const { return range.count(va) != 0; }
};

const char* RejectAsCode(const Image& img, uint64_t va);

struct FnCode {
    uint64_t entry = 0, end = 0;
    std::map<uint64_t, Insn> insns;
    std::set<uint64_t> leaders;
    std::set<uint64_t> back_targets;   // targets of backward branches (resume after a budget exit)
    std::set<uint64_t> resume;         // registered entries
    std::vector<uint64_t> calls;       // call rel32 targets
    std::map<uint64_t, std::set<uint64_t>> switches; // indirect jump -> its case targets (also those in other chunks)
    std::set<uint64_t> out;            // jump and case targets outside this function
    std::vector<uint64_t> lea_targets; // `lea reg, [rip+x]` into code outside this function (function pointers)
    bool ok = false;
};

// Case targets of the switch that ends in `jmp reg` at `at` (the code before it is already in f.insns):
//     cmp i, N ; ja default ; [movzx i, byte [B + i + bytes]] ; mov(sxd) r, dword [B + i*4 + table] ; add r, B ; jmp r
// B comes from a `lea B, [rip+x]`: the image base for MSVC, the table itself for clang and gcc. Empty when any part is
// missing or an entry is not code: that jump keeps going through the executor. The compiler may cut the function between the
// `ja` and the jump (a .pdata chunk that starts where a register is saved): `f` is then the code from the chunk before.
std::set<uint64_t> SwitchTargetsIn(const Image& img, const FnCode& f, uint64_t at) {
    constexpr int kBack = 24;
    constexpr uint64_t kMaxCases = 1024;
    const auto jmp = f.insns.find(at);
    if (jmp == f.insns.end() || jmp->second.Mem()) return {};
    const Insn *load = nullptr, *bytes = nullptr;
    uint64_t count = 0;
    int mask_reg = -1; // register whose `and` bounds the switch when there is no `ja` (`switch (x & 7)`)
    auto it = jmp;
    for (int k = 0; k < kBack && it != f.insns.begin() && !count; ++k) {
        --it;
        const Insn& d = it->second;
        const bool indexed = d.Mem() && d.base >= 0 && d.index >= 0 && !d.a32 && d.seg < 0;
        if (!load) {
            if (d.map == 0 && (d.op == 0x8B || d.op == 0x63) && indexed && d.scale == 2) load = &d;
        } else if (!bytes && d.map == 1 && d.op == 0xB6 && indexed && d.scale == 0 && (d.reg == load->index)) {
            bytes = &d;
        } else if (d.map == 0 && (d.op == 0x83 || d.op == 0x81) && (d.reg & 7) == 4 && !d.Mem() && !d.o16 && d.rm == (bytes ? bytes->index : load->index) &&
                   d.imm > 0 && static_cast<uint64_t>(d.imm) < kMaxCases && (d.imm & (d.imm + 1)) == 0 && mask_reg < 0) {
            mask_reg = d.rm;
            count = static_cast<uint64_t>(d.imm) + 1;
        } else if ((d.map == 0 && d.op == 0x77) || (d.map == 1 && d.op == 0x87)) {
            if (it == f.insns.begin()) return {};
            const Insn& c = std::prev(it)->second;
            const bool cmp = c.map == 0 && (((c.op == 0x83 || c.op == 0x81) && (c.reg & 7) == 7) || c.op == 0x3D);
            if (!cmp || c.imm < 0 || static_cast<uint64_t>(c.imm) >= kMaxCases) return {};
            count = static_cast<uint64_t>(c.imm) + 1;
        }
    }
    if (!count) return {};
    const auto lea_of = [&](const Insn& use, int reg, uint64_t& v) { // nearest `lea reg, [rip+x]` before the use
        for (auto p = f.insns.lower_bound(use.va); p != f.insns.begin();) {
            --p;
            const Insn& d = p->second;
            if (d.map == 0 && d.op == 0x8D && d.riprel && d.reg == reg && d.W()) { v = d.Next() + static_cast<uint64_t>(d.disp); return true; }
        }
        return false;
    };
    size_t avail = 0;
    if (bytes) { // two-level table: the byte table gives the entry number
        uint64_t b = 0;
        const bool swap = !lea_of(*bytes, bytes->base, b);
        if (swap && !lea_of(*bytes, bytes->index, b)) return {};
        const uint8_t* p = img.At(b + static_cast<uint64_t>(bytes->disp), avail);
        if (!p || avail < count) return {};
        count = static_cast<uint64_t>(*std::max_element(p, p + count)) + 1;
    }
    uint64_t base = 0;
    if (!lea_of(*load, load->base, base)) return {};
    const uint8_t* p = img.At(base + static_cast<uint64_t>(load->disp), avail);
    if (!p || avail < 4 * count) return {};
    std::set<uint64_t> out;
    for (uint64_t i = 0; i < count; ++i) {
        int32_t e;
        std::memcpy(&e, p + 4 * i, 4);
        const uint64_t t = base + static_cast<uint64_t>(static_cast<int64_t>(e));
        if (!img.IsCode(t)) return {};
        out.insert(t);
    }
    return out;
}

// The same jump when its bound or its base is out of sight (compared far above, or in another chunk): an MSVC table is made of
// image offsets and lies in the code section next to its function, so it is read while its entries are code near the jump.
// It may take in entries of the table that follows. That is harmless: a case only says where native code can be entered,
// the jump compares the address it really computed, and each case is translated from the bytes at its own address.
std::set<uint64_t> SwitchTargetsNear(const Image& img, const FnCode& f, uint64_t at) {
    constexpr uint64_t kNear = 0x8000;
    constexpr size_t kMaxCases = 256;
    auto it = f.insns.find(at);
    if (it == f.insns.end() || it->second.Mem()) return {};
    const int target = it->second.rm;
    const Insn* add = nullptr;
    for (int k = 0; k < 8 && it != f.insns.begin(); ++k) {
        --it;
        const Insn& d = it->second;
        if (!add) { // add target, base
            if (d.map == 0 && (d.op == 0x03 || d.op == 0x01) && !d.Mem() && d.W() && (d.op == 0x03 ? d.reg : d.rm) == target) add = &d;
            continue;
        }
        if (d.map != 0 || (d.op != 0x8B && d.op != 0x63) || !d.Mem() || d.reg != target || d.base < 0 || d.index < 0 || d.scale != 2 || d.a32 || d.seg >= 0) continue;
        if (d.base != (add->op == 0x03 ? add->rm : add->reg)) return {};
        const uint64_t table = img.Base() + static_cast<uint64_t>(d.disp);
        if (d.disp <= 0 || (table - at + kNear) >= 2 * kNear) return {};
        std::set<uint64_t> out;
        for (size_t i = 0; i < kMaxCases; ++i) {
            size_t avail = 0;
            const uint8_t* p = img.At(table + 4 * i, avail);
            if (!p || avail < 4) break;
            uint32_t e = 0;
            std::memcpy(&e, p, 4);
            const uint64_t t = img.Base() + e;
            if (t - at + kNear >= 2 * kNear || !img.IsCode(t) || RejectAsCode(img, t)) break;
            out.insert(t);
        }
        return out;
    }
    return {};
}

std::set<uint64_t> SwitchTargets(const Image& img, const Roots& roots, const FnCode& f, uint64_t at) {
    std::set<uint64_t> out = SwitchTargetsIn(img, f, at);
    FnCode g;
    for (uint64_t start = f.entry; out.empty() && g.insns.size() < 8192;) {
        const auto it = roots.range.find(start);
        if (it == roots.range.end() || it == roots.range.begin()) break;
        const auto prev = std::prev(it);
        if (prev->second && prev->second != start) break; // not contiguous
        if (g.insns.empty()) g.insns.insert(f.insns.begin(), f.insns.upper_bound(at));
        uint64_t a = prev->first;
        while (a < start) { // straight through: data between the instructions only costs the prediction
            size_t avail = 0;
            const uint8_t* p = img.At(a, avail);
            Insn d;
            if (!p || !Decode(p, avail, a, d) || !d.len) return SwitchTargetsNear(img, f, at);
            g.insns[a] = d;
            a = d.Next();
        }
        if (a != start) break;
        start = prev->first;
        out = SwitchTargetsIn(img, g, at);
    }
    return out.empty() ? SwitchTargetsNear(img, f, at) : out;
}

bool DecodeFunctionWith(const Image& img, const Roots& roots, uint64_t entry, size_t max_insns, bool switches, FnCode& f) {
    f = FnCode{};
    f.entry = entry;
    f.end = roots.EndOf(entry);
    auto in_fn = [&](uint64_t t) { return t >= entry && t < f.end && img.IsCode(t) && (t == entry || !roots.IsRoot(t)); };
    std::vector<uint64_t> work{entry};
    f.leaders.insert(entry);
    f.resume.insert(entry);
    if (const auto in = roots.entered.find(entry); in != roots.entered.end()) {
        for (uint64_t t : in->second) {
            f.leaders.insert(t);
            f.resume.insert(t);
            work.push_back(t);
        }
    }
    while (!work.empty()) {
        uint64_t a = work.back();
        work.pop_back();
        for (;;) {
            if (f.insns.count(a)) break;
            // Starts inside an instruction already decoded: overlapping code, not translated.
            auto after = f.insns.lower_bound(a);
            if (after != f.insns.begin()) {
                auto prev = std::prev(after);
                if (prev->second.len && prev->second.Next() > a) return false;
            }
            size_t avail = 0;
            const uint8_t* p = img.At(a, avail);
            Insn d;
            if (!p || !Decode(p, avail, a, d)) {
                d = Insn{};
                d.va = a;
                d.len = 0;
            }
            if (d.len && after != f.insns.end() && d.Next() > after->first) return false;
            if (d.len && d.map == 0 && d.op == 0x8D && d.riprel) {
                const uint64_t t = d.Next() + static_cast<uint64_t>(d.disp);
                if ((t < entry || t >= f.end) && img.IsCode(t)) f.lea_targets.push_back(t);
            }
            f.insns[a] = d;
            if (f.insns.size() > max_insns) return false;
            uint64_t t = 0;
            const Flow fl = Classify(d, t);
            bool stop = false;
            switch (fl) {
                case Flow::Jcc: case Flow::Loop:
                    if (in_fn(t)) {
                        f.leaders.insert(t);
                        work.push_back(t);
                        if (t <= a) { f.back_targets.insert(t); f.resume.insert(t); }
                    } else f.out.insert(t);
                    f.leaders.insert(d.Next());
                    break;
                case Flow::Jmp:
                    if (in_fn(t)) {
                        f.leaders.insert(t);
                        work.push_back(t);
                        if (t <= a) { f.back_targets.insert(t); f.resume.insert(t); }
                    } else {
                        f.out.insert(t);
                        if (img.IsCode(t)) f.lea_targets.push_back(t); // a tail call: judged like a function pointer
                    }
                    stop = true;
                    break;
                case Flow::Call:
                    if (img.IsCode(t)) f.calls.push_back(t);
                    f.leaders.insert(d.Next());
                    f.resume.insert(d.Next());
                    break;
                case Flow::CallInd:
                    f.leaders.insert(d.Next());
                    f.resume.insert(d.Next());
                    break;
                case Flow::JmpInd:
                    if (switches) {
                        for (uint64_t c : SwitchTargets(img, roots, f, a)) {
                            f.switches[a].insert(c);
                            if (!in_fn(c)) { // a case in another chunk of a split function
                                f.out.insert(c);
                                continue;
                            }
                            f.leaders.insert(c);
                            work.push_back(c);
                        }
                    }
                    stop = true;
                    break;
                case Flow::Ret: case Flow::Exit:
                    stop = true;
                    break;
                case Flow::Normal:
                    break;
            }
            if (stop) break;
            const uint64_t n = d.Next();
            if (!in_fn(n) || n == entry) {
                f.insns[a].fall_tail = true;
                f.out.insert(n);
                break;
            }
            a = n;
        }
    }
    // Branch targets that never became instruction starts stay external (checked at emission).
    for (auto it = f.leaders.begin(); it != f.leaders.end();) {
        if (!f.insns.count(*it)) it = f.leaders.erase(it);
        else ++it;
    }
    // Budget segments: a budget check that fails exits to the interpreter at its own address, which runs up
    // to the scheduler event and comes back at the next entry. So entries are kept about every 32
    // instructions (in address order), reusing leaders where possible: at most a segment is interpreted per
    // event, not a whole loop body. Making every leader an entry did the same but each entry is a case of
    // the function's entry switch, and clang's time grows fast with them (one AoM function: 26 s against 6 s).
    {
        constexpr uint32_t kReuse = 24, kForce = 40;
        uint32_t run = 0;
        for (const auto& [va, d] : f.insns) {
            const bool leader = f.leaders.count(va) != 0;
            if (f.resume.count(va) && leader) {
                run = 0;
            } else if ((leader && run >= kReuse) || run >= kForce) {
                f.leaders.insert(va);
                f.resume.insert(va);
                run = 0;
            }
            ++run;
        }
    }
    f.ok = !f.insns.empty() && f.insns.begin()->second.len != 0;
    return f.ok;
}

// With the cases of its switches; without them when that does not decode (a table read wrong, or too many instructions).
bool DecodeFunction(const Image& img, const Roots& roots, uint64_t entry, size_t max_insns, FnCode& f) {
    return DecodeFunctionWith(img, roots, entry, max_insns, true, f) ||
           (!f.switches.empty() && DecodeFunctionWith(img, roots, entry, max_insns, false, f));
}

// ---------------------------------------------------------------------------------------------
// Emission.
std::string Hex(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llxull", static_cast<unsigned long long>(v));
    return b;
}
std::string HexName(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(v));
    return b;
}
std::string Reg(int r) { return "r" + std::to_string(r); }

const char* kCond[16] = {"of", "!of", "cf", "!cf", "zf", "!zf", "(cf||zf)", "!(cf||zf)",
                         "sf", "!sf", "pf", "!pf", "(sf!=of)", "(sf==of)", "(zf||sf!=of)", "(!zf&&sf==of)"};

struct Ctx {
    const Image& img;
    const Roots& roots;
    const std::unordered_map<uint64_t, uint32_t>& fn_index;
    X64LiftStats& st;
    std::set<uint64_t>& callees; // referenced F_ functions (declarations)
};

class FnEmitter {
public:
    FnEmitter(Ctx& c, const FnCode& f, std::string& out) : c_(c), f_(f), o_(out) {}

    void Emit() {
        const size_t start = o_.size();
        const std::string name = "F_" + HexName(f_.entry);
        o_ += "int " + name + "(X64State* __restrict sp) {\n  X64State& s = *sp;\n"
              "  if (__builtin_expect((uintptr_t)__builtin_frame_address(0) < s.host_stack_guard, 0)) return kX64ExitInterp;\n"
              "  uint32_t ic_ = 0; (void)ic_;\n  /*locals*/\n";
        // Nearly every entry is a call: the switch below costs some 30 instructions to find the entry among its cases.
        if (f_.leaders.count(f_.entry)) o_ += "  if (__builtin_expect(s.rip == " + Hex(f_.entry) + ", 1)) goto L_" + HexName(f_.entry) + ";\n";
        o_ += "  switch (s.rip) {\n";
        // Entry switch: only where the executor may enter (entry, call return sites, loop heads).
        for (uint64_t l : f_.resume) {
            if (f_.leaders.count(l)) o_ += "    case " + Hex(l) + ": goto L_" + HexName(l) + ";\n";
        }
        o_ += "    default: return kX64Exit;\n  }\n";
        // Step accounting (exact, like the interpreter): pend_ instructions ran since the last flush into
        // s.icount; each exit adds what ran before it (ic_), jumps and calls add theirs before leaving, and
        // every block (and the code after an interpreter step) first checks that it fits in the budget.
        for (const auto& [va, d] : f_.insns) {
            if (f_.leaders.count(va)) {
                CloseCheck();
                if (pend_) o_ += "  s.icount += " + std::to_string(pend_) + ";\n";
                pend_ = 0;
                last_ic_ = -1;
                o_ += "L_" + HexName(va) + ":\n";
                OpenCheck(va);
            } else if (reopen_) {
                OpenCheck(va);
            }
            reopen_ = false;
            ++kcount_;
            if (last_ic_ != static_cast<int64_t>(pend_)) {
                o_ += "  ic_ = " + std::to_string(pend_) + ";\n";
                last_ic_ = pend_;
            }
            EmitInsn(d);
            if (d.fall_tail) { Tail(d.Next(), d.va, pend_); o_ += "  /*end*/\n"; }
        }
        CloseCheck();
        o_ += "}\n";
        DeclarePointers(start);
        KeepRegisters(start);
    }

private:
    Ctx& c_;
    const FnCode& f_;
    std::string& o_;
    const Insn* d_ = nullptr;
    uint32_t pend_ = 0;          // instructions run since the last s.icount update
    int64_t last_ic_ = -1;       // value ic_ holds here (-1: unknown)
    size_t kpos_ = std::string::npos; // budget check whose instruction count is still open
    uint32_t kcount_ = 0;
    bool reopen_ = false;        // the next instruction starts a budget check (after an interpreter step)

    // "uint8_t* v = MX_P(a, n, w, rp);" -> "MX_PD(v, a, n, w, rp);" in this function's text (the emitters
    // build memory operands as expressions; the module only has the statement form).
    void DeclarePointers(size_t start) {
        static const std::string kDecl = "uint8_t* ";
        std::string out;
        out.reserve(o_.size() - start);
        size_t i = start, last = start;
        while ((i = o_.find(kDecl, i)) != std::string::npos) {
            size_t j = i + kDecl.size(), k = j;
            while (k < o_.size() && (std::isalnum(static_cast<unsigned char>(o_[k])) || o_[k] == '_')) ++k;
            size_t m = std::string::npos;
            if (o_.compare(k, 9, " = MX_PA(") == 0) m = k + 9;
            else if (o_.compare(k, 8, " = MX_P(") == 0) m = k + 8;
            if (m == std::string::npos) { i = k; continue; }
            out.append(o_, last, i - last);
            // Through rsp ("r4 ..." or a push's "ns_"): the window of the stack.
            const bool stack = o_.compare(m, 3, "ns_") == 0 || (o_.compare(m, 2, "r4") == 0 && !std::isdigit(static_cast<unsigned char>(o_[m + 2])));
            out += stack ? "MX_PDS(" : "MX_PD(";
            out.append(o_, j, k - j);
            out += ", ";
            last = i = m;
        }
        out.append(o_, last, std::string::npos);
        o_.replace(start, std::string::npos, out);
    }
    // Turns the guest registers of this function's text into locals. Bits: 0-15 r, 16-31 x (ymm low), 32-47 y (ymm high), 48 flags,
    // 49 the instruction count (n_).
    // Forward, the registers that may have changed since X64State was last right (what each exit writes back); backward, the ones
    // something still reads (what each reload needs; an exit reads what it writes back, so a register written on one path only is
    // loaded on the other). A write under a condition does not end the life of the old value.
    struct Ev {
        enum K : uint8_t { Read, Write, May, Exit, Spill, Load, Goto, Label, End, Vzero, Order } k;
        uint64_t m = 0;   // registers; Goto / Label: the address
        size_t pos = 0, len = 0;
        uint64_t d = 0;   // Exit, Spill: write back; Load: read
        bool f = false;   // Exit, Spill: pack the flags
        // Exit of a memory access (its text is at `at`): base register (16: a constant address), displacement, bytes.
        int base = -1;
        int64_t disp = 0;
        uint32_t n = 0;
        bool gpr = false; // moves a general register or memory operand, not a vector
        size_t at = 0;
        // Write: the register changed by a constant (adj), so its checked window goes on.
        bool by_const = false;
        // Filled by GroupChecks.
        int group = -1;
        int check = 0;    // 0 none, 1 here, 2 here if it is not known already
        bool aligned = false;
        int64_t from = 0; // the check's address, from the base
        uint64_t zero = 0; // Write, May, Load, Label: groups to forget
    };
    struct Group {
        int base = 0;
        int64_t lo = 0, hi = 0; // bytes covered, from the base (from the stack pointer of the entry for rsp)
        uint32_t align = 1;
        bool on = false;
    };
    static constexpr uint64_t kFl = 1ull << 48, kIc = 1ull << 49; // the flags; the instruction count
    static bool IdCh(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
    void ScanEvents(size_t body, std::vector<Ev>& ev) const {
        const std::string& t = o_;
        int depth = 0;                // braces inside the function body
        bool cond = false, at_start = true;
        std::vector<std::pair<int, bool>> open; // (depth, conditional) of the open conditional blocks
        struct Pending { uint64_t m; bool sure; bool by_const = false; int64_t adj = 0; };
        std::set<std::string> checked; // pointers that came from MX_PD(S): "<p>k" says whether the address is known to be aligned
        std::vector<Pending> pend;
        auto in_cond = [&] { return cond || !open.empty(); };
        auto num = [&](size_t& i) { uint64_t v = 0; while (std::isdigit(static_cast<unsigned char>(t[i]))) v = v * 10 + static_cast<uint64_t>(t[i++] - '0'); return v; };
        int paren = 0;
        for (size_t i = body; i < t.size();) {
            const char c = t[i];
            if (c == '/' && t[i + 1] == '*') {
                if (t.compare(i, 7, "/*end*/") == 0) ev.push_back({Ev::End, 0, i, 0});
                i = t.find("*/", i) + 2;
                continue;
            }
            if (c == '(') { ++paren; ++i; continue; }
            if (c == ')') { --paren; ++i; continue; }
            if (c == '{' && paren == 0) {
                ++depth;
                if (cond) { open.push_back({depth, true}); cond = false; }
                at_start = true; ++i;
                continue;
            }
            if (c == '}' && paren == 0) {
                if (!open.empty() && open.back().first == depth) open.pop_back();
                --depth; at_start = true; ++i;
                continue;
            }
            if (c == ';' && paren == 0) {
                for (const Pending& p : pend) {
                    ev.push_back({p.sure ? Ev::Write : Ev::May, p.m, i, 0});
                    ev.back().by_const = p.by_const;
                    ev.back().disp = p.adj;
                }
                pend.clear();
                cond = false; at_start = true; ++i;
                continue;
            }
            if (!IdCh(c)) { if (c != ' ' && c != '\n') at_start = false; ++i; continue; }
            if (std::isdigit(static_cast<unsigned char>(c))) { while (IdCh(t[i])) ++i; at_start = false; continue; }
            size_t e = i;
            while (IdCh(t[e])) ++e;
            const size_t n = e - i;
            const auto is = [&](const char* w) { return t.compare(i, n, w) == 0; };
            const bool first = at_start;
            at_start = false;
            if (is("if") || is("for") || is("while") || is("else") || is("switch")) { cond = true; i = e; continue; }
            if (is("case") || is("default")) { while (t[i] != ':') ++i; ++i; at_start = true; continue; }
            if (n > 2 && t[i] == 'L' && t[i + 1] == '_' && t[e] == ':') {
                ev.push_back({Ev::Label, std::strtoull(t.c_str() + i + 2, nullptr, 16), i, 0});
                i = e + 1; at_start = true;
                continue;
            }
            if (is("goto")) {
                ev.push_back({Ev::Goto, std::strtoull(t.c_str() + e + 3, nullptr, 16), i, 0});
                i = t.find(';', e);
                continue;
            }
            // Registers.
            uint64_t bit = 0;
            size_t after = e;
            bool call_write = false;
            if (c == 'r' && n <= 3 && n >= 2 && std::isdigit(static_cast<unsigned char>(t[i + 1]))) {
                size_t j = i + 1;
                const uint64_t v = num(j);
                if (j == e && v < 16) bit = 1ull << v;
            } else if (is("mx_xl") || is("mx_yl")) {
                size_t j = e + 4; // "(s, "
                const uint64_t v = num(j);
                ev.push_back({Ev::Read, 1ull << (v + (t[i + 3] == 'x' ? 16 : 32)), i, j + 1 - i});
                i = j + 1;
                continue;
            } else if (is("mx_xs") || is("mx_ys") || is("mx_xz")) {
                size_t j = e + 4;
                const uint64_t v = num(j);
                bit = t[i + 3] == 'y' ? 1ull << (v + 32) : t[i + 4] == 's' ? 1ull << (v + 16) : (1ull << (v + 16)) | (1ull << (v + 32));
                ev.push_back({Ev::Read, 0, i, j + 1 - i, bit});
                after = j + 1; // past "N,"
                ++paren;
                call_write = true;
            } else if (is("MXFA")) {
                // The flags of an operation: all six written by these, whatever they were before; the others keep or read some.
                size_t b = i;
                int q = 0;
                for (; b > body; --b) { if (t[b - 1] == ')') ++q; else if (t[b - 1] == '(' && q-- == 0) break; }
                size_t g = b - 1; // the '(' of the call; before it "mx_name<W>"
                size_t h = g;
                while (h > body && (IdCh(t[h - 1]) || t[h - 1] == '<' || t[h - 1] == '>')) --h;
                const std::string fn = t.substr(h, g - h);
                const bool all = fn.rfind("mx_logic<", 0) == 0 || fn.rfind("mx_neg<", 0) == 0 ||
                                 (fn.rfind("mx_alu<", 0) == 0 && t[b + 1] == ',' && t[b] != '2' && t[b] != '3');
                if (!all) ev.push_back({Ev::Read, kFl, i, 0});
                pend.push_back({kFl, all && !in_cond()});
                i = e;
                continue;
            } else if (n == 2 && t[i + 1] == 'f' && std::strchr("cpazso", c)) {
                size_t j = e;
                while (t[j] == ' ') ++j;
                if (t[j] == '=' && t[j + 1] != '=') pend.push_back({kFl, false});
                else ev.push_back({Ev::Read, kFl, i, 0});
                i = e;
                continue;
            } else if (is("MX_SPILL")) {
                ev.push_back({Ev::Spill, ~0ull, i, 11}); // "MX_SPILL();"
                i += 11; at_start = true;
                continue;
            } else if (is("MX_WBR")) { // the registers alone: the function called does not read the flags
                ev.push_back({Ev::Spill, ~kFl, i, 9});
                i += 9; at_start = true;
                continue;
            } else if (c == 's' && n == 1 && t.compare(e, 7, ".icount") == 0) {
                ev.push_back({Ev::Read, kIc, i, 8});
                size_t j = e + 7;
                while (t[j] == ' ') ++j;
                if (t[j] == '+' && t[j + 1] == '=') pend.push_back({kIc, first && !in_cond()});
                i = e + 7;
                continue;
            } else if (is("MX_LOAD")) {
                ev.push_back({Ev::Load, 0, i, 10});
                i += 10; at_start = true;
                continue;
            } else if (is("MX_X") || is("MX_XB") || is("MX_PD") || is("MX_PDS")) {
                // The operands are read before the exit; none of them writes. Here only the place: the registers in it follow.
                const bool mem = is("MX_PD") || is("MX_PDS");
                const size_t at = i;
                ev.push_back({Ev::Exit, is("MX_X") && (t.find("kX64ExitInterp", e) > t.find(')', e) || t.find("/*flags*/", e) < t.find(')', e)) ? kFl : 0, e + 1, 0});
                if (mem) {
                    Ev& x = ev.back();
                    x.at = at;
                    size_t j = t.find(", ", e);
                    checked.insert(t.substr(e + 1, j - e - 1));
                    const size_t ea = j + 2;
                    int q = 0;
                    for (j = ea; t[j] != ',' || q; ++j) q += t[j] == '(' ? 1 : t[j] == ')' ? -1 : 0;
                    ParseEa(t.substr(ea, j - ea), x);
                    x.n = static_cast<uint32_t>(std::strtoul(t.c_str() + j + 2, nullptr, 10));
                    x.gpr = t.substr(at, t.find('\n', at) - at).find("mx_x") == std::string::npos;
                }
                i = e;
                // MX_X and MX_XB are whole statements with no ';'.
                if (t[e - 1] == 'X' || t[e - 1] == 'B') {
                    int q = 0;
                    size_t j = e;
                    do { if (t[j] == '(') ++q; else if (t[j] == ')') --q; ++j; } while (q);
                    i = j; cond = false; at_start = true;
                }
                continue;
            } else if (is("uint8_t") && t[e] == '*' && t[e + 1] == ' ') { // a pointer from elsewhere
                size_t j = e + 2;
                while (IdCh(t[j])) ++j;
                checked.erase(t.substr(e + 2, j - e - 2));
                i = e;
                continue;
            } else if (n >= 5 && (t.compare(i, 5, "mx_ld") == 0 || t.compare(i, 5, "mx_st") == 0 || is("mx_vl") || is("mx_vs"))) {
                size_t j = e + 1;
                while (IdCh(t[j])) ++j;
                const std::string ptr = t.substr(e + 1, j - e - 1);
                ev.push_back({Ev::Order, checked.count(ptr) && t[j] != '[' ? 1u : 0u, e + 1, 0});
                i = e;
                continue;
            } else if (is("mx_vzu") || is("mx_vza")) {
                ev.push_back({Ev::Vzero, (0xFFFFull << 32) | (c == 'm' && t[i + 5] == 'a' ? 0xFFFFull << 16 : 0), i, n + 4}); // "(s);"
                i += n + 4; at_start = true;
                continue;
            }
            if (!bit) { i = e; continue; }
            if (call_write) { pend.push_back({bit, first && !in_cond()}); i = after; continue; }
            size_t j = after;
            while (t[j] == ' ') ++j;
            const bool rmw = (t[j] == '+' || t[j] == '-') && t[j + 1] == '=';
            const bool write = rmw || (t[j] == '=' && t[j + 1] != '=');
            if (!write || rmw) ev.push_back({Ev::Read, bit, i, 0});
            if (write) {
                Pending w{bit, first && !in_cond()};
                if (w.sure) w.by_const = ByConst(bit, rmw, t.substr(j, t.find(';', j) - j), w.adj);
                pend.push_back(w);
            }
            i = after;
        }
    }
    // "r3 + 0x10ull", "r3", "0x145...ull", and "ns_" (r4 - 8, a push): base and displacement.
    static void ParseEa(const std::string& ea, Ev& x) {
        const char* c = ea.c_str();
        char* end = nullptr;
        if (ea == "ns_") { x.base = 4; x.disp = -8; return; }
        if (c[0] == '0') {
            x.disp = static_cast<int64_t>(std::strtoull(c, &end, 0));
            if (std::strcmp(end, "ull") == 0) x.base = 16;
            return;
        }
        if (c[0] != 'r' || !std::isdigit(static_cast<unsigned char>(c[1]))) return;
        const long b = std::strtol(c + 1, &end, 10);
        if (*end == 0) { x.base = static_cast<int>(b); return; }
        if (std::strncmp(end, " + 0x", 5) != 0) return;
        x.disp = static_cast<int64_t>(std::strtoull(end + 3, &end, 0));
        if (std::strcmp(end, "ull") == 0) x.base = static_cast<int>(b);
    }
    // rsp moved by a constant: "= ns_", "+= 8", "= (r4 + 0x28ull)".
    static bool ByConst(uint64_t bit, bool rmw, const std::string& rhs, int64_t& adj) {
        if (bit != 1ull << 4) return false;
        const char* c = rhs.c_str();
        char* end = nullptr;
        if (rhs == "= ns_") adj = -8;
        else if (rmw && rhs[0] == '+') { adj = static_cast<int64_t>(std::strtoull(c + 2, &end, 0)); if (*end && std::strcmp(end, "ull")) return false; }
        else if (rhs.rfind("= (r4 + 0x", 0) == 0) { adj = static_cast<int64_t>(std::strtoull(c + 8, &end, 0)); if (std::strcmp(end, "ull)")) return false; }
        else return false;
        return (adj & 7) == 0;
    }
    // One window check for many accesses. The accesses of this function through one register, or to constant addresses, that lie
    // close together make a group; the first one checks all its bytes and keeps the window's delta (d<g>, 0: not known), and the
    // rest only add it, until the register or a call may have changed something. Windows cannot change in between: other threads
    // wait for this one to leave translated code before they drop any (StopNative), and the translate hook leaves if they did.
    // The group's alignment is checked with it, so its ordered accesses need no test of their own.
    void GroupChecks(std::vector<Ev>& ev, std::vector<Group>& groups) const {
        // The stack pointer at each point, from the entry's. Where two paths differ the group is forgotten.
        std::unordered_map<uint64_t, int64_t> sp;
        std::set<uint64_t> differ;
        int64_t f = 0;
        for (Ev& e : ev) {
            if (e.k == Ev::Write && e.by_const) f += e.disp;
            else if (e.k == Ev::Goto) { auto [at, fresh] = sp.emplace(e.m, f); if (!fresh && at->second != f) differ.insert(e.m); }
            else if (e.k == Ev::Label) { auto [at, fresh] = sp.emplace(e.m, f); if (!fresh && at->second != f) { differ.insert(e.m); f = at->second; } }
            else if (e.k == Ev::Exit && e.base == 4) e.disp += f;
            if (e.k == Ev::Exit) e.from = f;
        }
        // Clusters: the most accesses inside kSpan bytes; a second one for constant addresses.
        for (int b = 0; b <= 17; ++b) {
            const int base = std::min(b, 16);
            const int64_t span = base == 4 ? 8192 : base == 16 ? 65536 : 2048;
            std::vector<std::pair<int64_t, int64_t>> at;
            for (const Ev& e : ev) if (e.k == Ev::Exit && e.base == base && e.group < 0) at.push_back({e.disp, e.disp + e.n});
            if (at.size() < 2) continue;
            std::sort(at.begin(), at.end());
            size_t best = 0, from = 0;
            for (size_t i = 0, j = 0; i < at.size(); ++i) {
                while (at[i].second - at[j].first > span) ++j;
                if (i - j + 1 > best) best = i - j + 1, from = j;
            }
            if (best < 2) continue;
            Group g;
            g.base = base;
            g.lo = at[from].first;
            for (size_t i = from; i < from + best; ++i) g.hi = i == from ? at[i].second : std::max(g.hi, at[i].second);
            if (base == 4) g.align = 8;
            const int id = static_cast<int>(groups.size());
            for (Ev& e : ev) {
                if (e.k != Ev::Exit || e.base != base || e.group >= 0 || e.disp < g.lo || e.disp + e.n > g.hi) continue;
                e.group = id;
                const uint32_t a = std::min(e.n, 8u);
                if (base < 16 && e.disp % a == 0 && (a <= 4 || e.gpr)) g.align = std::max(g.align, a);
            }
            for (Ev& e : ev) {
                if (e.k != Ev::Exit || e.group != id) continue;
                const uint32_t a = std::min(e.n, 8u);
                e.aligned = e.disp % a == 0 && (base == 16 || g.align >= a);
            }
            g.on = true;
            groups.push_back(g);
        }
        // Where each one may and must have been checked already. A group nobody reuses is given up.
        for (int round = 0; round < 2; ++round) {
            std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> in; // may, must
            std::vector<uint32_t> again(groups.size(), 0);
            for (bool more = true; more;) {
                more = false;
                std::fill(again.begin(), again.end(), 0);
                uint64_t may = 0, must = 0;
                bool falls = false;
                const auto merge = [&](uint64_t l) {
                    auto [at, fresh] = in.emplace(l, std::make_pair(may, must));
                    if (fresh) { more = true; return; }
                    auto& [a, u] = at->second;
                    if ((may & ~a) || (u & ~must)) { a |= may; u &= must; more = true; }
                };
                for (Ev& e : ev) {
                    switch (e.k) {
                        case Ev::Write: case Ev::May:
                            e.zero = 0;
                            if (!e.by_const && e.m <= 0xFFFF) for (size_t g = 0; g < groups.size(); ++g) if (groups[g].on && groups[g].base < 16 && (e.m >> groups[g].base & 1)) e.zero |= 1ull << g;
                            may &= ~e.zero; must &= ~e.zero;
                            break;
                        case Ev::Load:
                            e.zero = 0;
                            for (size_t g = 0; g < groups.size(); ++g) if (groups[g].on) e.zero |= 1ull << g;
                            may = must = 0;
                            break;
                        case Ev::Goto: merge(e.m); break;
                        case Ev::Label: {
                            if (falls) merge(e.m);
                            falls = true;
                            const auto at = in.find(e.m);
                            may = at == in.end() ? 0 : at->second.first;
                            must = at == in.end() || f_.resume.count(e.m) ? 0 : at->second.second;
                            e.zero = 0;
                            if (differ.count(e.m)) for (size_t g = 0; g < groups.size(); ++g) if (groups[g].on && groups[g].base == 4) e.zero |= 1ull << g;
                            may &= ~e.zero; must &= ~e.zero;
                            break;
                        }
                        case Ev::End: falls = false; may = must = 0; break;
                        case Ev::Exit: {
                            if (e.group < 0 || !groups[static_cast<size_t>(e.group)].on) break;
                            const uint64_t g = 1ull << e.group;
                            e.check = !(may & g) ? 1 : !(must & g) ? 2 : 0;
                            if (may & g) ++again[static_cast<size_t>(e.group)];
                            may |= g; must |= g;
                            break;
                        }
                        default: break;
                    }
                }
            }
            if (round == 0) for (size_t g = 0; g < groups.size(); ++g) groups[g].on = again[g] != 0;
        }
        for (Ev& e : ev) if (e.k == Ev::Exit && e.group >= 0 && !groups[static_cast<size_t>(e.group)].on) e.group = -1;
    }
    static std::string Moves(uint64_t m, bool store) {
        static const char* const kS[3] = {"G", "GX", "GY"};
        static const char* const kL[3] = {"R", "RX", "RY"};
        std::string s;
        if (m & kIc) s += store ? "GN " : "RN ";
        for (int b = 0; b < 48; ++b) if (m >> b & 1) s += (store ? kS : kL)[b / 16] + std::to_string(b % 16) + " ";
        return s;
    }
    static std::string Deltas(const std::vector<Group>& groups) {
        std::string s;
        for (size_t g = 0; g < groups.size(); ++g) if (groups[g].on) s += (s.empty() ? " uint64_t d" : ", d") + std::to_string(g) + " = 0";
        return s.empty() ? s : s + ";";
    }
    void KeepRegisters(size_t start) {
        const size_t body = o_.find("    default: return kX64Exit;\n  }\n", start) + 34;
        std::vector<Ev> ev;
        ScanEvents(body, ev);
        std::unordered_map<uint64_t, uint64_t> dirty, live; // at each label
        uint64_t used = 0;
        for (const Ev& e : ev) if (e.k <= Ev::May) used |= e.m | e.d;
        for (bool more = true; more;) {
            more = false;
            uint64_t d = 0;
            bool falls = false;
            for (Ev& e : ev) {
                switch (e.k) {
                    case Ev::Write: case Ev::May: d |= e.m; break;
                    case Ev::Vzero: d &= ~e.m; break;
                    case Ev::Exit: e.d = d; break;
                    case Ev::Spill: e.d = d & e.m; break;
                    case Ev::Load: d = 0; break;
                    case Ev::Goto: { uint64_t& to = dirty[e.m]; if (d & ~to) { to |= d; more = true; } break; }
                    case Ev::Label: { uint64_t& in = dirty[e.m]; if (falls) in |= d; d = in; falls = true; break; }
                    case Ev::End: falls = false; d = 0; break;
                    default: break;
                }
            }
        }
        for (bool more = true; more;) {
            more = false;
            uint64_t l = 0;
            for (size_t k = ev.size(); k-- > 0;) {
                Ev& e = ev[k];
                switch (e.k) {
                    case Ev::Read: l |= e.m; break;
                    case Ev::Write: l &= ~e.m; break;
                    // An exit goes on in the interpreter: it packs the flags only if something reads them before they change.
                    case Ev::Exit: e.f = (e.d & kFl) && ((l | e.m) & kFl); l |= e.d & ~(e.f ? 0 : kFl); break;
                    case Ev::Spill: e.f = (e.d & kFl) != 0; l |= e.d; break;
                    case Ev::Vzero: l &= ~e.m; break;
                    case Ev::Load: e.d = l & ~kFl; e.f = (l & kFl) != 0; l = 0; break;
                    case Ev::Goto: l |= live[e.m]; break;
                    case Ev::Label: { uint64_t& in = live[e.m]; if (l & ~in) { in |= l; more = true; } break; }
                    case Ev::End: l = 0; break;
                    default: break;
                }
            }
        }
        std::vector<Group> groups;
        GroupChecks(ev, groups);
        const auto forget = [](uint64_t z, const char* sep) {
            std::string s;
            for (int g = 0; g < 64; ++g) if (z >> g & 1) s += sep + std::string("d") + std::to_string(g) + " = 0";
            return s;
        };
        std::string out;
        out.reserve(o_.size() - body + ev.size() * 8);
        size_t last = body;
        for (const Ev& e : ev) {
            if (e.k == Ev::Read && !e.len) continue;
            if (e.k == Ev::Goto || e.k == Ev::End || ((e.k == Ev::Write || e.k == Ev::May || e.k == Ev::Label) && !e.zero)) continue;
            if (e.k == Ev::Write || e.k == Ev::May) { // before the ';': the write may be the branch of an if with an else
                out.append(o_, last, e.pos - last);
                last = e.pos;
                out += forget(e.zero, ", ");
                continue;
            }
            if (e.k == Ev::Label) {
                const size_t colon = o_.find(':', e.pos) + 1;
                out.append(o_, last, colon - last);
                last = colon;
                out += forget(e.zero, "; ").substr(1) + ";";
                continue;
            }
            if (e.k == Ev::Order) {
                out.append(o_, last, e.pos - last);
                last = e.pos;
                if (e.m) { size_t j = e.pos; while (IdCh(o_[j])) ++j; out.append(o_, e.pos, j - e.pos); out += "k, "; }
                else out += "0, ";
                continue;
            }
            if (e.k == Ev::Exit && e.n) {
                out.append(o_, last, e.at - last);
                last = e.pos;
                if (e.group < 0) {
                    out += o_.substr(e.at, e.pos - e.at);
                } else {
                    const Group& g = groups[static_cast<size_t>(e.group)];
                    const std::string d = "d" + std::to_string(e.group), b = g.base < 16 ? Reg(g.base) : "";
                    const int64_t off = g.lo - (g.base == 4 ? e.from : 0);
                    const std::string a = b.empty() ? Hex(static_cast<uint64_t>(off)) : b + " + " + Hex(static_cast<uint64_t>(off));
                    if (e.check) out += std::string(e.check == 1 ? "MX_CK(" : "MX_CM(") + d + ", " + a + ", " + std::to_string(g.hi - g.lo) + ", " +
                                        (b.empty() || g.align == 1 ? "1" : "(" + b + " & " + std::to_string(g.align - 1) + ") == 0") + ", " + (g.base == 4 ? "s.stk" : "mx_slot(s, a_)") + ") ";
                    out += "MX_PG(" + d + ", " + (e.aligned ? "1" : "0") + ", " + (g.base == 4 ? "mx_trs_slow" : "mx_tr_slow") + ", ";
                }
            }
            out.append(o_, last, e.pos - last);
            last = e.pos + e.len;
            const uint64_t regs = e.d & ~kFl;
            if (e.k == Ev::Exit) out += Moves(regs, true) + (e.f ? ", MX_RF, " : ", MX_RN, ");
            else if (e.k == Ev::Spill) out += Moves(regs, true) + (e.f ? "MX_SPILL();" : "");
            else if (e.k == Ev::Load) out += Moves(regs, false) + (e.f ? "MX_LOAD();" : "") + (e.zero ? forget(e.zero, "; ").substr(1) + ";" : "");
            else if (e.k == Ev::Vzero) {
                out += o_.substr(e.pos, e.len);
                for (int b = 16; b < 48; ++b) if ((e.m & used) >> b & 1) out += (b < 32 ? " x" : " y") + std::to_string(b % 16) + " = (mxq){0, 0};";
            } else if (!e.m) { // a write: mx_xs(s, N, -> mx_xw(xN,
                const int b = __builtin_ctzll(e.d);
                const std::string n = std::to_string(b % 16);
                out += (e.d >> 32 && b < 32) ? "mx_xzw(x" + n + ", y" + n + "," : (b < 32 ? "mx_xw(x" : "mx_xw(y") + n + ",";
            } else if (e.m == kIc) {
                out += "n_";
            } else {
                const int b = __builtin_ctzll(e.m);
                out += (b < 32 ? "x" : "y") + std::to_string(b % 16);
            }
        }
        out.append(o_, last, std::string::npos);
        o_.replace(body, std::string::npos, out);
        // Entry: the declarations, and what the entry (nearly every call) or, on the rare path, any resume point reads.
        uint64_t any = 0;
        for (uint64_t r : f_.resume) if (f_.leaders.count(r)) any |= live[r];
        std::string dr, dx;
        for (int b = 0; b < 48; ++b) if ((used | any) >> b & 1) (b < 16 ? dr : dx) += ((b < 16 ? dr : dx).empty() ? "" : ", ") + std::string(b < 16 ? "r" : b < 32 ? "x" : "y") + std::to_string(b % 16);
        const std::string decl = (dr.empty() ? "" : "uint64_t " + dr + "; ") + (dx.empty() ? "" : "mxq " + dx + "; ") + "bool cf, pf, af, zf, sf, of; uint64_t n_; MX_LOAD();" + Deltas(groups);
        const size_t sw = o_.find("  switch (s.rip) {\n", start);
        o_.insert(sw, "  " + Moves(any & ~kFl, false) + "\n");
        const size_t fast = o_.find(", 1)) goto L_", start);
        if (fast < sw) o_.insert(fast + 6, "{ " + Moves(live[f_.entry] & ~kFl, false)), o_.insert(o_.find(";\n", fast) + 1, " }");
        o_.replace(o_.find("/*locals*/", start), 10, decl);
    }
    void OpenCheck(uint64_t va) {
        o_ += "  if (__builtin_expect(s.icount + ";
        kpos_ = o_.size();
        o_ += "          > MX_BUDGET, 0)) MX_XB(" + Hex(va) + ")\n";
        kcount_ = 0;
    }
    void CloseCheck() {
        if (kpos_ == std::string::npos) return;
        const std::string n = std::to_string(kcount_);
        o_.replace(kpos_ + 10 - n.size(), n.size(), n);
        kpos_ = std::string::npos;
    }

    bool Rex() const { return d_->has_rex; }
    int Width8(bool byte_op) const { return byte_op ? 8 : d_->W() ? 64 : d_->o16 ? 16 : 32; }

    std::string Rd(int r, int w) const {
        if (w == 8 && !Rex() && r >= 4 && r < 8) return "((uint64_t)(uint8_t)(" + Reg(r - 4) + " >> 8))";
        switch (w) {
            case 8: return "((uint64_t)(uint8_t)" + Reg(r) + ")";
            case 16: return "((uint64_t)(uint16_t)" + Reg(r) + ")";
            case 32: return "((uint64_t)(uint32_t)" + Reg(r) + ")";
            default: return Reg(r);
        }
    }
    std::string Wr(int r, int w, const std::string& v) const {
        if (w == 8 && !Rex() && r >= 4 && r < 8) {
            const std::string R = Reg(r - 4);
            return R + " = (" + R + " & ~0xFF00ull) | ((uint64_t)(uint8_t)(" + v + ") << 8);";
        }
        const std::string R = Reg(r);
        switch (w) {
            case 8: return R + " = (" + R + " & ~0xFFull) | (uint64_t)(uint8_t)(" + v + ");";
            case 16: return R + " = (" + R + " & ~0xFFFFull) | (uint64_t)(uint16_t)(" + v + ");";
            case 32: return R + " = (uint64_t)(uint32_t)(" + v + ");";
            default: return R + " = (" + v + ");";
        }
    }
    std::string Ea(bool with_seg = true) const {
        const Insn& d = *d_;
        std::string e;
        if (d.riprel) {
            e = Hex(d.Next() + static_cast<uint64_t>(d.disp));
        } else {
            if (d.base >= 0) e = Reg(d.base);
            if (d.index >= 0) {
                if (!e.empty()) e += " + ";
                e += Reg(d.index);
                if (d.scale) e += " * " + std::to_string(1 << d.scale);
            }
            if (d.disp || e.empty()) {
                if (!e.empty()) e += " + ";
                e += Hex(static_cast<uint64_t>(d.disp));
            }
        }
        if (d.a32) e = "(uint64_t)(uint32_t)(" + e + ")";
        if (with_seg && d.seg == 5) e = "(" + e + " + s.gs_base)";
        if (with_seg && d.seg == 4) e = "(" + e + " + s.fs_base)";
        return e;
    }
    std::string P(int bytes, bool write) const {
        return "MX_P(" + Ea() + ", " + std::to_string(bytes) + ", " + (write ? "1" : "0") + ", " + Hex(d_->va) + ")";
    }
    static std::string Ld(int w) { return "mx_ld" + std::to_string(w); }
    static std::string St(int w) { return "mx_st" + std::to_string(w); }
    static std::string Mask(int w) { return w == 64 ? "~0ull" : Hex((1ull << w) - 1); }

    // "uint64_t <var> = r/m;" (memory: through p_, translated for write when rmw).
    std::string LoadRm(int w, const char* var, bool rmw) const {
        if (!d_->Mem()) return std::string("uint64_t ") + var + " = " + Rd(d_->rm, w) + ";";
        return "uint8_t* p_ = " + P(w / 8, rmw) + "; uint64_t " + var + " = " + Ld(w) + "(p_);";
    }
    std::string StoreRm(int w, const std::string& v) const {
        if (!d_->Mem()) return Wr(d_->rm, w, v);
        return St(w) + "(p_, " + v + ");";
    }
    // LOCK r/m (or XCHG): p_ is writable and does not cross 16 bytes; a split lock is the interpreter's.
    bool Atomic() const { return d_->lock && d_->Mem(); }
    std::string LockedP(int w) const { return "uint8_t* p_ = " + P(w / 8, true) + "; " + SplitExit(w); }
    std::string SplitExit(int w) const {
        return w == 8 ? std::string()
                      : "if (__builtin_expect(MX_SPLIT(p_, " + std::to_string(w / 8) + "), 0)) MX_X(" + Hex(d_->va) + ", kX64ExitInterp) ";
    }
    // LOCK ALU r/m, v: a_ is the value found, then the flags of the same operation. ADC / SBB have no ARM64 atomic.
    std::string LockedAlu(int op, int w, const std::string& v) const {
        static const char* const kFn[8] = {"mx_xadd", "mx_xor_", nullptr, nullptr, "mx_xand", "mx_xsub", "mx_xxor", nullptr};
        const std::string W = std::to_string(w), n = std::to_string(op);
        std::string s = LockedP(w) + "const uint64_t v_ = " + v + "; ";
        if (kFn[op]) return s + "const uint64_t a_ = " + kFn[op] + "<" + W + ">(p_, v_); (void)mx_alu<" + W + ">(" + n + ", a_, v_, MXFA);";
        return s + "const bool c_ = cf; uint64_t a_ = mx_ld" + W + "(p_); for (;;) { cf = c_; const uint64_t r_ = mx_alu<" + W + ">(" + n +
               ", a_, v_, MXFA); if (mx_cas<" + W + ">(p_, a_, r_)) break; }";
    }
    std::string ImmW(int w) const { return Hex(static_cast<uint64_t>(d_->imm) & (w == 64 ? ~0ull : ((1ull << w) - 1))); }

    void Out(uint64_t rip, const char* code) { o_ += "  MX_X(" + Hex(rip) + ", " + code + ")\n"; }
    void Line(const std::string& s) { o_ += "  { " + s + " }\n"; }

    void Step() {
        const Insn& d = *d_;
        ++c_.st.stepped;
        char k[32];
        if (d.map == 0) std::snprintf(k, sizeof(k), "%02x", d.op);
        else if (d.map == 1) std::snprintf(k, sizeof(k), "0f %02x", d.op);
        else if (d.map == 2) std::snprintf(k, sizeof(k), "0f 38 %02x", d.op);
        else if (d.map == 3) std::snprintf(k, sizeof(k), "0f 3a %02x", d.op);
        else std::snprintf(k, sizeof(k), "%svex%d %02x%s", d.pp == 1 ? "66 " : d.pp == 2 ? "f3 " : d.pp == 3 ? "f2 " : "", d.map - 4, d.op,
                           d.vl ? " L" : "");
        std::string key = k;
        if (d.map == 0 && (d.op == 0xF6 || d.op == 0xF7 || d.op == 0xFF || d.op == 0xFE || d.op == 0xC0 || d.op == 0xC1 ||
                           (d.op >= 0xD0 && d.op <= 0xD3) || d.op == 0x8F))
            key += " /" + std::to_string(d.reg & 7);
        if (d.rep) key = "f3 " + key;
        if (d.repne) key = "f2 " + key;
        if (d.o16 && d.map != 0) key = "66 " + key;
        ++c_.st.stepped_opcodes[key];
        // The interpreter counts the instruction itself (as it does in its own loop).
        o_ += "  { s.icount += " + std::to_string(pend_) + "; MX_SPILL(); s.rip = " + Hex(d.va) + "; int st_ = s.step(&s, " + Hex(d.Next()) +
              "); if (st_) return st_; MX_LOAD(); }\n";
        pend_ = 0;
        last_ic_ = -1;
        CloseCheck();
        reopen_ = true;
    }

    // Jump to t: inside the function a goto (with a budget check when backward), else a tail jump.
    // The jump instruction itself is counted here (pend_ + 1); the target block checks the budget.
    void Jump(uint64_t t, uint64_t from) {
        if (f_.insns.count(t) && f_.leaders.count(t)) {
            o_ += "  s.icount += " + std::to_string(pend_ + 1) + "; goto L_" + HexName(t) + ";\n";
            return;
        }
        Tail(t, from, pend_ + 1);
    }
    // Goes on at t in the translated function that starts there or, for a place another chunk of the same guest function jumps to
    // (inside = true), holds it. A tail call whatever clang thinks: two chunks may jump to each other in a loop. Empty: no such function.
    std::string Into(uint64_t t, bool& inside) {
        auto it = c_.fn_index.find(t);
        inside = false;
        if (it == c_.fn_index.end()) {
            if (const uint64_t h = c_.roots.EnteredHolder(t)) it = c_.fn_index.find(h);
            if (it == c_.fn_index.end()) return {};
            inside = true;
        }
        c_.callees.insert(it->first);
        return "    if (s.fn_ok[" + std::to_string(it->second) + "] == 1) { MX_SPILL(); s.rip = " + Hex(t) + "; __attribute__((musttail)) return F_" +
               HexName(it->first) + "(sp); }\n";
    }
    // Leaves the function for t, with `count` instructions still to add to s.icount.
    void Tail(uint64_t t, uint64_t from, uint32_t count) {
        o_ += "  {\n    s.icount += " + std::to_string(count) + "; ic_ = 0;\n";
        last_ic_ = -1;
        bool inside = false;
        o_ += Into(t, inside);
        if (inside) { // not verified yet: the executor does that, in the frame of whoever called this function
            o_ += "    MX_X(" + Hex(t) + ", kX64Exit)\n  }\n";
            return;
        }
        o_ += "    uint8_t* q_ = mx_tr(s, r4, 8, 0); if (!q_) MX_X(" + Hex(t) + ", kX64Exit)\n"
              "    uint64_t ra_ = mx_ld64(q_); MX_SPILL(); s.rip = " + Hex(from) + "; int st_ = s.call(&s, " + Hex(t) + ", ra_, r4 + 8); if (st_) return st_; return kX64Ret;\n  }\n";
    }
    // The code at va writes all the flags before it reads any (nearly every function: "sub rsp, n").
    bool FlagsDeadAt(uint64_t va) const {
        for (int k = 0; k < 12; ++k) {
            size_t avail = 0;
            const uint8_t* p = c_.img.At(va, avail);
            Insn d;
            uint64_t t = 0;
            if (!p || !Decode(p, avail, va, d) || d.len == 0 || Classify(d, t) != Flow::Normal) return false;
            const uint8_t o = d.op;
            if (d.map == 0) {
                const bool group = o == 0x80 || o == 0x81 || o == 0x83;
                const int op = group ? d.reg & 7 : o >> 3;
                if (group || (o < 0x40 && (o & 7) < 6)) return op != 2 && op != 3;
                if (o == 0x84 || o == 0x85 || o == 0xA8 || o == 0xA9) return true;
                // push, pop, movsxd, mov, lea: no flags. Anything else: not looked into.
                if (!((o >= 0x50 && o <= 0x5F) || o == 0x63 || (o >= 0x88 && o <= 0x8B) || o == 0x8D || (o >= 0xB0 && o <= 0xBF) || o == 0xC6 || o == 0xC7)) return false;
            } else if (d.map != 1 || !((o >= 0x10 && o <= 0x17) || o == 0x28 || o == 0x29 || o == 0x57 || o == 0x6F || o == 0x7F || o == 0xB6 || o == 0xB7 || o == 0xBE || o == 0xBF)) {
                return false;
            }
            va = d.Next();
        }
        return false;
    }
    // Pushes the return address, then calls t (an expression) natively or through the hook.
    void CallTo(const std::string& target_expr, uint64_t direct) {
        const Insn& d = *d_;
        o_ += "  { uint64_t ct_ = " + target_expr + "; uint64_t ns_ = r4 - 8; uint8_t* q_ = MX_PA(ns_, 8, 1, " + Hex(d.va) +
              "); mx_st64(q_, " + Hex(d.Next()) + "); r4 = ns_; s.icount += " + std::to_string(pend_ + 1) + "; ic_ = 0;\n";
        last_ic_ = -1;
        auto it = direct ? c_.fn_index.find(direct) : c_.fn_index.end();
        if (it != c_.fn_index.end()) {
            c_.callees.insert(direct);
            o_ += std::string(FlagsDeadAt(direct) ? "    MX_WBR();" : "    MX_SPILL();") + " if (s.fn_ok[" + std::to_string(it->second) + "] == 1) { s.rip = ct_; int st_ = F_" + HexName(direct) +
                  "(&s); if (st_ != kX64Ret || s.rip != " + Hex(d.Next()) + ") return st_ == kX64Ret ? kX64Exit : st_; }\n"
                  "    else ";
        } else {
            o_ += "    MX_SPILL(); ";
        }
        o_ += "{ s.rip = " + Hex(d.va) + "; int st_ = s.call(&s, ct_, " + Hex(d.Next()) + ", ns_ + 8); if (st_) return st_; }\n    MX_LOAD();\n  }\n";
        pend_ = 0; // the return site is a block of its own (budget check there)
    }

    void EmitInsn(const struct Insn& d);
    bool Map0(const struct Insn& d);
    bool Map1(const struct Insn& d);
    template <class Wr128> bool SimdShared(const struct Insn& d, int map, int pfx, int first, Wr128 wr, bool& done);
    bool Sse(const struct Insn& d);
    bool Vex(const struct Insn& d);
};

void FnEmitter::EmitInsn(const struct Insn& d) {
    d_ = &d;
    ++c_.st.instructions;
    if (d.len == 0) {
        ++c_.st.exits;
        Out(d.va, "kX64ExitInterp");
        return;
    }
    uint64_t t = 0;
    const Flow fl = Classify(d, t);
    switch (fl) {
        case Flow::Exit:
            ++c_.st.exits;
            Out(d.va, "/*flags*/kX64ExitInterp"); // a trap: its handler may look at them
            o_ += "  /*end*/\n";
            return;
        case Flow::Jcc: {
            ++c_.st.native;
            const int cc = d.op & 15;
            o_ += "  if (" + std::string(kCond[cc]) + ") {\n";
            Jump(t, d.va);
            o_ += "  }\n";
            ++pend_;
            return;
        }
        case Flow::Loop: {
            ++c_.st.native;
            if (d.o16) { --c_.st.native; Step(); return; }
            const std::string cx = d.a32 ? "(uint32_t)r1" : "r1";
            std::string cond;
            if (d.op == 0xE3) cond = cx + " == 0";
            else {
                o_ += d.a32 ? "  r1 = (uint64_t)(uint32_t)(r1 - 1);\n" : "  r1 = r1 - 1;\n";
                cond = cx + " != 0";
                if (d.op == 0xE1) cond += " && zf";
                if (d.op == 0xE0) cond += " && !zf";
            }
            o_ += "  if (" + cond + ") {\n";
            Jump(t, d.va);
            o_ += "  }\n";
            ++pend_;
            return;
        }
        case Flow::Jmp:
            ++c_.st.native;
            Jump(t, d.va);
            o_ += "  /*end*/\n";
            pend_ = 0;
            return;
        case Flow::Call:
            ++c_.st.native;
            CallTo(Hex(t), t);
            return;
        case Flow::CallInd: {
            ++c_.st.native;
            if (d.Mem()) {
                o_ += "  { uint8_t* pt_ = " + P(8, false) + ";\n";
                CallTo("mx_ld64(pt_)", 0);
                o_ += "  }\n";
            }
            else CallTo(Rd(d.rm, 64), 0);
            return;
        }
        case Flow::JmpInd: {
            ++c_.st.native;
            // A switch goes to its case in this function; any other target, the executor runs it until this frame returns.
            std::string cases;
            if (const auto sw = f_.switches.find(d.va); sw != f_.switches.end()) {
                for (uint64_t c : sw->second) {
                    bool inside = false;
                    if (f_.insns.count(c) && f_.leaders.count(c)) cases += " case " + Hex(c) + ": goto L_" + HexName(c) + ";";
                    else if (const std::string into = Into(c, inside); !into.empty()) cases += " case " + Hex(c) + ":\n" + into + "    ic_ = 0; MX_X(t_, kX64Exit)\n";
                }
                if (!cases.empty()) cases = " switch (t_) {" + cases + " default: break; }";
            }
            const std::string t_ = d.Mem() ? "uint8_t* pt_ = " + P(8, false) + "; uint64_t t_ = mx_ld64(pt_);" : "uint64_t t_ = " + Rd(d.rm, 64) + ";";
            // A place in this function that SwitchTargets did not foresee is no tail call: [rsp] is not a return address, and an
            // executor run waiting for it would leave every native frame below. The entry switch takes it, or leaves for the interpreter.
            if (f_.end > f_.entry && f_.end != ~0ull)
                cases += " if (t_ - " + Hex(f_.entry) + " < " + Hex(f_.end - f_.entry) + ") { MX_SPILL(); s.rip = t_; __attribute__((musttail)) return F_" +
                         HexName(f_.entry) + "(sp); }";
            o_ += "  { " + t_ + " s.icount += " + std::to_string(pend_ + 1) + ";" + cases + " ic_ = 0; uint8_t* q_ = mx_tr(s, r4, 8, 0); if (!q_) MX_X(t_, kX64Exit)\n"
                  "    uint64_t ra_ = mx_ld64(q_); MX_SPILL(); s.rip = " + Hex(d.va) + "; int st_ = s.call(&s, t_, ra_, r4 + 8); if (st_) return st_; return kX64Ret; }\n  /*end*/\n";
            return;
        }
        case Flow::Ret: {
            ++c_.st.native;
            const uint64_t extra = d.op == 0xC2 ? (static_cast<uint64_t>(d.imm) & 0xFFFF) : 0;
            if (d.o16) { --c_.st.native; Step(); return; }
            o_ += "  { uint8_t* q_ = MX_PA(r4, 8, 0, " + Hex(d.va) + "); uint64_t t_ = mx_ld64(q_); r4 += " + Hex(8 + extra) +
                  "; s.icount += " + std::to_string(pend_ + 1) + "; MX_SPILL(); s.rip = t_; return kX64Ret; }\n  /*end*/\n";
            return;
        }
        case Flow::Normal:
            break;
    }
    // Prefixes the translated forms never carry (rep/repne on integer ops, 16-bit address size) -> step.
    bool done = false;
    if (d.map >= 1 && d.map <= 3 && !d.lock) done = Sse(d);
    else if (d.map >= 5 && d.map <= 7) done = Vex(d);
    if (!done && d.rep && d.map == 0 && d.op == 0x90) done = true; // pause
    if (!done && !d.repne && (!d.rep || (d.map == 0 && (d.op == 0xAA || d.op == 0xAB)) || (d.map == 1 && (d.op == 0xB8 || d.op == 0xBC || d.op == 0xBD)))) {
        if (d.map == 0) done = Map0(d);
        else if (d.map == 1) done = Map1(d);
    }
    if (done) {
        ++c_.st.native;
        ++pend_;
    } else {
        Step();
    }
}

bool FnEmitter::Map0(const struct Insn& d) {
    const uint8_t o = d.op;
    // ALU r/m forms and accumulator immediates.
    if (o < 0x40 && (o & 7) < 6) {
        const int op = o >> 3, form = o & 7;
        const int w = Width8((form & 1) == 0 && form != 5);
        const std::string W = std::to_string(w);
        if (form == 4 || form == 5) {
            const std::string r = "mx_alu<" + W + ">(" + std::to_string(op) + ", " + Rd(0, w) + ", " + ImmW(w) + ", MXFA)";
            if (op == 7) Line("(void)" + r + ";");
            else Line("uint64_t r_ = " + r + "; " + Wr(0, w, "r_"));
            return true;
        }
        const bool to_rm = form < 2;
        if (to_rm && Atomic() && op != 7) {
            Line(LockedAlu(op, w, Rd(d.reg, w)));
        } else if (to_rm) {
            std::string s = LoadRm(w, "a_", op != 7) + " uint64_t r_ = mx_alu<" + W + ">(" + std::to_string(op) + ", a_, " + Rd(d.reg, w) + ", MXFA);";
            if (op != 7) s += " " + StoreRm(w, "r_");
            Line(s);
        } else {
            std::string s = LoadRm(w, "b_", false) + " uint64_t r_ = mx_alu<" + W + ">(" + std::to_string(op) + ", " + Rd(d.reg, w) + ", b_, MXFA);";
            if (op != 7) s += " " + Wr(d.reg, w, "r_");
            Line(s);
        }
        return true;
    }
    if (o == 0x80 || o == 0x81 || o == 0x83) {
        const int w = Width8(o == 0x80);
        const int op = d.reg & 7;
        if (Atomic() && op != 7) {
            Line(LockedAlu(op, w, ImmW(w)));
            return true;
        }
        std::string s = LoadRm(w, "a_", op != 7) + " uint64_t r_ = mx_alu<" + std::to_string(w) + ">(" + std::to_string(op) + ", a_, " + ImmW(w) + ", MXFA);";
        if (w == 64 && !d.Mem() && d.rm == 4 && (op == 0 || op == 5)) // the stack pointer by a constant: KeepRegisters follows it
            s += " (void)r_; r4 = (r4 + " + Hex(op == 0 ? static_cast<uint64_t>(d.imm) : 0 - static_cast<uint64_t>(d.imm)) + ");";
        else if (op != 7) s += " " + StoreRm(w, "r_");
        Line(s);
        return true;
    }
    if (o == 0x84 || o == 0x85) {
        const int w = Width8(o == 0x84);
        Line(LoadRm(w, "a_", false) + " (void)mx_logic<" + std::to_string(w) + ">(a_ & " + Rd(d.reg, w) + ", MXFA);");
        return true;
    }
    if (o == 0xA8 || o == 0xA9) {
        const int w = Width8(o == 0xA8);
        Line("(void)mx_logic<" + std::to_string(w) + ">(" + Rd(0, w) + " & " + ImmW(w) + ", MXFA);");
        return true;
    }
    if ((o == 0xAA || o == 0xAB) && d.rep && !d.a32) { // rep stos, one step as in the interpreter; backwards, or into bytes no window covers, is its own
        const int w = Width8(o == 0xAA);
        const std::string S = std::to_string(w / 8);
        Line("const uint64_t c_ = r1, a_ = r7, v_ = r0; uint8_t* q_ = c_ == 0 ? s.ymm : c_ < 0x1000000 && !(s.rflags & 0x400) ? mx_trn(s, a_, c_ * " + S +
             ", 1) : 0; if (__builtin_expect(!q_, 0)) MX_X(" + Hex(d.va) + ", kX64ExitInterp) mx_fill<" + std::to_string(w) + ">(q_, v_, c_); r7 = a_ + c_ * " + S + "; r1 = 0;");
        return true;
    }
    if (o == 0x86 || o == 0x87) {
        const int w = Width8(o == 0x86);
        if (d.Mem()) Line(LockedP(w) + "const uint64_t a_ = mx_xchg<" + std::to_string(w) + ">(p_, " + Rd(d.reg, w) + "); " + Wr(d.reg, w, "a_")); // always locked
        else Line(LoadRm(w, "a_", true) + " uint64_t b_ = " + Rd(d.reg, w) + "; " + StoreRm(w, "b_") + " " + Wr(d.reg, w, "a_"));
        return true;
    }
    if (o >= 0x88 && o <= 0x8B) {
        const int w = Width8((o & 1) == 0);
        if (o <= 0x89) {
            if (d.Mem()) Line("uint8_t* p_ = " + P(w / 8, true) + "; " + St(w) + "(p_, " + Rd(d.reg, w) + ");");
            else Line(Wr(d.rm, w, Rd(d.reg, w)));
        } else {
            Line(LoadRm(w, "b_", false) + " " + Wr(d.reg, w, "b_"));
        }
        return true;
    }
    if (o == 0x8D) {
        if (!d.Mem()) return false;
        const int w = Width8(false);
        Line(Wr(d.reg, w, Ea(false)));
        return true;
    }
    if (o == 0x63) {
        if (!d.W()) return false;
        Line(LoadRm(32, "b_", false) + " " + Wr(d.reg, 64, "(uint64_t)(int64_t)(int32_t)b_"));
        return true;
    }
    if (o == 0x8F) {
        if (d.Mem() || d.o16) return false;
        Line("uint8_t* q_ = MX_PA(r4, 8, 0, " + Hex(d.va) + "); uint64_t v_ = mx_ld64(q_); r4 += 8; " + Wr(d.rm, 64, "v_"));
        return true;
    }
    if (o >= 0x50 && o <= 0x57) {
        if (d.o16) return false;
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        Line("uint64_t v_ = " + Reg(r) + "; uint64_t ns_ = r4 - 8; uint8_t* q_ = MX_PA(ns_, 8, 1, " + Hex(d.va) + "); mx_st64(q_, v_); r4 = ns_;");
        return true;
    }
    if (o >= 0x58 && o <= 0x5F) {
        if (d.o16) return false;
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        Line("uint8_t* q_ = MX_PA(r4, 8, 0, " + Hex(d.va) + "); uint64_t v_ = mx_ld64(q_); r4 += 8; " + Reg(r) + " = v_;");
        return true;
    }
    if (o == 0x68 || o == 0x6A) {
        if (d.o16) return false;
        Line("uint64_t ns_ = r4 - 8; uint8_t* q_ = MX_PA(ns_, 8, 1, " + Hex(d.va) + "); mx_st64(q_, " + Hex(static_cast<uint64_t>(d.imm)) + "); r4 = ns_;");
        return true;
    }
    if (o >= 0x90 && o <= 0x97) {
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        if (r == 0) {
            if (d.o16 && !d.W()) return true; // 66 90: nop
            if (!d.W() && !d.o16) return true; // nop / pause
            return true;                        // xchg rax, rax
        }
        const int w = Width8(false);
        Line("uint64_t a_ = " + Rd(0, w) + "; uint64_t b_ = " + Rd(r, w) + "; " + Wr(0, w, "b_") + " " + Wr(r, w, "a_"));
        return true;
    }
    if (o == 0x98) {
        if (d.W()) Line("r0 = (uint64_t)(int64_t)(int32_t)r0;");
        else if (d.o16) Line(Wr(0, 16, "(uint64_t)(int64_t)(int8_t)r0"));
        else Line(Wr(0, 32, "(uint64_t)(int64_t)(int16_t)r0"));
        return true;
    }
    if (o == 0x99) {
        if (d.W()) Line("r2 = (uint64_t)((int64_t)r0 >> 63);");
        else if (d.o16) Line(Wr(2, 16, "(uint64_t)((int16_t)r0 >> 15)"));
        else Line(Wr(2, 32, "(uint64_t)((int32_t)r0 >> 31)"));
        return true;
    }
    if (o >= 0xB0 && o <= 0xB7) {
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        Line(Wr(r, 8, ImmW(8)));
        return true;
    }
    if (o >= 0xB8 && o <= 0xBF) {
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        const int w = Width8(false);
        Line(Wr(r, w, ImmW(w)));
        return true;
    }
    if (o == 0xC0 || o == 0xC1 || (o >= 0xD0 && o <= 0xD3)) {
        const int op = d.reg & 7;
        if (op == 2 || op == 3) return false; // rcl / rcr
        const int w = Width8((o & 1) == 0);
        std::string cnt = (o == 0xC0 || o == 0xC1) ? std::to_string(d.imm & 0xFF) : (o <= 0xD1 ? std::string("1") : std::string("(unsigned)(uint8_t)r1"));
        Line(LoadRm(w, "a_", true) + " uint64_t r_ = mx_shift<" + std::to_string(w) + ">(" + std::to_string(op) + ", a_, " + cnt + ", MXFA); " + StoreRm(w, "r_"));
        return true;
    }
    if (o == 0xC6 || o == 0xC7) {
        if ((d.reg & 7) != 0) return false;
        const int w = Width8(o == 0xC6);
        if (d.Mem()) Line("uint8_t* p_ = " + P(w / 8, true) + "; " + St(w) + "(p_, " + ImmW(w) + ");");
        else Line(Wr(d.rm, w, ImmW(w)));
        return true;
    }
    if (o == 0xC9) {
        if (d.o16) return false;
        Line("uint8_t* q_ = MX_PA(r5, 8, 0, " + Hex(d.va) + "); uint64_t v_ = mx_ld64(q_); r4 = r5 + 8; r5 = v_;");
        return true;
    }
    if (o == 0xF6 || o == 0xF7) {
        const int w = Width8(o == 0xF6);
        const std::string W = std::to_string(w);
        switch (d.reg & 7) {
            case 0: case 1:
                Line(LoadRm(w, "a_", false) + " (void)mx_logic<" + W + ">(a_ & " + ImmW(w) + ", MXFA);");
                return true;
            case 2:
                if (Atomic()) Line(LockedP(w) + "(void)mx_xxor<" + W + ">(p_, ~0ull);");
                else Line(LoadRm(w, "a_", true) + " " + StoreRm(w, "~a_"));
                return true;
            case 3:
                if (Atomic()) Line(LockedP(w) + "uint64_t a_ = mx_ld" + W + "(p_); while (!mx_cas<" + W + ">(p_, a_, mx_neg<" + W + ">(a_, MXFA))) {}");
                else Line(LoadRm(w, "a_", true) + " uint64_t r_ = mx_neg<" + W + ">(a_, MXFA); " + StoreRm(w, "r_"));
                return true;
            case 4: case 5: {
                const bool sgn = (d.reg & 7) == 5;
                std::string s = LoadRm(w, "b_", false);
                if (sgn) s += " __int128 m_ = (__int128)mx_sx<" + W + ">(" + Rd(0, w) + ") * (__int128)mx_sx<" + W + ">(b_);";
                else s += " __int128 m_ = (__int128)((unsigned __int128)" + Rd(0, w) + " * (unsigned __int128)(b_ & " + Mask(w) + "));";
                s += " uint64_t lo_ = (uint64_t)m_ & " + Mask(w) + "; uint64_t hi_ = (uint64_t)((unsigned __int128)m_ >> " + W + ") & " + Mask(w) + ";";
                if (sgn) s += " cf = of = ((__int128)mx_sx<" + W + ">(lo_) != m_);";
                else s += " cf = of = (hi_ != 0);";
                if (w == 8) s += " " + Wr(0, 16, "(hi_ << 8) | lo_");
                else s += " " + Wr(0, w, "lo_") + " " + Wr(2, w, "hi_");
                Line(s);
                return true;
            }
            default: { // div / idiv: a zero divisor or an overflowing quotient leaves for the interpreter, which raises #DE
                if (w == 8) return false;
                const std::string fn = (d.reg & 7) == 7 ? "mx_idiv<" : "mx_div<";
                Line(LoadRm(w, "b_", false) + " uint64_t q_, m_; if (__builtin_expect(!" + fn + W + ">(" + Rd(2, w) + ", " + Rd(0, w) +
                     ", b_, q_, m_), 0)) MX_X(" + Hex(d.va) + ", kX64ExitInterp) " + Wr(0, w, "q_") + " " + Wr(2, w, "m_"));
                return true;
            }
        }
    }
    if (o == 0xFE || o == 0xFF) {
        const int w = Width8(o == 0xFE);
        const std::string W = std::to_string(w);
        switch (d.reg & 7) {
            case 0:
                if (Atomic()) Line(LockedP(w) + "(void)mx_inc<" + W + ">(mx_xadd<" + W + ">(p_, 1), MXFA);");
                else Line(LoadRm(w, "a_", true) + " uint64_t r_ = mx_inc<" + W + ">(a_, MXFA); " + StoreRm(w, "r_"));
                return true;
            case 1:
                if (Atomic()) Line(LockedP(w) + "(void)mx_dec<" + W + ">(mx_xsub<" + W + ">(p_, 1), MXFA);");
                else Line(LoadRm(w, "a_", true) + " uint64_t r_ = mx_dec<" + W + ">(a_, MXFA); " + StoreRm(w, "r_"));
                return true;
            case 6:
                if (o == 0xFE || d.o16) return false;
                Line(LoadRm(64, "v_", false) + " uint64_t ns_ = r4 - 8; uint8_t* q_ = MX_PA(ns_, 8, 1, " + Hex(d.va) + "); mx_st64(q_, v_); r4 = ns_;");
                return true;
            default:
                return false;
        }
    }
    if (o == 0x69 || o == 0x6B) {
        const int w = Width8(false);
        Line(LoadRm(w, "b_", false) + " uint64_t r_ = mx_imul<" + std::to_string(w) + ">(b_, " + ImmW(w) + ", MXFA); " + Wr(d.reg, w, "r_"));
        return true;
    }
    return false;
}

// Binary SSE/AVX operations shared by the legacy and the VEX encodings: an mxq expression of a_ (first
// source: the destination in legacy code, VEX.vvvv in VEX code) and b_ (ModRM.rm source). `hi` asks for the
// expression of the upper 128-bit lane of a VEX.256 operation (only shufpd reads other immediate bits there).
struct SseBin {
    std::string e;
    int src = 16;        // bytes of the memory source
    bool scalar = false; // ss/sd: lane 0 only, VEX.L ignored
    bool wide = false;   // also translated at VEX.256 (the same operation on both 128-bit lanes)
};

std::string NumList(std::initializer_list<int> v) {
    std::string r;
    for (int x : v) r += (r.empty() ? "" : ", ") + std::to_string(x);
    return r;
}

bool BinExpr(int map, uint8_t o, int pfx, unsigned imm, bool hi, SseBin& r) {
    r = SseBin{};
    const auto set = [&](std::string e, bool wide) { r.e = std::move(e); r.wide = wide; return true; };
    if (map == 1) {
        if (pfx == 0 || pfx == 0x66) {
            switch (o) {
                case 0x54: return set("a_ & b_", true);
                case 0x55: return set("~a_ & b_", true);
                case 0x56: return set("a_ | b_", true);
                case 0x57: return set("a_ ^ b_", true);
                default: break;
            }
        }
        // Float arithmetic, as the interpreter does it (host IEEE operation, round to nearest, x86 NaN rules).
        if (o == 0x58 || o == 0x59 || o == 0x5C || o == 0x5D || o == 0x5E || o == 0x5F) {
            const char* nm = o == 0x58 ? "add" : o == 0x59 ? "mul" : o == 0x5C ? "sub" : o == 0x5D ? "min" : o == 0x5E ? "div" : "max";
            const bool dbl = pfx == 0x66 || pfx == 0xF2;
            const std::string f = std::string("mx_") + nm + (dbl ? "pd" : "ps") + "(a_, b_)";
            if (pfx == 0xF3) { r.scalar = true; r.src = 4; return set("mx_ss(" + f + ", a_)", false); }
            if (pfx == 0xF2) { r.scalar = true; r.src = 8; return set("mx_sd(" + f + ", a_)", false); }
            return set(f, true);
        }
        const bool dbl = pfx == 0x66 || pfx == 0xF2;
        const std::string ty = dbl ? "pd" : "ps";
        const auto scalar = [&](const std::string& e) { r.scalar = true; r.src = dbl ? 8 : 4; return set((dbl ? "mx_sd(" : "mx_ss(") + e + ", a_)", false); };
        if (o == 0x51) { // sqrt
            const std::string f = "mx_sqrt" + ty + "(b_)";
            return pfx == 0xF3 || pfx == 0xF2 ? scalar(f) : set(f, true);
        }
        if ((o == 0x52 || o == 0x53) && (pfx == 0 || pfx == 0xF3)) { // rsqrtps / rcpps, rsqrtss / rcpss
            const std::string f = o == 0x52 ? "mx_rsqrtps(b_)" : "mx_rcpps(b_)";
            return pfx ? scalar(f) : set(f, true);
        }
        if (o == 0xC2) { // cmpps / cmppd / cmpss / cmpsd
            const std::string f = "mx_cmp" + ty + "(" + std::to_string(imm & 15) + ", a_, b_)";
            return pfx == 0xF3 || pfx == 0xF2 ? scalar(f) : set(f, true);
        }
        if (o == 0x14 || o == 0x15) { // unpcklps / unpckhps / unpcklpd / unpckhpd
            if (pfx == 0) return set(o == 0x14 ? "(mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 0, 4, 1, 5)" : "(mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 2, 6, 3, 7)", true);
            if (pfx == 0x66) return set(o == 0x14 ? "__builtin_shufflevector(a_, b_, 0, 2)" : "__builtin_shufflevector(a_, b_, 1, 3)", true);
            return false;
        }
        if (o == 0x16 && (pfx == 0 || pfx == 0x66)) { r.src = 8; return set("(mxq){a_[0], b_[0]}", false); } // movlhps, movhps / movhpd load
        if ((o == 0x12 || o == 0x16) && pfx == 0xF3) // movsldup / movshdup
            return set(o == 0x12 ? "(mxq)__builtin_shufflevector((mxd)b_, (mxd)b_, 0, 0, 2, 2)" : "(mxq)__builtin_shufflevector((mxd)b_, (mxd)b_, 1, 1, 3, 3)", true);
        if (o == 0x12 && pfx == 0xF2) { r.src = 8; return set("(mxq){b_[0], b_[0]}", false); } // movddup
        if ((o == 0x7C || o == 0x7D) && (pfx == 0x66 || pfx == 0xF2)) { // haddpd / haddps, hsubpd / hsubps (F2 = single)
            const std::string f = o == 0x7C ? "mx_add" : "mx_sub";
            if (pfx == 0x66) return set(f + "pd(__builtin_shufflevector(a_, b_, 0, 2), __builtin_shufflevector(a_, b_, 1, 3))", true);
            return set(f + "ps((mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 0, 2, 4, 6), (mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 1, 3, 5, 7))", true);
        }
        if (o == 0x5A) { // cvtss2sd / cvtsd2ss / cvtps2pd / cvtpd2ps (the packed ones at 128 bits)
            if (pfx == 0xF3) { r.scalar = true; r.src = 4; return set("mx_cvtss2sd(a_, b_)", false); }
            if (pfx == 0xF2) { r.scalar = true; r.src = 8; return set("mx_cvtsd2ss(a_, b_)", false); }
            if (pfx == 0) { r.src = 8; return set("mx_cvtps2pd(b_)", false); }
            return set("mx_cvtpd2ps(b_)", false);
        }
        if (o == 0x5B && pfx == 0) return set("(mxq)__builtin_convertvector((mxsd)b_, mxf)", true); // cvtdq2ps
        if (o == 0x5B && pfx == 0xF3) return set("mx_cvttps2dq(b_)", true);
        if (o == 0xE6 && pfx == 0xF3) { r.src = 8; return set("mx_cvtdq2pd(b_)", false); }
        if (o == 0xC6 && pfx == 0)
            return set("(mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, " +
                           NumList({int(imm & 3), int((imm >> 2) & 3), 4 + int((imm >> 4) & 3), 4 + int((imm >> 6) & 3)}) + ")",
                       true);
        if (o == 0xC6 && pfx == 0x66) {
            const unsigned k = hi ? imm >> 2 : imm;
            return set("__builtin_shufflevector(a_, b_, " + NumList({int(k & 1), 2 + int((k >> 1) & 1)}) + ")", true);
        }
        if (o == 0xD0 && pfx == 0xF2) // addsubps: even lanes subtract
            return set("(mxq)__builtin_shufflevector((mxd)mx_subps(a_, b_), (mxd)mx_addps(a_, b_), 0, 5, 2, 7)", true);
        if (o == 0xD0 && pfx == 0x66) return set("__builtin_shufflevector(mx_subpd(a_, b_), mx_addpd(a_, b_), 0, 3)", true); // addsubpd
        if (o == 0x5B && pfx == 0x66) return set("mx_cvtps2dq(b_, *s.mxcsr)", true);
        if (o == 0xE6 && pfx == 0xF2) return set("mx_cvtpd2dq(b_, *s.mxcsr)", false);
        if (o == 0x70 && (pfx == 0xF3 || pfx == 0xF2)) { // pshufhw / pshuflw
            const int k = pfx == 0xF3 ? 4 : 0;
            const auto w = [&](int i) { return i >= k && i < k + 4 ? k + int((imm >> (2 * (i - k))) & 3) : i; };
            return set("(mxq)__builtin_shufflevector((mxw)b_, (mxw)b_, " + NumList({w(0), w(1), w(2), w(3), w(4), w(5), w(6), w(7)}) + ")", false);
        }
        if (pfx != 0x66) return false;
        if (o == 0xD1 || o == 0xD2 || o == 0xD3 || o == 0xE1 || o == 0xE2 || o == 0xF1 || o == 0xF2 || o == 0xF3) { // shifts by the low 64 bits of b_
            const int lane = (o & 3) == 1 ? 16 : (o & 3) == 2 ? 32 : 64;
            const std::string t = lane == 16 ? "mxw" : lane == 32 ? "mxd" : "mxq", max = std::to_string(lane - 1);
            if (o < 0xF0 && o >= 0xE0) return set("(mxq)((" + std::string(lane == 16 ? "mxsw" : "mxsd") + ")a_ >> (int)(b_[0] > " + max + " ? " + max + " : b_[0]))", false);
            return set("b_[0] > " + max + " ? (mxq){0, 0} : (mxq)((" + t + ")a_ " + (o < 0xE0 ? ">>" : "<<") + " (unsigned)b_[0])", false);
        }
        switch (o) {
            case 0xEF: return set("a_ ^ b_", true);
            case 0xDB: return set("a_ & b_", true);
            case 0xDF: return set("~a_ & b_", true);
            case 0xEB: return set("a_ | b_", true);
            case 0xD4: return set("a_ + b_", false);
            case 0xFE: return set("(mxq)((mxd)a_ + (mxd)b_)", false);
            case 0xFD: return set("(mxq)((mxw)a_ + (mxw)b_)", false);
            case 0xFC: return set("(mxq)((mxb)a_ + (mxb)b_)", false);
            case 0xFB: return set("a_ - b_", false);
            case 0xFA: return set("(mxq)((mxd)a_ - (mxd)b_)", false);
            case 0xF9: return set("(mxq)((mxw)a_ - (mxw)b_)", false);
            case 0xF8: return set("(mxq)((mxb)a_ - (mxb)b_)", false);
            case 0xF4: return set("(a_ & 0xFFFFFFFFull) * (b_ & 0xFFFFFFFFull)", false);
            case 0xD8: return set("(mxq)__builtin_elementwise_sub_sat((mxb)a_, (mxb)b_)", false); // psubus, paddus, psubs, padds
            case 0xD9: return set("(mxq)__builtin_elementwise_sub_sat((mxw)a_, (mxw)b_)", false);
            case 0xDC: return set("(mxq)__builtin_elementwise_add_sat((mxb)a_, (mxb)b_)", false);
            case 0xDD: return set("(mxq)__builtin_elementwise_add_sat((mxw)a_, (mxw)b_)", false);
            case 0xE8: return set("(mxq)__builtin_elementwise_sub_sat((mxsb)a_, (mxsb)b_)", false);
            case 0xE9: return set("(mxq)__builtin_elementwise_sub_sat((mxsw)a_, (mxsw)b_)", false);
            case 0xEC: return set("(mxq)__builtin_elementwise_add_sat((mxsb)a_, (mxsb)b_)", false);
            case 0xED: return set("(mxq)__builtin_elementwise_add_sat((mxsw)a_, (mxsw)b_)", false);
            case 0xE6: return set("mx_cvttpd2dq(b_)", false);
            case 0x63: return set("mx_packsswb(a_, b_)", false);
            case 0x67: return set("mx_packuswb(a_, b_)", false);
            case 0x6B: return set("mx_packssdw(a_, b_)", false);
            case 0xE4: return set("mx_pmulhuw(a_, b_)", false);
            case 0xE5: return set("mx_pmulhw(a_, b_)", false);
            case 0x64: return set("(mxq)((mxsb)a_ > (mxsb)b_)", false);
            case 0x65: return set("(mxq)((mxsw)a_ > (mxsw)b_)", false);
            case 0x66: return set("(mxq)((mxsd)a_ > (mxsd)b_)", false);
            case 0xD5: return set("(mxq)((mxw)a_ * (mxw)b_)", false);
            case 0x74: return set("(mxq)((mxb)a_ == (mxb)b_)", false);
            case 0x75: return set("(mxq)((mxw)a_ == (mxw)b_)", false);
            case 0x76: return set("(mxq)((mxd)a_ == (mxd)b_)", false);
            case 0x60: return set("(mxq)__builtin_shufflevector((mxb)a_, (mxb)b_, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23)", false);
            case 0x68: return set("(mxq)__builtin_shufflevector((mxb)a_, (mxb)b_, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31)", false);
            case 0x61: return set("(mxq)__builtin_shufflevector((mxw)a_, (mxw)b_, 0, 8, 1, 9, 2, 10, 3, 11)", false);
            case 0x69: return set("(mxq)__builtin_shufflevector((mxw)a_, (mxw)b_, 4, 12, 5, 13, 6, 14, 7, 15)", false);
            case 0x62: return set("(mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 0, 4, 1, 5)", false);
            case 0x6A: return set("(mxq)__builtin_shufflevector((mxd)a_, (mxd)b_, 2, 6, 3, 7)", false);
            case 0x6C: return set("__builtin_shufflevector(a_, b_, 0, 2)", false);
            case 0x6D: return set("__builtin_shufflevector(a_, b_, 1, 3)", false);
            case 0x70:
                return set("(mxq)__builtin_shufflevector((mxd)b_, (mxd)b_, " +
                               NumList({int(imm & 3), int((imm >> 2) & 3), int((imm >> 4) & 3), int((imm >> 6) & 3)}) + ")",
                           false);
            default: return false;
        }
    }
    if (pfx != 0x66) return false;
    if (map == 2) {
        const auto pick = [&](const char* t, bool mx) { // pmin / pmax
            const std::string T = std::string("(") + t + ")";
            return set("mx_sel((mxq)(" + T + "a_ " + (mx ? ">" : "<") + " " + T + "b_), a_, b_)", false);
        };
        switch (o) {
            case 0x00: return set("mx_pshufb(a_, b_)", false);
            case 0x29: return set("(mxq)(a_ == b_)", false);
            case 0x2B: return set("mx_packusdw(a_, b_)", false);
            case 0x37: return set("(mxq)((mxsq)a_ > (mxsq)b_)", false);
            case 0x38: return pick("mxsb", false);
            case 0x39: return pick("mxsd", false);
            case 0x3A: return pick("mxw", false);
            case 0x3B: return pick("mxd", false);
            case 0x3C: return pick("mxsb", true);
            case 0x3D: return pick("mxsd", true);
            case 0x3E: return pick("mxw", true);
            case 0x3F: return pick("mxd", true);
            case 0x40: return set("(mxq)((mxd)a_ * (mxd)b_)", false);
            default: return false;
        }
    }
    if (map == 3 && o >= 0x0C && o <= 0x0E) { // blendps / blendpd / pblendw: lane i from src when imm bit i
        const int lanes = o == 0x0C ? 4 : o == 0x0D ? 2 : 8;
        const char* t = o == 0x0C ? "mxd" : o == 0x0D ? "mxq" : "mxw";
        const unsigned pick = hi && o != 0x0E ? imm >> lanes : imm;
        std::string idx;
        for (int k = 0; k < lanes; ++k) idx += (k ? ", " : "") + std::to_string(((pick >> k) & 1) ? lanes + k : k);
        return set(std::string("(mxq)__builtin_shufflevector((") + t + ")a_, (" + t + ")b_, " + idx + ")", o != 0x0E);
    }
    if (map == 3 && (o == 0x40 || o == 0x41)) // dpps (per 128-bit lane) / dppd
        return set(std::string(o == 0x40 ? "mx_dpps<" : "mx_dppd<") + std::to_string(imm) + ">(a_, b_)", o == 0x40);
    if (map == 3 && o >= 0x08 && o <= 0x0B) { // roundps / roundpd / roundss / roundsd
        if (imm & 4) return false; // MXCSR.RC: the interpreter knows it
        const std::string f = std::string((o & 1) ? "mx_roundpd<" : "mx_roundps<") + std::to_string(imm & 3) + ">(b_)";
        if (o < 0x0A) return set(f, true);
        r.scalar = true;
        r.src = (o & 1) ? 8 : 4;
        return set(((o & 1) ? "mx_sd(" : "mx_ss(") + f + ", a_)", false);
    }
    if (map == 3 && o == 0x04) // vpermilps (VEX only: the legacy opcode does not exist and never decodes here)
        return set("(mxq)__builtin_shufflevector((mxd)b_, (mxd)b_, " +
                       NumList({int(imm & 3), int((imm >> 2) & 3), int((imm >> 4) & 3), int((imm >> 6) & 3)}) + ")", true);
    if (map == 3 && o == 0x0F) { // palignr: bytes imm.. of (dst:src)
        if (imm >= 32) return set("(mxq){0, 0}", false);
        std::string idx, mask;
        for (int k = 0; k < 16; ++k) {
            const int from = int(imm) + k;
            idx += (k ? ", " : "") + std::to_string(from < 32 ? from : 0);
            mask += (k ? ", " : "") + std::string(from < 32 ? "0xFF" : "0");
        }
        return set("(mxq)__builtin_shufflevector((mxb)b_, (mxb)a_, " + idx + ") & (mxq)(mxb){" + mask + "}", false);
    }
    return false;
}

// 66 0F 71/72/73 /ext ib on the 128-bit value a: psrl/psra/psll w/d/q and psrldq/pslldq. Empty: not translated.
std::string ShiftImmExpr(uint8_t o, int ext, unsigned imm, const std::string& a) {
    const int lane = o == 0x71 ? 16 : o == 0x72 ? 32 : 64;
    const char* uv = o == 0x71 ? "mxw" : o == 0x72 ? "mxd" : "mxq";
    const char* sv = o == 0x71 ? "mxsw" : "mxsd";
    if (o == 0x73 && (ext == 3 || ext == 7)) { // psrldq / pslldq: bytes
        std::string idx;
        for (int k = 0; k < 16; ++k) {
            const int from = ext == 3 ? k + int(imm) : k - int(imm);
            idx += (k ? ", " : "") + std::to_string(from >= 0 && from < 16 ? from : 16);
        }
        return "(mxq)__builtin_shufflevector((mxb)" + a + ", (mxb){}, " + idx + ")";
    }
    if (ext == 2 || ext == 6) {
        if (int(imm) >= lane) return "(mxq){0, 0}";
        return std::string("(mxq)((") + uv + ")" + a + (ext == 2 ? " >> " : " << ") + std::to_string(imm) + ")";
    }
    if (ext == 4 && o != 0x73) {
        const int n = std::min<int>(int(imm), lane - 1);
        return std::string("(mxq)((") + sv + ")" + a + " >> " + std::to_string(n) + ")";
    }
    return {};
}

// SSE (legacy encodings, no VEX): moves, logic, float add/sub/mul/div/min/max, integer add/sub/mul/compare,
// shuffles, shifts and movd/movq. Upper halves of the ymm registers stay as they are, as in the interpreter.
// Forms the legacy and the VEX encodings share that are not a plain a_ op b_. a: first source (ModRM.reg, or VEX.vvvv),
// wr(i, e): writes xmm i as the encoding does (VEX clears bits 255:128).
template <class Wr128>
bool FnEmitter::SimdShared(const struct Insn& d, int map, int pfx, int first, Wr128 wr, bool& done) {
    const uint8_t o = d.op;
    const int R = d.reg & 15, M = d.rm & 15;
    const unsigned imm = static_cast<unsigned>(d.imm) & 0xFF;
    const auto XR = [](int i) { return "mx_xl(s, " + std::to_string(i) + ")"; };
    done = true;
    if (map == 1 && (o == 0x12 || o == 0x16) && (pfx == 0 || pfx == 0x66)) {
        if (pfx == 0x66 && !d.Mem()) return done = false, true; // no such instruction
        if (o == 0x12) { // movhlps, movlps / movlpd load
            if (d.Mem()) Line("uint8_t* p_ = " + P(8, false) + "; const mxq a_ = " + XR(first) + "; " + wr(R, "(mxq){mx_ld64(p_), a_[1]}"));
            else Line("const mxq a_ = " + XR(first) + "; const mxq b_ = " + XR(M) + "; " + wr(R, "(mxq){b_[1], a_[1]}"));
            return true;
        }
    }
    if (map == 1 && (o == 0x13 || o == 0x17) && (pfx == 0 || pfx == 0x66)) { // movlps / movhps store
        if (!d.Mem()) return done = false, true;
        Line("uint8_t* p_ = " + P(8, true) + "; mx_st64(p_, (" + XR(R) + ")[" + (o == 0x17 ? "1" : "0") + "]);");
        return true;
    }
    if (map == 2 && o == 0x17 && pfx == 0x66 && (d.map < 4 || !d.vl)) { // ptest / vptest xmm: ModRM.reg against r/m
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(16, false) + "; const mxq b_ = mx_vl(p_); " : "const mxq b_ = " + XR(M) + "; ";
        Line(pre + "const mxq a_ = " + XR(R) + "; mx_ptest(a_ & b_, ~a_ & b_, MXFA);");
        return true;
    }
    if (map == 1 && (o == 0x2E || o == 0x2F) && (pfx == 0 || pfx == 0x66)) { // (u)comiss / (u)comisd: ModRM.reg against r/m, also in VEX
        const int n = pfx ? 8 : 4;
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(n, false) + "; " : "";
        const std::string b = d.Mem() ? (n == 8 ? "mx_ld64(p_)" : "mx_ld32(p_)") : "(" + XR(M) + ")[0]";
        Line(pre + "mx_comis(" + (pfx ? "true" : "false") + ", (" + XR(R) + ")[0], " + b + ", MXFA);");
        return true;
    }
    if (map == 1 && o == 0x2C && (pfx == 0xF3 || pfx == 0xF2)) { // cvttss2si / cvttsd2si r32/64
        const int n = pfx == 0xF2 ? 8 : 4, w = d.W() ? 64 : 32;
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(n, false) + "; " : "";
        const std::string b = d.Mem() ? (n == 8 ? "mx_ld64(p_)" : "mx_ld32(p_)") : "(" + XR(M) + ")[0]";
        Line(pre + "const uint64_t v_ = mx_cvtt" + (n == 8 ? "sd" : "ss") + "2si<" + std::to_string(w) + ">(" + b + "); " + Wr(d.reg, w, "v_"));
        return true;
    }
    if (map == 1 && o == 0x2D && (pfx == 0xF3 || pfx == 0xF2)) { // cvtss2si / cvtsd2si r32/64: MXCSR.RC
        const int n = pfx == 0xF2 ? 8 : 4, w = d.W() ? 64 : 32;
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(n, false) + "; " : "";
        const std::string b = d.Mem() ? (n == 8 ? "mx_ld64(p_)" : "mx_ld32(p_)") : "(" + XR(M) + ")[0]";
        Line(pre + "const uint64_t v_ = mx_cvt" + (n == 8 ? "sd" : "ss") + "2si<" + std::to_string(w) + ">(" + b + ", *s.mxcsr); " + Wr(d.reg, w, "v_"));
        return true;
    }
    if (map == 1 && o == 0x50 && (pfx == 0 || pfx == 0x66)) { // movmskps / movmskpd r32, xmm / ymm
        if (d.Mem()) return done = false, true;
        const std::string f = pfx ? "mx_movmskpd(" : "mx_movmskps(";
        Line(Wr(d.reg, 32, f + XR(M) + ")" + (d.map >= 4 && d.vl ? " | " + f + "mx_yl(s, " + std::to_string(M) + ")) << " + (pfx ? "2" : "4") : "")));
        return true;
    }
    if (map == 1 && o == 0xC5 && pfx == 0x66) { // pextrw r32, xmm, imm8
        if (d.Mem()) return done = false, true;
        Line(Wr(d.reg, 32, "((mxw)" + XR(M) + ")[" + std::to_string(imm & 7) + "]"));
        return true;
    }
    if (map == 3 && o >= 0x14 && o <= 0x17 && pfx == 0x66) { // pextrb / pextrw / pextrd / pextrq / extractps r/m, xmm, imm8
        const bool q = o == 0x16 && d.W();
        const int n = o == 0x14 ? 8 : o == 0x15 ? 16 : q ? 64 : 32;
        const std::string v = std::string("((") + (n == 8 ? "mxb" : n == 16 ? "mxw" : n == 64 ? "mxq" : "mxd") + ")" + XR(R) + ")[" +
                              std::to_string(imm & static_cast<unsigned>(128 / n - 1)) + "]";
        if (d.Mem()) Line("uint8_t* p_ = " + P(n / 8, true) + "; " + St(n) + "(p_, " + v + ");");
        else Line(Wr(d.rm, q ? 64 : 32, v));
        return true;
    }
    if (((map == 3 && (o == 0x20 || o == 0x22)) || (map == 1 && o == 0xC4)) && pfx == 0x66) { // pinsrb / pinsrd / pinsrq / pinsrw
        const int n = o == 0x20 ? 8 : o == 0xC4 ? 16 : d.W() ? 64 : 32;
        const char* t = n == 8 ? "mxb" : n == 16 ? "mxw" : n == 64 ? "mxq" : "mxd";
        const std::string src = d.Mem() ? "uint8_t* p_ = " + P(n / 8, false) + "; const uint64_t v_ = " + Ld(n) + "(p_); "
                                        : "const uint64_t v_ = " + Rd(d.rm, n == 64 ? 64 : 32) + "; ";
        Line(src + t + " a_ = (" + t + ")" + XR(first) + "; a_[" + std::to_string(imm & static_cast<unsigned>(128 / n - 1)) + "] = v_; " + wr(R, "(mxq)a_"));
        return true;
    }
    if (map == 3 && o == 0x21 && pfx == 0x66) { // insertps
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(4, false) + "; const uint32_t v_ = mx_ld32(p_); "
                                        : "const uint32_t v_ = ((mxd)" + XR(M) + ")[" + std::to_string((imm >> 6) & 3) + "]; ";
        std::string t = pre + "mxd a_ = (mxd)" + XR(first) + "; a_[" + std::to_string((imm >> 4) & 3) + "] = v_; ";
        for (int i = 0; i < 4; ++i) if (imm & (1u << i)) t += "a_[" + std::to_string(i) + "] = 0; ";
        Line(t + wr(R, "(mxq)a_"));
        return true;
    }
    return false;
}

bool FnEmitter::Sse(const struct Insn& d) {
    if (!d.modrm) return false;
    const uint8_t o = d.op;
    const int pfx = d.repne ? 0xF2 : d.rep ? 0xF3 : d.o16 ? 0x66 : 0; // mandatory prefix
    const int R = d.reg & 15, M = d.rm & 15;
    const std::string X = "mx_xl(s, " + std::to_string(R) + ")";
    const auto XR = [](int i) { return "mx_xl(s, " + std::to_string(i) + ")"; };
    const auto XW = [](int i, const std::string& v) { return "mx_xs(s, " + std::to_string(i) + ", " + v + ");"; };
    const unsigned imm = static_cast<unsigned>(d.imm) & 0xFF;
    // Source operand (r/m) as an mxq expression, after `pre` has run.
    std::string pre, src;
    const auto Src = [&](int bytes) {
        if (!d.Mem()) { src = XR(M); return; }
        pre = "uint8_t* p_ = " + P(bytes, false) + "; ";
        src = bytes == 16 ? "mx_vl(p_)" : bytes == 8 ? "(mxq){mx_ld64(p_), 0}" : "mx_q32(mx_ld32(p_))";
    };
    bool shared = false;
    if (SimdShared(d, d.map, pfx, R, XW, shared)) return shared;
    if (d.map == 2 && pfx == 0x66 && (o == 0x10 || o == 0x14 || o == 0x15)) { // pblendvb / blendvps / blendvpd: mask xmm0
        Src(16);
        const char* t = o == 0x10 ? "mxsb" : o == 0x14 ? "mxsd" : "mxsq";
        Line(pre + "const mxq a_ = " + X + "; const mxq b_ = " + src + "; " + XW(R, std::string("mx_sel((mxq)((") + t + ")mx_xl(s, 0) < 0), b_, a_)"));
        return true;
    }
    if (d.map == 1) {
        // Whole-register moves: load (10 28 6F) and store (11 29 7F).
        const bool load = (o == 0x10 || o == 0x28) && (pfx == 0 || pfx == 0x66) || (o == 0x6F && (pfx == 0x66 || pfx == 0xF3));
        const bool store = (o == 0x11 || o == 0x29) && (pfx == 0 || pfx == 0x66) || (o == 0x7F && (pfx == 0x66 || pfx == 0xF3)) ||
                           (d.Mem() && ((o == 0x2B && (pfx == 0 || pfx == 0x66)) || (o == 0xE7 && pfx == 0x66))); // movntps / movntpd / movntdq
        if (load) { Src(16); Line(pre + XW(R, src)); return true; }
        if (store) {
            if (d.Mem()) Line("uint8_t* p_ = " + P(16, true) + "; mx_vs(p_, " + X + ");");
            else Line(XW(M, X));
            return true;
        }
        // movss / movsd.
        if ((o == 0x10 || o == 0x11) && (pfx == 0xF3 || pfx == 0xF2)) {
            const int n = pfx == 0xF3 ? 4 : 8;
            const std::string ns = std::to_string(n);
            if (o == 0x10) {
                if (d.Mem()) { Src(n); Line(pre + XW(R, src)); }
                else Line("mxq a_ = " + X + "; const mxq b_ = " + XR(M) + "; __builtin_memcpy(&a_, &b_, " + ns + "); " + XW(R, "a_"));
            } else {
                if (d.Mem()) Line("uint8_t* p_ = " + P(n, true) + "; const mxq b_ = " + X + "; " + (n == 4 ? "mx_st32(p_, ((mxd)b_)[0]);" : "mx_st64(p_, b_[0]);"));
                else Line("mxq a_ = " + XR(M) + "; const mxq b_ = " + X + "; __builtin_memcpy(&a_, &b_, " + ns + "); " + XW(M, "a_"));
            }
            return true;
        }
    }
    SseBin b;
    if (BinExpr(d.map, o, pfx, d.map == 1 && o == 0xC2 ? imm & 7 : imm, false, b)) {
        Src(b.src);
        Line(pre + "const mxq a_ = " + X + "; const mxq b_ = " + src + "; " + XW(R, b.e));
        return true;
    }
    if (d.map != 1) return false;
    if (o == 0x2A && (pfx == 0xF3 || pfx == 0xF2)) { // cvtsi2ss / cvtsi2sd xmm, r/m32/64
        const int w = d.W() ? 64 : 32;
        Line(LoadRm(w, "v_", false) + " " + XW(R, std::string(pfx == 0xF3 ? "mx_cvtsi2ss(" : "mx_cvtsi2sd(") + X + ", mx_sx<" + std::to_string(w) + ">(v_))"));
        return true;
    }
    if (pfx == 0xF3 && o == 0x7E) { Src(8); Line(pre + "const mxq b_ = " + src + "; " + XW(R, "(mxq){b_[0], 0}")); return true; }
    if (pfx != 0x66) return false;
    switch (o) {
        case 0x6E: { // movd / movq xmm, r/m
            const int w = d.W() ? 64 : 32;
            Line(LoadRm(w, "v_", false) + " " + XW(R, "(mxq){v_, 0}"));
            return true;
        }
        case 0x7E: { // movd / movq r/m, xmm
            const int w = d.W() ? 64 : 32;
            const std::string v = "(" + X + ")[0]";
            if (d.Mem()) Line("uint8_t* p_ = " + P(w / 8, true) + "; " + St(w) + "(p_, " + v + ");");
            else Line(Wr(d.rm, w, v));
            return true;
        }
        case 0xD6: // movq xmm/m64, xmm
            if (d.Mem()) Line("uint8_t* p_ = " + P(8, true) + "; mx_st64(p_, (" + X + ")[0]);");
            else Line(XW(M, "(mxq){(" + X + ")[0], 0}"));
            return true;
        case 0xD7: // pmovmskb r32, xmm
            if (d.Mem()) return false;
            Line(Wr(d.reg, 32, "mx_pmovmskb(" + XR(M) + ")"));
            return true;
        case 0x71: case 0x72: case 0x73: { // shifts by immediate (destination is r/m)
            if (d.Mem()) return false;
            const std::string e = ShiftImmExpr(o, d.reg & 7, imm, XR(M));
            if (e.empty()) return false;
            Line(XW(M, e));
            return true;
        }
        default: return false;
    }
}

// VEX (AVX) forms: three operands (first source VEX.vvvv), a 128-bit result zeroes bits 255:128 of the
// destination ymm (VLMAX), VEX.L = 256-bit operation on both 128-bit lanes. Same semantics as Interp::Simd.
bool FnEmitter::Vex(const struct Insn& d) {
    const int map = d.map - 4;
    const uint8_t o = d.op;
    if (map == 1 && o == 0x77) { // vzeroupper / vzeroall
        Line(d.vl ? "mx_vza(s);" : "mx_vzu(s);");
        return true;
    }
    if (!d.modrm) return false;
    static const int kPfx[4] = {0, 0x66, 0xF3, 0xF2};
    const int pfx = kPfx[d.pp & 3];
    const bool L = d.vl;
    const int R = d.reg & 15, M = d.rm & 15, V = d.vvvv & 15;
    const unsigned imm = static_cast<unsigned>(d.imm) & 0xFF;
    const auto XL = [](int i) { return "mx_xl(s, " + std::to_string(i) + ")"; };           // bits 127:0
    const auto YH = [](int i) { return "mx_yl(s, " + std::to_string(i) + ")"; };           // bits 255:128
    const auto XS = [](int i, const std::string& v) { return "mx_xs(s, " + std::to_string(i) + ", " + v + ");"; };
    const auto YS = [](int i, const std::string& v) { return "mx_ys(s, " + std::to_string(i) + ", " + v + ");"; };
    const auto XZ = [](int i, const std::string& v) { return "mx_xz(s, " + std::to_string(i) + ", " + v + ");"; };
    bool shared = false;
    if (!(L && (map == 3 || o == 0x12 || o == 0x13 || o == 0x16 || o == 0x17)) && SimdShared(d, map, pfx, V, XZ, shared)) return shared;
    if (map == 2 && (o == 0x19 || o == 0x1A) && pfx == 0x66 && L && !d.W() && (o == 0x19 || d.Mem())) { // vbroadcastsd / vbroadcastf128
        const std::string v = o == 0x1A   ? "uint8_t* p_ = " + P(16, false) + "; const mxq b_ = mx_vl(p_); "
                              : d.Mem() ? "uint8_t* p_ = " + P(8, false) + "; const uint64_t v_ = mx_ld64(p_); const mxq b_ = {v_, v_}; "
                                        : "const uint64_t v_ = (" + XL(M) + ")[0]; const mxq b_ = {v_, v_}; ";
        Line(v + XS(R, "b_") + " " + YS(R, "b_"));
        return true;
    }
    if (map == 2 && o == 0x18 && pfx == 0x66) { // vbroadcastss
        const std::string v = d.Mem() ? "uint8_t* p_ = " + P(4, false) + "; const uint32_t v_ = mx_ld32(p_); " : "const uint32_t v_ = (uint32_t)(" + XL(M) + ")[0]; ";
        Line(v + "const mxq b_ = (mxq)(mxd){v_, v_, v_, v_}; " + (L ? XS(R, "b_") + " " + YS(R, "b_") : XZ(R, "b_")));
        return true;
    }
    if (map == 3 && pfx == 0x66 && (o == 0x4A || o == 0x4B || (o == 0x4C && !L)) && !d.W()) { // vblendvps / vblendvpd / vpblendvb: mask imm[7:4]
        const std::string t = o == 0x4A ? "(mxsd)" : o == 0x4B ? "(mxsq)" : "(mxsb)";
        const int K = static_cast<int>(imm >> 4);
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(L ? 32 : 16, false) + "; " : "";
        const auto sel = [&](const std::string& m, const std::string& b, const std::string& a) { return "mx_sel((mxq)(" + t + m + " < 0), " + b + ", " + a + ")"; };
        const std::string lo = sel(XL(K), d.Mem() ? "mx_vl(p_)" : XL(M), XL(V));
        if (!L) Line(pre + "const mxq lo_ = " + lo + "; " + XZ(R, "lo_"));
        else Line(pre + "const mxq lo_ = " + lo + "; const mxq hi_ = " + sel(YH(K), d.Mem() ? "mx_vl(p_ + 16)" : YH(M), YH(V)) + "; " + XS(R, "lo_") + " " + YS(R, "hi_"));
        return true;
    }
    if (map == 3 && pfx == 0x66 && o == 0x18 && L) { // vinsertf128
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(16, false) + "; const mxq b_ = mx_vl(p_); " : "const mxq b_ = " + XL(M) + "; ";
        Line(pre + "const mxq lo_ = " + ((imm & 1) ? XL(V) : std::string("b_")) + "; const mxq hi_ = " + ((imm & 1) ? std::string("b_") : YH(V)) + "; " + XS(R, "lo_") + " " + YS(R, "hi_"));
        return true;
    }
    if (map == 3 && pfx == 0x66 && o == 0x19 && L) { // vextractf128
        const std::string v = (imm & 1) ? YH(R) : XL(R);
        if (d.Mem()) Line("uint8_t* p_ = " + P(16, true) + "; mx_vs(p_, " + v + ");");
        else Line("const mxq v_ = " + v + "; " + XZ(M, "v_"));
        return true;
    }
    if (map == 3 && pfx == 0x66 && o == 0x06 && L && !d.W()) { // vperm2f128
        const auto half = [&](unsigned c) {
            if (c & 8) return std::string("(mxq){0, 0}");
            if (c & 2) return d.Mem() ? std::string((c & 1) ? "mx_vl(p_ + 16)" : "mx_vl(p_)") : (c & 1) ? YH(M) : XL(M);
            return (c & 1) ? YH(V) : XL(V);
        };
        Line((d.Mem() ? "uint8_t* p_ = " + P(32, false) + "; (void)p_; " : "") + "const mxq lo_ = " + half(imm & 15) + "; const mxq hi_ = " + half(imm >> 4) + "; " +
             XS(R, "lo_") + " " + YS(R, "hi_"));
        return true;
    }
    if (map == 2 && o == 0x17 && pfx == 0x66 && L && V == 0) { // vptest ymm: ModRM.reg against r/m
        Line((d.Mem() ? "uint8_t* p_ = " + P(32, false) + "; const mxq b_ = mx_vl(p_), h_ = mx_vl(p_ + 16); " : "const mxq b_ = " + XL(M) + ", h_ = " + YH(M) + "; ") +
             "const mxq a_ = " + XL(R) + ", g_ = " + YH(R) + "; mx_ptest((a_ & b_) | (g_ & h_), (~a_ & b_) | (~g_ & h_), MXFA);");
        return true;
    }
    if (map == 2 && pfx == 0x66 && o >= 0x2C && o <= 0x2F && d.Mem() && !d.W()) { // vmaskmovps / vmaskmovpd: a lane masked out is not accessed
        const bool dbl = (o & 1) != 0, store = o >= 0x2E;
        const int es = dbl ? 8 : 4, n = (L ? 32 : 16) / es;
        const std::string N = std::to_string(n), E = std::to_string(es);
        const std::string t = dbl ? "uint64_t" : "uint32_t", ld = dbl ? "mx_ld64" : "mx_ld32", st = dbl ? "mx_st64" : "mx_st32";
        Line(t + " m_[" + N + "], v_[" + N + "]; uint8_t* q_[" + N + "]; const uint64_t ea_ = " + Ea() + "; const mxq mm_[2] = {" + XL(V) + ", " + YH(V) + "}; __builtin_memcpy(m_, mm_, sizeof m_); " +
             (store ? "const mxq vv_[2] = {" + XL(R) + ", " + YH(R) + "}; __builtin_memcpy(v_, vv_, sizeof v_); " : "__builtin_memset(v_, 0, sizeof v_); ") +
             "for (int i = 0; i < " + N + "; ++i) if (m_[i] >> " + std::to_string(8 * es - 1) + ") { q_[i] = mx_tr(s, ea_ + " + E + " * i, " + E + ", " + (store ? "1" : "0") +
             "); if (__builtin_expect(!q_[i], 0)) MX_X(" + Hex(d.va) + ", kX64ExitInterp) } " +
             "for (int i = 0; i < " + N + "; ++i) if (m_[i] >> " + std::to_string(8 * es - 1) + ") " + (store ? st + "(q_[i], v_[i]);" : "v_[i] = " + ld + "(q_[i]);") +
             (store ? "" : " mxq r_[2] = {}; __builtin_memcpy(r_, v_, sizeof v_); " + XS(R, "r_[0]") + " " + YS(R, "r_[1]")));
        return true;
    }
    // FMA3: 9x 132 (R * m + V), Ax 213 (V * R + m), Bx 231 (V * m + R). Low nibble 6 / 7 alternate, 8 add, A sub, C negated
    // add, E negated sub; odd ones from 9 on are scalar.
    if (map == 2 && pfx == 0x66 && (o >> 4) >= 9 && (o >> 4) <= 0xB && (o & 15) >= 6) {
        const int k = o & 15;
        const bool dbl = d.W(), scalar = k >= 9 && (k & 1);
        const std::string sg = dbl ? "0x8000000000000000ull" : "0x8000000080000000ull";
        const auto all = [&](bool on) { return on ? "(mxq){" + sg + ", " + sg + "}" : std::string("(mxq){0, 0}"); };
        const std::string even = dbl ? "(mxq){0x8000000000000000ull, 0}" : "(mxq){0x0000000080000000ull, 0x0000000080000000ull}";
        const std::string odd = dbl ? "(mxq){0, 0x8000000000000000ull}" : "(mxq){0x8000000000000000ull, 0x8000000000000000ull}";
        const std::string np = all(k >= 0xC), nc = k == 6 ? even : k == 7 ? odd : all(k == 0xA || k == 0xB || k >= 0xE);
        const auto f = [&](const std::string& r, const std::string& v, const std::string& m) {
            const int form = o >> 4;
            return std::string(dbl ? "mx_fmapd(" : "mx_fmaps(") + (form == 9 ? r : v) + ", " + (form == 0xA ? r : m) + ", " + (form == 9 ? v : form == 0xA ? m : r) +
                   ", " + np + ", " + nc + ")";
        };
        if (scalar) {
            const std::string b = !d.Mem() ? "const mxq b_ = " + XL(M) + "; "
                                  : dbl    ? "uint8_t* p_ = " + P(8, false) + "; const mxq b_ = {mx_ld64(p_), 0}; "
                                           : "uint8_t* p_ = " + P(4, false) + "; const mxq b_ = {mx_ld32(p_), 0}; ";
            Line(b + "const mxq a_ = " + XL(R) + "; " + XZ(R, std::string(dbl ? "mx_sd(" : "mx_ss(") + f("a_", XL(V), "b_") + ", a_)"));
            return true;
        }
        const std::string pre = d.Mem() ? "uint8_t* p_ = " + P(L ? 32 : 16, false) + "; " : "";
        const std::string lo = f(XL(R), XL(V), d.Mem() ? "mx_vl(p_)" : XL(M));
        if (!L) Line(pre + "const mxq lo_ = " + lo + "; " + XZ(R, "lo_"));
        else Line(pre + "const mxq lo_ = " + lo + "; const mxq hi_ = " + f(YH(R), YH(V), d.Mem() ? "mx_vl(p_ + 16)" : YH(M)) + "; " + XS(R, "lo_") + " " + YS(R, "hi_"));
        return true;
    }
    if (map == 1 && pfx == 0 && o == 0xAE && !L && V == 0 && d.Mem() && ((d.reg & 7) == 2 || (d.reg & 7) == 3)) { // vldmxcsr / vstmxcsr
        if ((d.reg & 7) == 2) Line("uint8_t* p_ = " + P(4, false) + "; *s.mxcsr = mx_ld32(p_);");
        else Line("uint8_t* p_ = " + P(4, true) + "; mx_st32(p_, *s.mxcsr);");
        return true;
    }
    // Whole register (or 128/256 bits of memory) from `from` to register `to`.
    const auto Copy = [&](int from, int to) {
        if (L) Line("const mxq lo_ = " + XL(from) + "; const mxq hi_ = " + YH(from) + "; " + XS(to, "lo_") + " " + YS(to, "hi_"));
        else Line(XZ(to, XL(from)));
    };
    if (map == 1) {
        const bool load = (o == 0x10 || o == 0x28) && (pfx == 0 || pfx == 0x66) || (o == 0x6F && (pfx == 0x66 || pfx == 0xF3));
        const bool store = (o == 0x11 || o == 0x29) && (pfx == 0 || pfx == 0x66) || (o == 0x7F && (pfx == 0x66 || pfx == 0xF3)) ||
                           (d.Mem() && ((o == 0x2B && (pfx == 0 || pfx == 0x66)) || (o == 0xE7 && pfx == 0x66))); // movntps / movntpd / movntdq
        if (load) {
            if (!d.Mem()) Copy(M, R);
            else if (L) Line("uint8_t* p_ = " + P(32, false) + "; const mxq lo_ = mx_vl(p_); const mxq hi_ = mx_vl(p_ + 16); " + XS(R, "lo_") + " " + YS(R, "hi_"));
            else Line("uint8_t* p_ = " + P(16, false) + "; " + XZ(R, "mx_vl(p_)"));
            return true;
        }
        if (store) {
            if (!d.Mem()) Copy(R, M);
            else if (L) Line("uint8_t* p_ = " + P(32, true) + "; mx_vs(p_, " + XL(R) + "); mx_vs(p_ + 16, " + YH(R) + ");");
            else Line("uint8_t* p_ = " + P(16, true) + "; mx_vs(p_, " + XL(R) + ");");
            return true;
        }
        // vmovss / vmovsd (VEX.L ignored). Register forms merge with vvvv; the memory load zeroes the rest.
        if ((o == 0x10 || o == 0x11) && (pfx == 0xF3 || pfx == 0xF2)) {
            const int n = pfx == 0xF3 ? 4 : 8;
            const std::string ns = std::to_string(n);
            if (d.Mem()) {
                if (o == 0x10) Line("uint8_t* p_ = " + P(n, false) + "; " + XZ(R, n == 4 ? "mx_q32(mx_ld32(p_))" : "(mxq){mx_ld64(p_), 0}"));
                else Line("uint8_t* p_ = " + P(n, true) + "; const mxq b_ = " + XL(R) + "; " + (n == 4 ? "mx_st32(p_, ((mxd)b_)[0]);" : "mx_st64(p_, b_[0]);"));
            } else {
                const int src = o == 0x10 ? M : R, dst = o == 0x10 ? R : M;
                Line("mxq a_ = " + XL(V) + "; const mxq b_ = " + XL(src) + "; __builtin_memcpy(&a_, &b_, " + ns + "); " + XZ(dst, "a_"));
            }
            return true;
        }
    }
    SseBin b;
    if (BinExpr(map, o, pfx, imm, false, b)) {
        if (L && !b.scalar && !b.wide) return false; // AVX2-only 256-bit integer forms: interpreter
        const bool wide = L && !b.scalar;
        std::string pre, lo, hi;
        if (d.Mem()) {
            pre = "uint8_t* p_ = " + P(wide ? 32 : b.src, false) + "; ";
            lo = b.src == 16 ? "mx_vl(p_)" : b.src == 8 ? "(mxq){mx_ld64(p_), 0}" : "mx_q32(mx_ld32(p_))";
            hi = "mx_vl(p_ + 16)";
        } else {
            lo = XL(M);
            hi = YH(M);
        }
        if (!wide) {
            Line(pre + "const mxq a_ = " + XL(V) + "; const mxq b_ = " + lo + "; " + XZ(R, b.e));
            return true;
        }
        SseBin bh;
        BinExpr(map, o, pfx, imm, true, bh);
        Line(pre + "mxq lo_, hi_; { const mxq a_ = " + XL(V) + "; const mxq b_ = " + lo + "; lo_ = " + b.e + "; } { const mxq a_ = " + YH(V) +
             "; const mxq b_ = " + hi + "; hi_ = " + bh.e + "; } " + XS(R, "lo_") + " " + YS(R, "hi_"));
        return true;
    }
    if (map != 1) return false;
    if (o == 0x2A && (pfx == 0xF3 || pfx == 0xF2)) { // vcvtsi2ss / vcvtsi2sd xmm, vvvv, r/m32/64 (VEX.W; VEX.L ignored)
        const int w = d.W() ? 64 : 32;
        Line(LoadRm(w, "v_", false) + " " + XZ(R, std::string(pfx == 0xF3 ? "mx_cvtsi2ss(" : "mx_cvtsi2sd(") + XL(V) + ", mx_sx<" + std::to_string(w) + ">(v_))"));
        return true;
    }
    if (L) return false;
    if (pfx == 0xF3 && o == 0x7E) { // vmovq xmm, xmm/m64
        if (d.Mem()) Line("uint8_t* p_ = " + P(8, false) + "; " + XZ(R, "(mxq){mx_ld64(p_), 0}"));
        else Line(XZ(R, "(mxq){(" + XL(M) + ")[0], 0}"));
        return true;
    }
    if (pfx != 0x66) return false;
    switch (o) {
        case 0x6E: { // vmovd / vmovq xmm, r/m (VEX.W)
            const int w = d.W() ? 64 : 32;
            Line(LoadRm(w, "v_", false) + " " + XZ(R, "(mxq){v_, 0}"));
            return true;
        }
        case 0x7E: { // vmovd / vmovq r/m, xmm
            const int w = d.W() ? 64 : 32;
            const std::string v = "(" + XL(R) + ")[0]";
            if (d.Mem()) Line("uint8_t* p_ = " + P(w / 8, true) + "; " + St(w) + "(p_, " + v + ");");
            else Line(Wr(d.rm, w, v));
            return true;
        }
        case 0xD6: // vmovq xmm/m64, xmm
            if (d.Mem()) Line("uint8_t* p_ = " + P(8, true) + "; mx_st64(p_, (" + XL(R) + ")[0]);");
            else Line(XZ(M, "(mxq){(" + XL(R) + ")[0], 0}"));
            return true;
        case 0xD7: // vpmovmskb r32, xmm
            if (d.Mem()) return false;
            Line(Wr(d.reg, 32, "mx_pmovmskb(" + XL(M) + ")"));
            return true;
        case 0x71: case 0x72: case 0x73: { // shifts by immediate: source r/m, destination vvvv
            if (d.Mem()) return false;
            const std::string e = ShiftImmExpr(o, d.reg & 7, imm, XL(M));
            if (e.empty()) return false;
            Line(XZ(V, e));
            return true;
        }
        default: return false;
    }
}

bool FnEmitter::Map1(const struct Insn& d) {
    const uint8_t o = d.op;
    if (o == 0x1F || (o >= 0x18 && o <= 0x1E) || o == 0x0D) return true; // nop / hint nops / prefetch
    if (o == 0x31) { // rdtsc: the clock belongs to the executor; the instructions run before this one place it in time
        Line("const uint64_t v_ = s.tsc(&s, s.icount + " + std::to_string(pend_) + "); r0 = (uint64_t)(uint32_t)v_; r2 = v_ >> 32;");
        return true;
    }
    if (o == 0xA4 || o == 0xA5 || o == 0xAC || o == 0xAD) { // shld / shrd
        const int w = Width8(false);
        const bool cl = (o & 1) != 0;
        if (w == 16 || (cl && d.Mem())) return false; // counts past 16 bits; a count of 0 writes nothing
        const unsigned c = static_cast<unsigned>(d.imm) & (w - 1);
        if (!cl && c == 0) {
            if (w == 32 && !d.Mem()) Line(Wr(d.rm, 32, Rd(d.rm, 32)));
            else if (d.Mem()) return false;
            return true;
        }
        Line(LoadRm(w, "a_", true) + " const uint64_t r_ = mx_shd<" + std::to_string(w) + ">(" + (o < 0xA8 ? "true" : "false") + ", a_, " + Rd(d.reg, w) + ", " +
             (cl ? "(unsigned)r1 & " + std::to_string(w - 1) : std::to_string(c)) + ", MXFA); " + StoreRm(w, "r_"));
        return true;
    }
    if (o >= 0x40 && o <= 0x4F) {
        const int w = Width8(false);
        std::string s = LoadRm(w, "b_", false) + " if (" + kCond[o & 15] + ") " + Wr(d.reg, w, "b_");
        if (w == 32) s += " else " + Reg(d.reg) + " = (uint64_t)(uint32_t)" + Reg(d.reg) + ";";
        Line(s);
        return true;
    }
    if (o >= 0x90 && o <= 0x9F) {
        if (d.Mem()) Line("uint8_t* p_ = " + P(1, true) + "; mx_st8(p_, " + kCond[o & 15] + " ? 1 : 0);");
        else Line(Wr(d.rm, 8, std::string(kCond[o & 15]) + " ? 1 : 0"));
        return true;
    }
    if (o == 0xAF) {
        const int w = Width8(false);
        Line(LoadRm(w, "b_", false) + " uint64_t r_ = mx_imul<" + std::to_string(w) + ">(" + Rd(d.reg, w) + ", b_, MXFA); " + Wr(d.reg, w, "r_"));
        return true;
    }
    if (o == 0xB6 || o == 0xB7 || o == 0xBE || o == 0xBF) {
        const int sw = (o & 1) ? 16 : 8;
        const int w = Width8(false);
        std::string v = (o >= 0xBE) ? "(uint64_t)mx_sx<" + std::to_string(sw) + ">(b_)" : "b_";
        Line(LoadRm(sw, "b_", false) + " " + Wr(d.reg, w, v));
        return true;
    }
    if (o == 0xAE && !d.Mem() && !d.rep && !d.repne && !d.o16 && (d.reg & 7) >= 5) { // lfence / mfence / sfence
        if ((d.reg & 7) != 5) Line("__atomic_thread_fence(__ATOMIC_SEQ_CST);"); // loads are already ordered
        return true;
    }
    if (o == 0xAE && d.Mem() && !d.rep && !d.repne && !d.o16 && ((d.reg & 7) == 2 || (d.reg & 7) == 3)) { // ldmxcsr / stmxcsr
        if ((d.reg & 7) == 2) Line("uint8_t* p_ = " + P(4, false) + "; *s.mxcsr = mx_ld32(p_);");
        else Line("uint8_t* p_ = " + P(4, true) + "; mx_st32(p_, *s.mxcsr);");
        return true;
    }
    if ((o == 0xB0 || o == 0xB1) && d.Mem()) { // cmpxchg: a 32-bit one always writes eax (as the interpreter does)
        const int w = Width8(o == 0xB0);
        const std::string W = std::to_string(w), old = "const uint64_t o_ = " + Rd(0, w) + "; ";
        const std::string end = " (void)mx_sub<" + W + ">(o_, a_, false, MXFA); " +
                                (w == 32 ? Wr(0, w, "a_") : "if (!zf) { " + Wr(0, w, "a_") + " }");
        if (d.lock) Line(LockedP(w) + old + "uint64_t a_ = o_; (void)mx_cas<" + W + ">(p_, a_, " + Rd(d.reg, w) + ");" + end);
        else Line(LoadRm(w, "a_", true) + " " + old + "if (a_ == o_) " + St(w) + "(p_, " + Rd(d.reg, w) + ");" + end);
        return true;
    }
    if (o == 0xC0 || o == 0xC1) { // xadd
        const int w = Width8(o == 0xC0);
        if (Atomic()) {
            const std::string W = std::to_string(w);
            Line(LockedP(w) + "const uint64_t b_ = " + Rd(d.reg, w) + "; const uint64_t a_ = mx_xadd<" + W + ">(p_, b_); (void)mx_add<" + W +
                 ">(a_, b_, false, MXFA); " + Wr(d.reg, w, "a_"));
            return true;
        }
        Line(LoadRm(w, "a_", true) + " uint64_t b_ = " + Rd(d.reg, w) + "; uint64_t r_ = mx_add<" + std::to_string(w) + ">(a_, b_, false, MXFA); " +
             Wr(d.reg, w, "a_") + " " + StoreRm(w, "r_"));
        return true;
    }
    if (o == 0xA3 || o == 0xAB || o == 0xB3 || o == 0xBB || o == 0xBA) { // bt / bts / btr / btc: only CF changes
        if (o == 0xBA && (d.reg & 7) < 4) return false;
        const int w = Width8(false);
        const int kind = o == 0xBA ? (d.reg & 7) - 4 : o == 0xA3 ? 0 : o == 0xAB ? 1 : o == 0xB3 ? 2 : 3;
        const std::string W = std::to_string(w), low = std::to_string(w - 1);
        std::string t = o == 0xBA ? "const uint64_t n_ = " + std::to_string(static_cast<int>(d.imm) & (w - 1)) + "; "
                                  : "const int64_t i_ = mx_sx<" + W + ">(" + Rd(d.reg, w) + "); const uint64_t n_ = (uint64_t)i_ & " + low + "; ";
        if (!d.Mem()) t += "uint64_t a_ = " + Rd(d.rm, w) + ";";
        else if (o == 0xBA) t += LoadRm(w, "a_", kind != 0);
        else // the register offset is signed and reaches past the operand
            t += "uint8_t* p_ = MX_P(" + Ea() + " + (uint64_t)((i_ >> " + std::to_string(w == 64 ? 6 : w == 32 ? 5 : 4) + ") * " +
                 std::to_string(w / 8) + "), " + std::to_string(w / 8) + ", " + (kind ? "1" : "0") + ", " + Hex(d.va) + "); uint64_t a_ = " + Ld(w) + "(p_);";
        if (kind && Atomic()) { // a_ was only read for the address: the bit is the one the atomic operation found
            t += " " + SplitExit(w) + "a_ = " + (kind == 1 ? "mx_xor_<" : kind == 2 ? "mx_xand<" : "mx_xxor<") + W + ">(p_, " +
                 (kind == 2 ? "~(1ull << n_)" : "1ull << n_") + "); cf = (a_ >> n_) & 1;";
            Line(t);
            return true;
        }
        t += " cf = (a_ >> n_) & 1;";
        if (kind) t += " " + StoreRm(w, kind == 1 ? "a_ | (1ull << n_)" : kind == 2 ? "a_ & ~(1ull << n_)" : "a_ ^ (1ull << n_)");
        Line(t);
        return true;
    }
    if (o == 0xBC || o == 0xBD || (o == 0xB8 && d.rep)) { // bsf / bsr; with F3 tzcnt / lzcnt / popcnt
        const int w = Width8(false);
        const std::string W = std::to_string(w), v = LoadRm(w, "v_", false);
        if (o == 0xB8)
            Line(v + " cf = pf = af = sf = of = false; zf = v_ == 0; " + Wr(d.reg, w, "(uint64_t)__builtin_popcountll(v_)"));
        else if (d.rep)
            Line(v + " const uint64_t n_ = v_ ? " + (o == 0xBC ? std::string("__builtin_ctzll(v_)") : "__builtin_clzll(v_) - " + std::to_string(64 - w)) +
                 " : " + W + "; cf = v_ == 0; zf = n_ == 0; " + Wr(d.reg, w, "n_"));
        else
            Line(v + " zf = v_ == 0; if (v_) { " + Wr(d.reg, w, o == 0xBC ? "(uint64_t)__builtin_ctzll(v_)" : "(uint64_t)(63 - __builtin_clzll(v_))") + " }");
        return true;
    }
    if (o >= 0xC8 && o <= 0xCF) {
        const int r = (o & 7) | ((d.rex & 1) ? 8 : 0);
        if (d.W()) Line(Reg(r) + " = __builtin_bswap64(" + Reg(r) + ");");
        else if (d.o16) return false;
        else Line(Reg(r) + " = (uint64_t)__builtin_bswap32((uint32_t)" + Reg(r) + ");");
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Helpers only some modules need, written in the chunks that do: the ABI version is the prelude's hash, so adding to it
// would void every module already built.
constexpr const char* kFmaHelpers = R"MX(
// a * b + c with one rounding; np / nc flip the sign of the product / of c. NaN: the first of a, b, c, its sign untouched.
MXI mxq mx_fmaps(mxq a, mxq b, mxq c, mxq np, mxq nc) {
    const mxf r = __builtin_elementwise_fma((mxf)(a ^ np), (mxf)b, (mxf)(c ^ nc));
    const mxd cn = (mxd)((mxf)c != (mxf)c), ab = (mxd)((mxf)a != (mxf)a) | (mxd)((mxf)b != (mxf)b), m = cn & ~ab;
    return (mxq)((m & ((mxd)c | 0x00400000u)) | (~m & (mxd)mx_nanps(r, (mxf)a, (mxf)b)));
}
MXI mxq mx_fmapd(mxq a, mxq b, mxq c, mxq np, mxq nc) {
    const mxdf r = __builtin_elementwise_fma((mxdf)(a ^ np), (mxdf)b, (mxdf)(c ^ nc));
    const mxq cn = (mxq)((mxdf)c != (mxdf)c), ab = (mxq)((mxdf)a != (mxdf)a) | (mxq)((mxdf)b != (mxdf)b), m = cn & ~ab;
    return (m & (c | 0x0008000000000000ull)) | (~m & mx_nanpd(r, (mxdf)a, (mxdf)b));
}
)MX";

std::string PreludeText() {
    std::string p;
    p += "// Generated by macky_recomp (X64Lifter). Do not edit.\n#include <stdint.h>\n#include <stddef.h>\n";
    p += MACKY_X64_STR(MACKY_X64_STATE_BODY);
    p += R"PRE(
#define MXI static inline __attribute__((always_inline))
#define MXFA cf, pf, af, zf, sf, of
#define MXF bool& cf, bool& pf, bool& af, bool& zf, bool& sf, bool& of
// Guest address -> host address. Two inline checks, each one compare: the window of the stack for accesses through rsp, and
// the thread's direct-mapped table for the rest. A function touches the stack, its objects and globals in turn: one "last
// used" window missed most of the time. The last 31 bytes of a window, and a miss, go out of line.
MXI X64Window& mx_slot(X64State& s, uint64_t va) { return s.win[((va >> 20) ^ (va >> 32)) & 4095]; }
static __attribute__((noinline, preserve_all)) uint8_t* mx_tr_slow(X64State& s, uint64_t va, uint64_t n, int w) {
    const X64Window& c = mx_slot(s, va);
    const uint64_t off = va - c.base;
    if (off < c.size && n <= c.size - off) return (uint8_t*)(va + c.delta);
    return s.translate(&s, va, n, w);
}
static __attribute__((noinline, preserve_all)) uint8_t* mx_trs_slow(X64State& s, uint64_t va, uint64_t n, int w) {
    uint8_t* const p = mx_tr_slow(s, va, n, w);
    const X64Window& c = mx_slot(s, va); // read after the hook, which may have dropped every window
    const uint64_t off = va - c.base;
    if (p && off < c.size && n <= c.size - off) s.stk = c;
    return p;
}
MXI uint8_t* mx_tr(X64State& s, uint64_t va, uint64_t n, int w) {
    const X64Window& c = mx_slot(s, va);
    if (__builtin_expect(va - c.base < c.lim, 1)) return (uint8_t*)(va + c.delta);
    return mx_tr_slow(s, va, n, w);
}
// mx_tr for any length (its window check stands for accesses of up to 32 bytes).
MXI uint8_t* mx_trn(X64State& s, uint64_t va, uint64_t n, int w) {
    const X64Window& c = mx_slot(s, va);
    const uint64_t o = va - c.base;
    if (o < c.lim && n <= c.lim - o) return (uint8_t*)(va + c.delta);
    return mx_tr_slow(s, va, n, w);
}
// Guest memory order. x86 keeps every load after the loads before it and every store after all of them (TSO); ARM64 does
// not. MX_ORDER 1 (default): acquire loads and release stores (LDAPR / STLR), which only leave store -> load free, as x86
// does. They fault across a 16-byte boundary, so those accesses, and 16-byte vectors, use a plain access and a barrier.
// 0: plain accesses, for guest threads that run one at a time (measurements only).
#ifndef MX_ORDER
#define MX_ORDER 1
#endif
#define MX_PLAIN(T, W) \
    MXI uint64_t mx_ldp##W(const uint8_t* p) { T v; __builtin_memcpy(&v, p, sizeof v); return v; } \
    MXI void mx_stp##W(uint8_t* p, uint64_t v) { const T x = (T)v; __builtin_memcpy(p, &x, sizeof x); }
MX_PLAIN(uint8_t, 8)
MX_PLAIN(uint16_t, 16)
MX_PLAIN(uint32_t, 32)
MX_PLAIN(uint64_t, 64)
#if MX_ORDER
// k: the address is known to be a multiple of min(size, 8) (a group's check, MX_CK).
#define MX_FITS(p, n) __builtin_expect(((uintptr_t)(p) & 15) <= 16 - (n), 1)
#define MX_ORDERED(T, W) \
    MXI uint64_t mx_ld##W(bool k, const uint8_t* p) { \
        if (sizeof(T) == 1 || k || MX_FITS(p, sizeof(T))) return __atomic_load_n((const T*)p, __ATOMIC_ACQUIRE); \
        const uint64_t v = mx_ldp##W(p); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; } \
    MXI void mx_st##W(bool k, uint8_t* p, uint64_t v) { \
        if (sizeof(T) == 1 || k || MX_FITS(p, sizeof(T))) { __atomic_store_n((T*)p, (T)v, __ATOMIC_RELEASE); return; } \
        __atomic_thread_fence(__ATOMIC_RELEASE); mx_stp##W(p, v); }
#else
#define MX_ORDERED(T, W) \
    MXI uint64_t mx_ld##W(bool, const uint8_t* p) { return mx_ldp##W(p); } \
    MXI void mx_st##W(bool, uint8_t* p, uint64_t v) { mx_stp##W(p, v); }
#endif
MX_ORDERED(uint8_t, 8)
MX_ORDERED(uint16_t, 16)
MX_ORDERED(uint32_t, 32)
MX_ORDERED(uint64_t, 64)
// LOCK and XCHG with memory: one atomic access and a full barrier (LSE acquire + release), on naturally shared bytes. Every
// caller first tests MX_FITS: an operand across a 16-byte boundary (a split lock) leaves for the interpreter.
template <int W> struct mx_ut { typedef uint64_t t; };
template <> struct mx_ut<8> { typedef uint8_t t; };
template <> struct mx_ut<16> { typedef uint16_t t; };
template <> struct mx_ut<32> { typedef uint32_t t; };
#define MX_SPLIT(p, n) (((uintptr_t)(p) & 15) > 16 - (n))
#define MX_AT(name, fn) template <int W> MXI uint64_t name(uint8_t* p, uint64_t v) { \
    typedef typename mx_ut<W>::t T; return fn((T*)p, (T)v, __ATOMIC_SEQ_CST); }
MX_AT(mx_xadd, __atomic_fetch_add)
MX_AT(mx_xsub, __atomic_fetch_sub)
MX_AT(mx_xand, __atomic_fetch_and)
MX_AT(mx_xor_, __atomic_fetch_or)
MX_AT(mx_xxor, __atomic_fetch_xor)
MX_AT(mx_xchg, __atomic_exchange_n)
// Compare and swap; `e` gets the value found. A CASAL that fails is no barrier on ARM64, while x86's always is.
template <int W> MXI bool mx_cas(uint8_t* p, uint64_t& e, uint64_t v) {
    typedef typename mx_ut<W>::t T; T x = (T)e;
    const bool ok = __atomic_compare_exchange_n((T*)p, &x, (T)v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (__builtin_expect(!ok, 0)) __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e = x; return ok;
}
// rep stos: ordered against what comes before and after it, not inside (as the processor's fast strings).
template <int W> static __attribute__((noinline)) void mx_fill(uint8_t* p, uint64_t v, uint64_t n) {
    if (!n) return;
    if (MX_ORDER) __atomic_thread_fence(__ATOMIC_RELEASE);
    if (W == 8 || (uint8_t)v * 0x0101010101010101ull << (64 - W) == v << (64 - W)) __builtin_memset(p, (int)(uint8_t)v, n * (W / 8));
    else for (uint64_t i = 0; i < n; ++i) __builtin_memcpy(p + i * (W / 8), &v, W / 8);
    if (MX_ORDER) __atomic_thread_fence(__ATOMIC_RELEASE);
}
// SSE: xmm i is the low 16 bytes of s.ymm + 32 * i (the interpreter's registers); clang vector types.
typedef uint64_t mxq __attribute__((vector_size(16)));
typedef uint32_t mxd __attribute__((vector_size(16)));
typedef uint16_t mxw __attribute__((vector_size(16)));
typedef uint8_t mxb __attribute__((vector_size(16)));
typedef int32_t mxsd __attribute__((vector_size(16)));
typedef int16_t mxsw __attribute__((vector_size(16)));
typedef int8_t mxsb __attribute__((vector_size(16)));
typedef uint64_t mxqu __attribute__((vector_size(16), aligned(8), may_alias)); // in s.ymm
// The low lane, zeros above (clang makes three instructions of (mxq){v, 0} for a 32-bit v).
MXI mxq mx_q32(uint64_t v) { mxq r; __asm__("fmov %d0, %1" : "=w"(r) : "r"(v)); return r; }
#define mx_xw(r, ...) r = (__VA_ARGS__)
#define mx_xzw(x, y, ...) x = (__VA_ARGS__), y = (mxq){0, 0}
#if MX_ORDER // two ordered halves: x86 promises no more for 16 bytes, and a barrier per access is ~14x slower in a copy loop
MXI mxq mx_vl(bool k, const uint8_t* p) {
    if (k || __builtin_expect(((uintptr_t)p & 7) == 0, 1)) { const uint64_t a = __atomic_load_n((const uint64_t*)p, __ATOMIC_ACQUIRE), b = __atomic_load_n((const uint64_t*)(p + 8), __ATOMIC_ACQUIRE); return (mxq){a, b}; }
    mxq v; __builtin_memcpy(&v, p, 16); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; }
MXI void mx_vs(bool k, uint8_t* p, mxq v) {
    if (k || __builtin_expect(((uintptr_t)p & 7) == 0, 1)) { __atomic_store_n((uint64_t*)p, v[0], __ATOMIC_RELEASE); __atomic_store_n((uint64_t*)(p + 8), v[1], __ATOMIC_RELEASE); return; }
    __atomic_thread_fence(__ATOMIC_RELEASE); __builtin_memcpy(p, &v, 16); }
#else
MXI mxq mx_vl(bool, const uint8_t* p) { mxq v; __builtin_memcpy(&v, p, 16); return v; }
MXI void mx_vs(bool, uint8_t* p, mxq v) { __builtin_memcpy(p, &v, 16); }
#endif
// AVX: bits 255:128 of ymm i; a 128-bit VEX write zeroes them (mx_xz).
static __attribute__((noinline, preserve_all)) void mx_vzu(X64State& s) { for (int i = 0; i < 16; ++i) { volatile uint64_t* p = (volatile uint64_t*)(s.ymm + 32 * i + 16); p[0] = 0; p[1] = 0; } }
static __attribute__((noinline, preserve_all)) void mx_vza(X64State& s) { for (int i = 0; i < 64; ++i) ((volatile uint64_t*)s.ymm)[i] = 0; }
// Float arithmetic as Interp::Simd does it: the host IEEE operation (round to nearest even, denormals kept),
// then x86 NaN rules: a NaN result takes the first NaN source, quieted, else the negative default QNaN.
typedef float mxf __attribute__((vector_size(16)));
typedef double mxdf __attribute__((vector_size(16)));
MXI mxq mx_nanps(mxf r, mxf a, mxf b) {
    const mxd rn = (mxd)(r != r), an = (mxd)(a != a), bn = (mxd)(b != b);
    const mxd qa = (mxd)a | 0x00400000u, qb = (mxd)b | 0x00400000u;
    const mxd fix = (an & qa) | (~an & ((bn & qb) | (~bn & 0xFFC00000u)));
    return (mxq)((rn & fix) | (~rn & (mxd)r));
}
MXI mxq mx_nanpd(mxdf r, mxdf a, mxdf b) {
    const mxq rn = (mxq)(r != r), an = (mxq)(a != a), bn = (mxq)(b != b);
    const mxq qa = (mxq)a | 0x0008000000000000ull, qb = (mxq)b | 0x0008000000000000ull;
    const mxq fix = (an & qa) | (~an & ((bn & qb) | (~bn & 0xFFF8000000000000ull)));
    return (rn & fix) | (~rn & (mxq)r);
}
MXI mxq mx_addps(mxq a, mxq b) { return mx_nanps((mxf)a + (mxf)b, (mxf)a, (mxf)b); }
MXI mxq mx_subps(mxq a, mxq b) { return mx_nanps((mxf)a - (mxf)b, (mxf)a, (mxf)b); }
MXI mxq mx_mulps(mxq a, mxq b) { return mx_nanps((mxf)a * (mxf)b, (mxf)a, (mxf)b); }
MXI mxq mx_divps(mxq a, mxq b) { return mx_nanps((mxf)a / (mxf)b, (mxf)a, (mxf)b); }
MXI mxq mx_addpd(mxq a, mxq b) { return mx_nanpd((mxdf)a + (mxdf)b, (mxdf)a, (mxdf)b); }
MXI mxq mx_subpd(mxq a, mxq b) { return mx_nanpd((mxdf)a - (mxdf)b, (mxdf)a, (mxdf)b); }
MXI mxq mx_mulpd(mxq a, mxq b) { return mx_nanpd((mxdf)a * (mxdf)b, (mxdf)a, (mxdf)b); }
MXI mxq mx_divpd(mxq a, mxq b) { return mx_nanpd((mxdf)a / (mxdf)b, (mxdf)a, (mxdf)b); }
// min/max: the first source when it compares less (greater), else the second (NaN, equal or +-0).
MXI mxq mx_minps(mxq a, mxq b) { const mxd m = (mxd)((mxf)a < (mxf)b); return (mxq)((m & (mxd)a) | (~m & (mxd)b)); }
MXI mxq mx_maxps(mxq a, mxq b) { const mxd m = (mxd)((mxf)a > (mxf)b); return (mxq)((m & (mxd)a) | (~m & (mxd)b)); }
MXI mxq mx_minpd(mxq a, mxq b) { const mxq m = (mxq)((mxdf)a < (mxdf)b); return (m & a) | (~m & b); }
MXI mxq mx_maxpd(mxq a, mxq b) { const mxq m = (mxq)((mxdf)a > (mxdf)b); return (m & a) | (~m & b); }
// comiss / ucomiss / comisd / ucomisd (x, y: the raw bits of lane 0): ZF PF CF = 111 unordered, else ZF = equal,
// CF = less; OF SF AF cleared (Interp::Simd clears every arithmetic flag first).
MXI void mx_comis(bool dbl, uint64_t x, uint64_t y, MXF) {
    bool un, lt, eq;
    if (dbl) { double a, b; __builtin_memcpy(&a, &x, 8); __builtin_memcpy(&b, &y, 8); un = a != a || b != b; lt = a < b; eq = a == b; }
    else { const uint32_t u = (uint32_t)x, v = (uint32_t)y; float a, b; __builtin_memcpy(&a, &u, 4); __builtin_memcpy(&b, &v, 4);
           un = a != a || b != b; lt = a < b; eq = a == b; }
    zf = un || eq; cf = un || lt; pf = un; of = false; sf = false; af = false;
}
// cvtsi2ss / cvtsi2sd: lane 0 = the signed integer v converted (host rounding: nearest even), the rest of a.
MXI mxq mx_cvtsi2ss(mxq a, int64_t v) { const float f = (float)v; uint32_t u; __builtin_memcpy(&u, &f, 4); a[0] = (a[0] & ~0xFFFFFFFFull) | u; return a; }
MXI mxq mx_cvtsi2sd(mxq a, int64_t v) { const double f = (double)v; uint64_t u; __builtin_memcpy(&u, &f, 8); a[0] = u; return a; }
typedef int8_t mxsb __attribute__((vector_size(16)));
typedef int16_t mxsw __attribute__((vector_size(16)));
typedef int32_t mxsd __attribute__((vector_size(16)));
typedef int64_t mxsq __attribute__((vector_size(16)));
MXI mxq mx_sel(mxq m, mxq a, mxq b) { return (m & a) | (~m & b); }
MXI mxq mx_sqrtps(mxq b) { return mx_nanps(__builtin_elementwise_sqrt((mxf)b), (mxf)b, (mxf)b); }
MXI mxq mx_sqrtpd(mxq b) { return mx_nanpd(__builtin_elementwise_sqrt((mxdf)b), (mxdf)b, (mxdf)b); }
// Compare predicates 0..15 (16..31 only change signalling).
#define MX_CMP(name, V, I) MXI mxq name(int p, mxq a_, mxq b_) { \
    const V a = (V)a_, b = (V)b_; const I un = (I)(a != a) | (I)(b != b); \
    switch (p) { \
        case 0: return (mxq)(a == b); case 1: return (mxq)(a < b); case 2: return (mxq)(a <= b); case 3: return (mxq)un; \
        case 4: return (mxq)(a != b); case 5: return ~(mxq)(a < b); case 6: return ~(mxq)(a <= b); case 7: return ~(mxq)un; \
        case 8: return (mxq)((I)(a == b) | un); case 9: return ~(mxq)(a >= b); case 10: return ~(mxq)(a > b); case 11: return (mxq){0, 0}; \
        case 12: return (mxq)((I)(a != b) & ~un); case 13: return (mxq)(a >= b); case 14: return (mxq)(a > b); default: return (mxq){~0ull, ~0ull}; \
    } }
MX_CMP(mx_cmpps, mxf, mxsd)
MX_CMP(mx_cmppd, mxdf, mxsq)
// Conversions quiet a NaN and keep its payload, as the host does. To integer: the "indefinite" value out of range.
MXI mxq mx_cvtss2sd(mxq a, mxq b) { mxdf r = (mxdf)a; r[0] = (double)((mxf)b)[0]; return (mxq)r; }
MXI mxq mx_cvtsd2ss(mxq a, mxq b) { mxf r = (mxf)a; r[0] = (float)((mxdf)b)[0]; return (mxq)r; }
MXI mxq mx_cvtps2pd(mxq b) { return (mxq)(mxdf){(double)((mxf)b)[0], (double)((mxf)b)[1]}; }
MXI mxq mx_cvtpd2ps(mxq b) { return (mxq)(mxf){(float)((mxdf)b)[0], (float)((mxdf)b)[1], 0.0f, 0.0f}; }
MXI mxq mx_cvtdq2pd(mxq b) { return (mxq)(mxdf){(double)((mxsd)b)[0], (double)((mxsd)b)[1]}; }
template <int W> MXI uint64_t mx_cvttsd2si(uint64_t x) {
    double v; __builtin_memcpy(&v, &x, 8); v = __builtin_trunc(v);
    if (W == 32) return v < 2147483648.0 && v >= -2147483648.0 ? (uint64_t)(int64_t)v : 0x80000000ull;
    return v < 9223372036854775808.0 && v >= -9223372036854775808.0 ? (uint64_t)(int64_t)v : 1ull << 63;
}
template <int W> MXI uint64_t mx_cvttss2si(uint64_t x) {
    const uint32_t u = (uint32_t)x; float f; __builtin_memcpy(&f, &u, 4); const double d = (double)f; uint64_t y;
    __builtin_memcpy(&y, &d, 8); return mx_cvttsd2si<W>(y);
}
// The same with MXCSR.RC: 0 nearest even, 1 down, 2 up, 3 toward zero.
template <int W> MXI uint64_t mx_cvtsd2si(uint64_t x, uint32_t mxcsr) {
    double v; __builtin_memcpy(&v, &x, 8);
    switch ((mxcsr >> 13) & 3) { case 0: v = __builtin_roundeven(v); break; case 1: v = __builtin_floor(v); break; case 2: v = __builtin_ceil(v); break; default: break; }
    __builtin_memcpy(&x, &v, 8); return mx_cvttsd2si<W>(x);
}
template <int W> MXI uint64_t mx_cvtss2si(uint64_t x, uint32_t mxcsr) {
    const uint32_t u = (uint32_t)x; float f; __builtin_memcpy(&f, &u, 4); const double d = (double)f; uint64_t y;
    __builtin_memcpy(&y, &d, 8); return mx_cvtsd2si<W>(y, mxcsr);
}
MXI mxq mx_cvtps2dq(mxq b, uint32_t mxcsr) {
    const mxd x = (mxd)b; mxd r;
    for (int k = 0; k < 4; ++k) r[k] = (uint32_t)mx_cvtss2si<32>(x[k], mxcsr);
    return (mxq)r;
}
MXI mxq mx_cvtpd2dq(mxq b, uint32_t mxcsr) { return (mxq)(mxd){(uint32_t)mx_cvtsd2si<32>(b[0], mxcsr), (uint32_t)mx_cvtsd2si<32>(b[1], mxcsr), 0, 0}; }
MXI mxq mx_cvttps2dq(mxq b) {
    const mxd x = (mxd)b; mxd r;
    for (int k = 0; k < 4; ++k) r[k] = (uint32_t)mx_cvttss2si<32>(x[k]);
    return (mxq)r;
}
MXI mxq mx_cvttpd2dq(mxq b) { return (mxq)(mxd){(uint32_t)mx_cvttsd2si<32>(b[0]), (uint32_t)mx_cvttsd2si<32>(b[1]), 0, 0}; }
// rcpps / rsqrtps: the table of Intel's processors (and Rosetta) in closed form. The source mantissa is cut to 11 bits (rcp) or
// 10 (rsqrt), the result is the one of the middle of that step, rounded to 12 bits. A denormal source counts as a zero and a
// denormal result becomes one. Interp::Simd does the same (FpApprox).
MXI mxq mx_approx(mxd x, mxd r, mxd neg) {
    const mxd ax = x & 0x7FFFFFFFu, sg = x & 0x80000000u;
    r = (r + 0x400u) & ~0x7FFu;
    r = ((mxd)((r & 0x7F800000u) == 0) & sg) | (~(mxd)((r & 0x7F800000u) == 0) & r);
    const mxd z = (mxd)(ax < 0x00800000u), i = (mxd)(ax == 0x7F800000u), n = (mxd)(ax > 0x7F800000u);
    r = (neg & 0xFFC00000u) | (~neg & r);
    r = (z & (sg | 0x7F800000u)) | (~z & r);
    r = (i & ~neg & sg) | (~(i & ~neg) & r);
    return (mxq)((n & (x | 0x00400000u)) | (~n & r));
}
MXI mxq mx_rcpps(mxq b) {
    const mxd x = (mxd)b;
    const mxf m = (mxf)((x & ~0xFFFu) | 0x800u), q = 1.0f / m, one = {1.0f, 1.0f, 1.0f, 1.0f};
    // One step (mantissa 0x7C0000) lies just below half a unit and the float quotient just on it: cut it instead.
    return mx_approx(x, (mxd)q + (mxd)(__builtin_elementwise_fma(-q, m, one) < 0.0f), (mxd){0, 0, 0, 0});
}
MXI mxq mx_rsqrtps(mxq b) {
    const mxd x = (mxd)b;
    return mx_approx(x, (mxd)(1.0f / __builtin_elementwise_sqrt((mxf)((x & ~0x1FFFu) | 0x1000u))), (mxd)(x > 0x80000000u));
}
template <int M> MXI mxq mx_roundps(mxq b) {
    const mxf v = (mxf)b;
    return (mxq)(M == 0 ? __builtin_elementwise_roundeven(v) : M == 1 ? __builtin_elementwise_floor(v) : M == 2 ? __builtin_elementwise_ceil(v) : __builtin_elementwise_trunc(v));
}
template <int M> MXI mxq mx_roundpd(mxq b) {
    const mxdf v = (mxdf)b;
    return (mxq)(M == 0 ? __builtin_elementwise_roundeven(v) : M == 1 ? __builtin_elementwise_floor(v) : M == 2 ? __builtin_elementwise_ceil(v) : __builtin_elementwise_trunc(v));
}
// dpps / dppd: products chosen by I[7:4] (I[5:4]), added in pairs, the sum where I[3:0] (I[1:0]) says.
#define MX_BIT(I, k) ((I) >> (k) & 1 ? ~0u : 0u)
template <int I> MXI mxq mx_dpps(mxq a, mxq b) {
    const mxd p = (mxd)mx_mulps(a, b) & (mxd){MX_BIT(I, 4), MX_BIT(I, 5), MX_BIT(I, 6), MX_BIT(I, 7)};
    const mxd h = (mxd)mx_addps((mxq)__builtin_shufflevector(p, p, 0, 2, 0, 2), (mxq)__builtin_shufflevector(p, p, 1, 3, 1, 3));
    const mxd r = (mxd)mx_addps((mxq)__builtin_shufflevector(h, h, 0, 0, 0, 0), (mxq)__builtin_shufflevector(h, h, 1, 1, 1, 1));
    return (mxq)(r & (mxd){MX_BIT(I, 0), MX_BIT(I, 1), MX_BIT(I, 2), MX_BIT(I, 3)});
}
template <int I> MXI mxq mx_dppd(mxq a, mxq b) {
    const mxq p = mx_mulpd(a, b) & (mxq){I & 16 ? ~0ull : 0, I & 32 ? ~0ull : 0};
    return mx_addpd(__builtin_shufflevector(p, p, 0, 0), __builtin_shufflevector(p, p, 1, 1)) & (mxq){I & 1 ? ~0ull : 0, I & 2 ? ~0ull : 0};
}
MXI uint64_t mx_movmskps(mxq a) { return (a[0] >> 31 & 1) | (a[0] >> 62 & 2) | (a[1] >> 29 & 4) | (a[1] >> 60 & 8); }
MXI uint64_t mx_movmskpd(mxq a) { return (a[0] >> 63) | (a[1] >> 62 & 2); }
MXI mxq mx_packusdw(mxq a, mxq b) {
    const mxsd lo = (mxsd)a & ~((mxsd)a < 0), hi = (mxsd)b & ~((mxsd)b < 0), m = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
    const mxsd l = (lo & (lo < m)) | (m & ~(lo < m)), h = (hi & (hi < m)) | (m & ~(hi < m));
    return (mxq)__builtin_shufflevector((mxw)l, (mxw)h, 0, 2, 4, 6, 8, 10, 12, 14);
}
MXI mxq mx_packssdw(mxq a, mxq b) {
    const mxsd hi = {32767, 32767, 32767, 32767}, lo = {-32768, -32768, -32768, -32768};
    const mxsd x = __builtin_elementwise_max(__builtin_elementwise_min((mxsd)a, hi), lo), y = __builtin_elementwise_max(__builtin_elementwise_min((mxsd)b, hi), lo);
    return (mxq)__builtin_shufflevector((mxw)x, (mxw)y, 0, 2, 4, 6, 8, 10, 12, 14);
}
MXI mxq mx_packb(mxq a, mxq b, int16_t l, int16_t h) {
    const mxsw hi = {h, h, h, h, h, h, h, h}, lo = {l, l, l, l, l, l, l, l};
    const mxsw x = __builtin_elementwise_max(__builtin_elementwise_min((mxsw)a, hi), lo), y = __builtin_elementwise_max(__builtin_elementwise_min((mxsw)b, hi), lo);
    return (mxq)__builtin_shufflevector((mxb)x, (mxb)y, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);
}
MXI mxq mx_packsswb(mxq a, mxq b) { return mx_packb(a, b, -128, 127); }
MXI mxq mx_packuswb(mxq a, mxq b) { return mx_packb(a, b, 0, 255); }
typedef uint32_t mxd8 __attribute__((vector_size(32)));
typedef int32_t mxsd8 __attribute__((vector_size(32)));
MXI mxq mx_pmulhuw(mxq a, mxq b) { return (mxq)__builtin_convertvector((__builtin_convertvector((mxw)a, mxd8) * __builtin_convertvector((mxw)b, mxd8)) >> 16, mxw); }
MXI mxq mx_pmulhw(mxq a, mxq b) { return (mxq)__builtin_convertvector((__builtin_convertvector((mxsw)a, mxsd8) * __builtin_convertvector((mxsw)b, mxsd8)) >> 16, mxsw); }
// ptest: z = the bits of both, c = the bits of the source missing in the first operand.
MXI void mx_ptest(mxq z, mxq c, MXF) { zf = (z[0] | z[1]) == 0; cf = (c[0] | c[1]) == 0; of = false; sf = false; af = false; pf = false; }
// div / idiv of hi:lo by d: false = #DE.
template <int W> MXI bool mx_div(uint64_t hi, uint64_t lo, uint64_t d, uint64_t& q, uint64_t& m) {
    if (d == 0 || hi >= d) return false;
    if (W == 64) {
        if (hi == 0) { q = lo / d; m = lo % d; return true; }
        const unsigned __int128 n = ((unsigned __int128)hi << 64) | lo;
        q = (uint64_t)(n / d); m = (uint64_t)(n % d); return true;
    }
    const uint64_t n = (hi << (W & 63)) | lo;
    q = n / d; m = n - q * d; return true;
}
template <int W> MXI bool mx_idiv(uint64_t hi, uint64_t lo, uint64_t dv, uint64_t& q, uint64_t& m) {
    const int64_t d = (int64_t)(dv << (64 - W)) >> (64 - W);
    if (d == 0) return false;
    if (W == 64) {
        if (hi == (uint64_t)((int64_t)lo >> 63) && d != -1) { q = (uint64_t)((int64_t)lo / d); m = (uint64_t)((int64_t)lo % d); return true; }
        const __int128 n = (__int128)(((unsigned __int128)hi << 64) | lo);
        if (d == -1) { if (n != (__int128)(int64_t)lo || lo == 1ull << 63) return false; q = 0 - lo; m = 0; return true; }
        const __int128 r = n / d;
        if (r != (__int128)(int64_t)r) return false;
        q = (uint64_t)r; m = (uint64_t)(n % d); return true;
    }
    const uint64_t u = (hi << (W & 63)) | lo;
    const int64_t n = W == 32 ? (int64_t)u : (int64_t)(int32_t)(uint32_t)u;
    if (d == -1 && n == INT64_MIN) return false;
    const int64_t r = n / d;
    if (r != (int64_t)((uint64_t)r << (64 - W)) >> (64 - W)) return false;
    q = (uint64_t)r; m = (uint64_t)(n - r * d); return true;
}
// Scalar ss/sd: lane 0 of r, the rest of a.
MXI mxq mx_ss(mxq r, mxq a) { return (mxq)__builtin_shufflevector((mxd)r, (mxd)a, 0, 5, 6, 7); }
MXI mxq mx_sd(mxq r, mxq a) { return __builtin_shufflevector(r, a, 0, 3); }
static __attribute__((noinline)) mxq mx_pshufb(mxq a, mxq b) {
    const mxb x = (mxb)a, i = (mxb)b; mxb r;
    for (int k = 0; k < 16; ++k) r[k] = (i[k] & 0x80) ? 0 : x[i[k] & 15];
    return (mxq)r;
}
MXI uint64_t mx_pmovmskb(mxq a) {
    const mxb x = (mxb)a; uint64_t r = 0;
    for (int k = 0; k < 16; ++k) r |= (uint64_t)(x[k] >> 7) << k;
    return r;
}
template <int W> MXI uint64_t mxM() { return W == 64 ? ~0ull : ((1ull << (W & 63)) - 1); }
template <int W> MXI uint64_t mxS() { return 1ull << (W - 1); }
template <int W> MXI int64_t mx_sx(uint64_t v) { return (int64_t)(v << (64 - W)) >> (64 - W); }
template <int W> MXI void mx_szp(uint64_t r, bool& pf, bool& zf, bool& sf) {
    zf = (r & mxM<W>()) == 0; sf = (r & mxS<W>()) != 0; pf = !(__builtin_popcount((unsigned)(r & 0xFF)) & 1);
}
template <int W> MXI uint64_t mx_add(uint64_t a, uint64_t b, bool c, MXF) {
    const uint64_t M = mxM<W>(); a &= M; b &= M; const uint64_t r = (a + b + (c ? 1 : 0)) & M;
    cf = c ? (r <= a) : (r < a); of = ((a ^ r) & (b ^ r) & mxS<W>()) != 0; af = ((a ^ b ^ r) & 0x10) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_sub(uint64_t a, uint64_t b, bool c, MXF) {
    const uint64_t M = mxM<W>(); a &= M; b &= M; const uint64_t r = (a - b - (c ? 1 : 0)) & M;
    cf = c ? (a <= b) : (a < b); of = ((a ^ b) & (a ^ r) & mxS<W>()) != 0; af = ((a ^ b ^ r) & 0x10) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_logic(uint64_t r, MXF) {
    r &= mxM<W>(); cf = false; of = false; af = false; mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_alu(int op, uint64_t a, uint64_t b, MXF) {
    switch (op) {
        case 0: return mx_add<W>(a, b, false, MXFA);
        case 1: return mx_logic<W>(a | b, MXFA);
        case 2: return mx_add<W>(a, b, cf, MXFA);
        case 3: return mx_sub<W>(a, b, cf, MXFA);
        case 4: return mx_logic<W>(a & b, MXFA);
        case 6: return mx_logic<W>(a ^ b, MXFA);
        default: return mx_sub<W>(a, b, false, MXFA);
    }
}
template <int W> MXI uint64_t mx_inc(uint64_t a, MXF) {
    a &= mxM<W>(); const uint64_t r = (a + 1) & mxM<W>(); of = r == mxS<W>(); af = ((a ^ 1 ^ r) & 0x10) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_dec(uint64_t a, MXF) {
    a &= mxM<W>(); const uint64_t r = (a - 1) & mxM<W>(); of = a == mxS<W>(); af = ((a ^ 1 ^ r) & 0x10) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_neg(uint64_t a, MXF) {
    a &= mxM<W>(); const uint64_t r = (0 - a) & mxM<W>(); cf = a != 0; of = a == mxS<W>(); af = ((a ^ r) & 0x10) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_shift(int op, uint64_t v, unsigned cnt, MXF) {
    const uint64_t M = mxM<W>(); v &= M;
    const unsigned c = cnt & (W == 64 ? 63u : 31u);
    if (c == 0) return v;
    uint64_t r;
    switch (op) {
        case 0: { const unsigned k = c % W; r = k ? ((v << k) | (v >> ((W - k) & 63))) & M : v;
                  cf = (r & 1) != 0; of = (((r >> (W - 1)) & 1) != 0) != cf; return r; }
        case 1: { const unsigned k = c % W; r = k ? ((v >> k) | (v << ((W - k) & 63))) & M : v;
                  cf = ((r >> (W - 1)) & 1) != 0; of = (((r >> (W - 1)) ^ (r >> (W - 2))) & 1) != 0; return r; }
        case 4: case 6:
            r = (c >= 64 ? 0 : (v << c)) & M;
            cf = c <= (unsigned)W && ((v >> ((W - c) & 63)) & 1);
            of = (((r >> (W - 1)) & 1) != 0) != cf; break;
        case 5:
            r = v >> c; cf = ((v >> (c - 1)) & 1) != 0; of = ((v >> (W - 1)) & 1) != 0; break;
        default: { const int64_t sv = mx_sx<W>(v); r = (uint64_t)(sv >> c) & M; cf = ((sv >> (c - 1)) & 1) != 0; of = false; break; }
    }
    mx_szp<W>(r, pf, zf, sf); return r;
}
// shld / shrd of d by c < W bits taken from v (c == 0: nothing changes). AF stays as it was.
template <int W> MXI uint64_t mx_shd(bool left, uint64_t d, uint64_t v, unsigned c, MXF) {
    if (c == 0) return d;
    const uint64_t r = (left ? (d << c) | (v >> (W - c)) : (d >> c) | (v << (W - c))) & mxM<W>();
    cf = (left ? d >> (W - c) : d >> (c - 1)) & 1; of = ((r ^ d) & mxS<W>()) != 0;
    mx_szp<W>(r, pf, zf, sf); return r;
}
template <int W> MXI uint64_t mx_imul(uint64_t a, uint64_t b, MXF) {
    const __int128 p = (__int128)mx_sx<W>(a) * (__int128)mx_sx<W>(b);
    const uint64_t r = (uint64_t)p & mxM<W>();
    cf = of = ((__int128)mx_sx<W>(r) != p); mx_szp<W>(r, pf, zf, sf); return r;
}
#define MX_LOADF() { const uint64_t f_ = s.rflags; cf = f_ & 1; pf = (f_ >> 2) & 1; af = (f_ >> 4) & 1; zf = (f_ >> 6) & 1; sf = (f_ >> 7) & 1; of = (f_ >> 11) & 1; }
// Guest registers are locals of the function (r, x: bits 127:0 of ymm, y: bits 255:128), so they live in host registers: as
// memory they were read and written again around every guest access, which is atomic and nothing moves across it. The emitter
// (KeepRegisters) writes back at each exit and call the ones changed since the last time (G, GX, GY) and reads after it the
// ones still used (R, RX, RY). The flags are locals too: MX_SPILL packs them, MX_LOAD reloads them. Every exit spills and
// returns on its own: one shared exit block merging thousands of edges made clang's register allocator and value propagation
// take minutes per big function.
#define MX_LOAD() MX_LOADF()
#define MX_SPILL() s.rflags = (s.rflags & ~0x8D5ull) | (uint64_t)cf | ((uint64_t)pf << 2) | ((uint64_t)af << 4) | ((uint64_t)zf << 6) | ((uint64_t)sf << 7) | ((uint64_t)of << 11)
#define GN s.icount = n_;
#define RN n_ = s.icount;
#define G0 s.gpr[0] = r0;
#define R0 r0 = s.gpr[0];
#define GX0 *(mxqu*)(s.ymm + 0) = x0;
#define RX0 x0 = *(const mxqu*)(s.ymm + 0);
#define GY0 *(mxqu*)(s.ymm + 16) = y0;
#define RY0 y0 = *(const mxqu*)(s.ymm + 16);
#define G1 s.gpr[1] = r1;
#define R1 r1 = s.gpr[1];
#define GX1 *(mxqu*)(s.ymm + 32) = x1;
#define RX1 x1 = *(const mxqu*)(s.ymm + 32);
#define GY1 *(mxqu*)(s.ymm + 48) = y1;
#define RY1 y1 = *(const mxqu*)(s.ymm + 48);
#define G2 s.gpr[2] = r2;
#define R2 r2 = s.gpr[2];
#define GX2 *(mxqu*)(s.ymm + 64) = x2;
#define RX2 x2 = *(const mxqu*)(s.ymm + 64);
#define GY2 *(mxqu*)(s.ymm + 80) = y2;
#define RY2 y2 = *(const mxqu*)(s.ymm + 80);
#define G3 s.gpr[3] = r3;
#define R3 r3 = s.gpr[3];
#define GX3 *(mxqu*)(s.ymm + 96) = x3;
#define RX3 x3 = *(const mxqu*)(s.ymm + 96);
#define GY3 *(mxqu*)(s.ymm + 112) = y3;
#define RY3 y3 = *(const mxqu*)(s.ymm + 112);
#define G4 s.gpr[4] = r4;
#define R4 r4 = s.gpr[4];
#define GX4 *(mxqu*)(s.ymm + 128) = x4;
#define RX4 x4 = *(const mxqu*)(s.ymm + 128);
#define GY4 *(mxqu*)(s.ymm + 144) = y4;
#define RY4 y4 = *(const mxqu*)(s.ymm + 144);
#define G5 s.gpr[5] = r5;
#define R5 r5 = s.gpr[5];
#define GX5 *(mxqu*)(s.ymm + 160) = x5;
#define RX5 x5 = *(const mxqu*)(s.ymm + 160);
#define GY5 *(mxqu*)(s.ymm + 176) = y5;
#define RY5 y5 = *(const mxqu*)(s.ymm + 176);
#define G6 s.gpr[6] = r6;
#define R6 r6 = s.gpr[6];
#define GX6 *(mxqu*)(s.ymm + 192) = x6;
#define RX6 x6 = *(const mxqu*)(s.ymm + 192);
#define GY6 *(mxqu*)(s.ymm + 208) = y6;
#define RY6 y6 = *(const mxqu*)(s.ymm + 208);
#define G7 s.gpr[7] = r7;
#define R7 r7 = s.gpr[7];
#define GX7 *(mxqu*)(s.ymm + 224) = x7;
#define RX7 x7 = *(const mxqu*)(s.ymm + 224);
#define GY7 *(mxqu*)(s.ymm + 240) = y7;
#define RY7 y7 = *(const mxqu*)(s.ymm + 240);
#define G8 s.gpr[8] = r8;
#define R8 r8 = s.gpr[8];
#define GX8 *(mxqu*)(s.ymm + 256) = x8;
#define RX8 x8 = *(const mxqu*)(s.ymm + 256);
#define GY8 *(mxqu*)(s.ymm + 272) = y8;
#define RY8 y8 = *(const mxqu*)(s.ymm + 272);
#define G9 s.gpr[9] = r9;
#define R9 r9 = s.gpr[9];
#define GX9 *(mxqu*)(s.ymm + 288) = x9;
#define RX9 x9 = *(const mxqu*)(s.ymm + 288);
#define GY9 *(mxqu*)(s.ymm + 304) = y9;
#define RY9 y9 = *(const mxqu*)(s.ymm + 304);
#define G10 s.gpr[10] = r10;
#define R10 r10 = s.gpr[10];
#define GX10 *(mxqu*)(s.ymm + 320) = x10;
#define RX10 x10 = *(const mxqu*)(s.ymm + 320);
#define GY10 *(mxqu*)(s.ymm + 336) = y10;
#define RY10 y10 = *(const mxqu*)(s.ymm + 336);
#define G11 s.gpr[11] = r11;
#define R11 r11 = s.gpr[11];
#define GX11 *(mxqu*)(s.ymm + 352) = x11;
#define RX11 x11 = *(const mxqu*)(s.ymm + 352);
#define GY11 *(mxqu*)(s.ymm + 368) = y11;
#define RY11 y11 = *(const mxqu*)(s.ymm + 368);
#define G12 s.gpr[12] = r12;
#define R12 r12 = s.gpr[12];
#define GX12 *(mxqu*)(s.ymm + 384) = x12;
#define RX12 x12 = *(const mxqu*)(s.ymm + 384);
#define GY12 *(mxqu*)(s.ymm + 400) = y12;
#define RY12 y12 = *(const mxqu*)(s.ymm + 400);
#define G13 s.gpr[13] = r13;
#define R13 r13 = s.gpr[13];
#define GX13 *(mxqu*)(s.ymm + 416) = x13;
#define RX13 x13 = *(const mxqu*)(s.ymm + 416);
#define GY13 *(mxqu*)(s.ymm + 432) = y13;
#define RY13 y13 = *(const mxqu*)(s.ymm + 432);
#define G14 s.gpr[14] = r14;
#define R14 r14 = s.gpr[14];
#define GX14 *(mxqu*)(s.ymm + 448) = x14;
#define RX14 x14 = *(const mxqu*)(s.ymm + 448);
#define GY14 *(mxqu*)(s.ymm + 464) = y14;
#define RY14 y14 = *(const mxqu*)(s.ymm + 464);
#define G15 s.gpr[15] = r15;
#define R15 r15 = s.gpr[15];
#define GX15 *(mxqu*)(s.ymm + 480) = x15;
#define RX15 x15 = *(const mxqu*)(s.ymm + 480);
#define GY15 *(mxqu*)(s.ymm + 496) = y15;
#define RY15 y15 = *(const mxqu*)(s.ymm + 496);
// Exits (one per memory access and per budget check) call one cold out-of-line routine: packing the flags
// inline at every site was a large share of the module's IR (about 10 % of the compile time).
static __attribute__((noinline, cold)) int mx_xc(X64State& s, uint64_t rp, uint32_t ic, int code, bool cf, bool pf, bool af,
                                                  bool zf, bool sf, bool of) {
    s.icount += ic; MX_SPILL(); s.rip = rp; return code;
}
// Another thread may zero it to make this one leave (X64HybridExecutor::StopNative): a real load at every check.
#define MX_BUDGET __atomic_load_n(&s.budget, __ATOMIC_RELAXED)
static __attribute__((noinline, cold)) int mx_xn(X64State& s, uint64_t rp, uint32_t ic, int code) { s.icount += ic; s.rip = rp; return code; }
// ret: MX_RF packs the flags; MX_RN does not (they did not change since the last time, or nothing reads them before they change).
#define MX_RF(rp, ic, code) return mx_xc(s, (rp), (ic), (code), MXFA);
#define MX_RN(rp, ic, code) return mx_xn(s, (rp), (ic), (code));
#define MX_X(wb, ret, rp, code) { wb ret(rp, ic_, code) }
#define MX_XB(wb, ret, rp) { wb ret(rp, 0, kX64ExitInterp) }
// Declares v = the host address of [ea, ea + n) or leaves for the interpreter. A statement, not a statement
// expression: clang gives each ({ ... }) result its own temporary, and with the entry switch every one of
// them became phi nodes in hundreds of blocks (300,000 in one AoM function, most of its compile time).
// Only the slow path can fail, so the fast one does not test its result. MX_PDS: the same through rsp.
#define MX_PDW(wb, ret, v, ea, n, w, rp, win_, slow_) const bool v##k = false; uint8_t* v; { const uint64_t mxa_ = (ea); const X64Window& mxw_ = win_; \
    if (__builtin_expect(mxa_ - mxw_.base < mxw_.lim, 1)) v = (uint8_t*)(mxa_ + mxw_.delta); \
    else { v = slow_(s, mxa_, (n), (w)); if (__builtin_expect(v == 0, 0)) MX_X(wb, ret, rp, kX64ExitInterp) } }
// A group's check: d = the window's delta if [a, a + span) lies in it and the base is aligned, else 0. MX_CM: only if d is not known.
#define MX_CK(d, a, span, al, win_) { const uint64_t a_ = (a); const X64Window& w_ = win_; const uint64_t o_ = a_ - w_.base; \
    d = __builtin_expect((al) && o_ < w_.lim && o_ + (span) < w_.lim, 1) ? w_.delta : 0; }
#define MX_CM(d, a, span, al, win_) if (__builtin_expect(d == 0, 0)) { const uint64_t a_ = (a); if (al) d = mx_ck(win_, a_, (span)); }
static __attribute__((noinline, preserve_most)) uint64_t mx_ck(const X64Window& w, uint64_t a, uint64_t span) {
    const uint64_t o = a - w.base;
    return o < w.lim && o + span < w.lim ? w.delta : 0;
}
#define MX_PG(d, al, slow_, wb, ret, v, ea, n, w, rp) uint8_t* v; const bool v##k = (al) && d != 0; \
    if (__builtin_expect(d != 0, 1)) v = (uint8_t*)((ea) + d); \
    else { v = slow_(s, (ea), (n), (w)); if (__builtin_expect(v == 0, 0)) MX_X(wb, ret, rp, kX64ExitInterp) }
#define MX_PD(wb, ret, v, ea, n, w, rp) MX_PDW(wb, ret, v, ea, n, w, rp, mx_slot(s, mxa_), mx_tr_slow)
#define MX_PDS(wb, ret, v, ea, n, w, rp) MX_PDW(wb, ret, v, ea, n, w, rp, s.stk, mx_trs_slow)
)PRE";
    return p;
}

// Distinct targets of IMAGE_REL_BASED_DIR64 (type 10) entries of the base relocation table, as VAs at the
// preferred image base. They are the absolute pointers the loader would fix: vtables, `_initterm` tables,
// callback arrays, and pointers to data.
std::vector<uint64_t> Dir64Targets(const Pe64Image& pe) {
    std::vector<uint64_t> out;
    const Pe64DataDirectory dir = pe.DataDirectory(Pe64Dir::BaseReloc);
    if (!dir.rva || dir.size < 8) return out;
    const uint64_t lo = pe.ImageBase(), hi = lo + pe.SizeOfImage();
    uint32_t off = 0;
    while (off + 8 <= dir.size) {
        uint32_t page = 0, block = 0;
        if (!pe.ReadU32AtRva(dir.rva + off, page) || !pe.ReadU32AtRva(dir.rva + off + 4, block)) break;
        if (block < 8 || off + block > dir.size) break;
        for (uint32_t e = 8; e + 2 <= block; e += 2) {
            uint16_t ent = 0;
            if (!pe.ReadU16AtRva(dir.rva + off + e, ent)) break;
            if ((ent >> 12) != 10) continue; // IMAGE_REL_BASED_DIR64
            uint64_t v = 0;
            if (!pe.ReadU64AtRva(page + (ent & 0xFFF), v)) continue;
            if (v >= lo && v < hi) out.push_back(v);
        }
        off += block;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Speculative decode of a code pointer that no .pdata entry describes: follows the straight-line path from
// va (conditional branches and calls are not followed, only checked to land in code) until a return, a jump
// or an indirect jump. nullptr = looks like code; otherwise why it was rejected (data, padding, traps).
const char* RejectAsCode(const Image& img, uint64_t va) {
    constexpr int kMaxInsns = 64; // a clean run this long is code
    uint64_t a = va;
    for (int n = 0; n < kMaxInsns; ++n) {
        size_t avail = 0;
        const uint8_t* p = img.At(a, avail);
        if (!p) return "runs out of the code section";
        if (avail >= 2 && p[0] == 0 && p[1] == 0) return "zero bytes (data or padding)";
        Insn d;
        if (!Decode(p, avail, a, d) || d.len == 0) return "invalid opcode";
        if (d.map == 0) {
            const uint8_t o = d.op;
            if (o == 0xCC) return "int3 (padding)";
            if (o == 0xF4 || o == 0xFA || o == 0xFB || (o >= 0x6C && o <= 0x6F) || (o >= 0xE4 && o <= 0xE7) || (o >= 0xEC && o <= 0xEF))
                return "privileged instruction (data)";
        }
        uint64_t t = 0;
        switch (Classify(d, t)) {
            case Flow::Ret: case Flow::JmpInd:
                return nullptr;
            case Flow::Jmp:
                return img.IsCode(t) ? nullptr : "jump out of code";
            case Flow::Jcc: case Flow::Loop: case Flow::Call:
                if (!img.IsCode(t)) return "branch out of code";
                break;
            case Flow::Exit:
                return "trap before any terminator";
            case Flow::CallInd: case Flow::Normal:
                break;
        }
        a = d.Next();
    }
    return nullptr;
}

// Why a DIR64 target in code is not taken as a root; nullptr = taken (or already a root).
const char* RelocRootVerdict(const Pe64Image& pe, const Image& img, uint64_t va) {
    if (!img.IsCode(va)) return "not in an executable section";
    uint32_t rva = 0;
    if (pe.VaToRva(va, rva)) {
        if (const Pe64RuntimeFunction* rf = pe.FindRuntimeFunction(rva); rf && rf->begin_rva != rva)
            return "inside a .pdata function (not its start)";
    }
    return RejectAsCode(img, va);
}

void BuildRoots(const Pe64Image& pe, const Image& img, const X64LiftOptions& opt, Roots& roots, X64LiftStats& st) {
    const uint64_t base = pe.ImageBase();
    st.pdata_entries = static_cast<uint32_t>(pe.RuntimeFunctions().size());
    if (opt.use_pdata) {
        for (const auto& rf : pe.RuntimeFunctions()) {
            const uint64_t b = base + rf.begin_rva, e = base + rf.end_rva;
            if (e <= b || !img.IsCode(b)) continue;
            auto& end = roots.range[b];
            end = std::max(end, e);
            roots.pdata.insert(b);
        }
    }
    auto add = [&](uint64_t va) {
        if (img.IsCode(va) && !roots.range.count(va)) roots.range[va] = 0;
    };
    add(pe.EntryPointVa());
    for (const auto& ex : pe.Exports()) {
        if (ex.forwarder.empty() && ex.rva) add(base + ex.rva);
    }
    for (uint64_t cb : pe.Tls().callbacks) add(cb);
    for (uint64_t r : opt.extra_roots) add(r);
    // Code pointers in data (DIR64 relocations): leaf initializers reached only through `_initterm`,
    // virtual methods, callbacks. Checked against .pdata and decoded speculatively, since most targets are
    // data (strings, tables) and some point into the middle of functions.
    std::vector<uint64_t> cand;
    for (uint64_t v : Dir64Targets(pe)) {
        if (!img.IsCode(v)) continue;
        ++st.reloc_targets;
        if (opt.use_relocs && !roots.range.count(v)) cand.push_back(v);
    }
    if (cand.empty()) return;
    std::vector<uint8_t> verdict(cand.size(), 0); // 0 taken, 1 inside .pdata, 2 not code
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    const unsigned nthreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    for (unsigned t = 0; t < nthreads; ++t) {
        pool.emplace_back([&]() {
            for (size_t i; (i = next.fetch_add(1)) < cand.size();) {
                const char* why = RelocRootVerdict(pe, img, cand[i]);
                verdict[i] = !why ? 0 : (std::strncmp(why, "inside", 6) == 0 ? 1 : 2);
            }
        });
    }
    for (auto& t : pool) t.join();
    for (size_t i = 0; i < cand.size(); ++i) {
        if (verdict[i] == 1) ++st.relocs_inside_pdata;
        else if (verdict[i] == 2) ++st.relocs_not_code;
        else {
            roots.range[cand[i]] = 0;
            roots.relocs.insert(cand[i]);
            ++st.roots_from_relocs;
        }
    }
}

// Phase 1: decode every root (in parallel), follow call targets into code without .pdata.
void CollectRoots(const Pe64Image& pe, const Image& img, const X64LiftOptions& opt, Roots& roots, X64LiftStats& st) {
    BuildRoots(pe, img, opt, roots, st);
    std::set<uint64_t> lea_seen; // lea targets already judged
    std::vector<uint64_t> todo;
    for (const auto& [va, end] : roots.range) todo.push_back(va);
    const unsigned nthreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    while (!todo.empty()) {
        std::vector<std::vector<uint64_t>> found(todo.size()), leas(todo.size());
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < nthreads; ++t) {
            pool.emplace_back([&]() {
                FnCode f;
                for (size_t i; (i = next.fetch_add(1)) < todo.size();) {
                    if (DecodeFunction(img, roots, todo[i], opt.max_instructions_per_function, f)) {
                        found[i] = std::move(f.calls);
                        leas[i] = std::move(f.lea_targets);
                    }
                }
            });
        }
        for (auto& t : pool) t.join();
        std::vector<uint64_t> next_todo;
        if (opt.follow_calls) {
            for (const auto& calls : found) {
                for (uint64_t c : calls) {
                    if (roots.range.count(c) || !img.IsCode(c)) continue;
                    roots.range[c] = 0;
                    roots.calls.insert(c);
                    ++st.roots_from_calls;
                    next_todo.push_back(c);
                }
            }
        }
        // Function pointers built with `lea reg, [rip+x]` (qsort comparators, thread starts, callbacks): same
        // checks as relocation targets, since a lea may also name data or a label inside a function.
        if (opt.follow_lea_targets) {
            for (const auto& v : leas) {
                for (uint64_t c : v) {
                    if (roots.range.count(c) || lea_seen.count(c)) continue;
                    lea_seen.insert(c);
                    if (RelocRootVerdict(pe, img, c)) continue;
                    roots.range[c] = 0;
                    roots.leas.insert(c);
                    ++st.roots_from_lea;
                    next_todo.push_back(c);
                }
            }
        }
        todo.swap(next_todo);
    }
}

// The bytes to lift: options.code_image (a decrypted snapshot) or the file. nullptr + error if they disagree.
const Pe64Image* CodeImage(const Pe64Image& pe, const X64LiftOptions& opt, std::string& error) {
    if (!opt.code_image) return &pe;
    const Pe64Image& c = *opt.code_image;
    bool same = c.ImageBase() == pe.ImageBase() && c.Sections().size() == pe.Sections().size();
    for (size_t i = 0; same && i < c.Sections().size(); ++i) {
        same = c.Sections()[i].virtual_address == pe.Sections()[i].virtual_address &&
               c.Sections()[i].raw_size == pe.Sections()[i].raw_size;
    }
    if (!same) {
        error = "code image has another image base or section layout than the exe";
        return nullptr;
    }
    return &c;
}

} // namespace

// ---------------------------------------------------------------------------------------------
uint64_t X64Lifter::HashBytes(const uint8_t* p, size_t n, uint64_t seed) {
    uint64_t h = seed ^ (n * 0x9E3779B97F4A7C15ull);
    size_t i = 0;
    if (n >= 64) { // four lanes at once: the bytes of code on writable pages are compared at every entry
        uint64_t l[4] = {h, h ^ 0x9E3779B97F4A7C15ull, h ^ 0xC2B2AE3D27D4EB4Full, h ^ 0x165667B19E3779F9ull};
        for (; i + 32 <= n; i += 32) {
            uint64_t v[4];
            std::memcpy(v, p + i, 32);
            for (int k = 0; k < 4; ++k) {
                l[k] = (l[k] ^ v[k]) * 0x100000001B3ull;
                l[k] ^= l[k] >> 29;
            }
        }
        for (const uint64_t x : l) {
            h = (h ^ x) * 0x100000001B3ull;
            h ^= h >> 29;
        }
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 32;
    return h;
}

uint64_t X64Lifter::ImageCodeHash(const Pe64Image& pe) {
    Image img(pe);
    uint64_t h = HashBytes(nullptr, 0, pe.ImageBase());
    for (const auto& s : img.Sections()) h = HashBytes(s.data, static_cast<size_t>(s.end - s.begin), h ^ s.begin);
    return h;
}

std::string X64Lifter::RuntimePrelude() { return PreludeText(); }

uint32_t X64Lifter::ModuleAbiVersion() {
    static const uint32_t v = [] {
        const std::string t = PreludeText();
        return static_cast<uint32_t>(HashBytes(reinterpret_cast<const uint8_t*>(t.data()), t.size()) & 0xFFFFFFFFu);
    }();
    return v;
}

X64ModuleSources X64Lifter::LiftModule(const Pe64Image& pe, const X64LiftOptions& opt) {
    X64ModuleSources out;
    const Pe64Image* code = CodeImage(pe, opt, out.error);
    if (!code) return out;
    Image img(*code); // identity (ImageCodeHash, image base) stays pe's
    if (img.Sections().empty()) {
        out.error = "no executable section with file data";
        return out;
    }
    X64LiftStats& st = out.stats;
    for (const auto& s : img.Sections()) st.code_bytes += s.end - s.begin;
    Roots roots;
    CollectRoots(pe, img, opt, roots, st);
    const unsigned nthreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));

    // Translated functions: the roots that decode (final root set), in address order.
    std::vector<uint64_t> fns;
    {
        std::vector<uint64_t> all;
        for (const auto& [va, e] : roots.range) all.push_back(va);
        if (opt.max_functions && all.size() > opt.max_functions) all.resize(opt.max_functions);
        st.roots = static_cast<uint32_t>(all.size());
        std::vector<uint8_t> okv(all.size(), 0), big(all.size(), 0);
        std::vector<std::set<uint64_t>> outs(all.size());
        std::vector<size_t> todo(all.size());
        for (size_t i = 0; i < todo.size(); ++i) todo[i] = i;
        std::set<uint64_t> closed; // holders that do not decode from the places others jump to
        while (!todo.empty()) {
            std::atomic<size_t> next{0};
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < nthreads; ++t) {
                pool.emplace_back([&]() {
                    FnCode f;
                    for (size_t k; (k = next.fetch_add(1)) < todo.size();) {
                        const size_t i = todo[k];
                        okv[i] = DecodeFunction(img, roots, all[i], opt.max_instructions_per_function, f) ? 1 : 0;
                        big[i] = !okv[i] && f.insns.size() > opt.max_instructions_per_function ? 1 : 0;
                        outs[i] = okv[i] ? std::move(f.out) : std::set<uint64_t>{};
                    }
                });
            }
            for (auto& t : pool) t.join();
            // Entries into the middle of other chunks. A chunk entered in a new place may hold more code, with more such jumps.
            std::set<uint64_t> again;
            for (size_t i : todo) {
                if (!okv[i] && roots.entered.erase(all[i])) { // as it was before
                    closed.insert(all[i]);
                    again.insert(all[i]);
                }
            }
            for (size_t i : todo) {
                for (uint64_t t : outs[i]) {
                    if (roots.range.count(t) || !img.IsCode(t)) continue;
                    const uint64_t h = roots.Holder(t);
                    if (h && !closed.count(h) && roots.entered[h].insert(t).second) again.insert(h);
                }
            }
            todo.clear();
            for (uint64_t h : again) {
                const auto at = std::lower_bound(all.begin(), all.end(), h);
                if (at != all.end() && *at == h) todo.push_back(static_cast<size_t>(at - all.begin()));
            }
        }
        for (const auto& [h, in] : roots.entered) st.inner_entries += static_cast<uint32_t>(in.size());
        for (size_t i = 0; i < all.size(); ++i) {
            if (okv[i]) fns.push_back(all[i]);
            else if (big[i]) ++st.too_big;
            else ++st.empty;
        }
    }
    std::unordered_map<uint64_t, uint32_t> fn_index;
    for (size_t i = 0; i < fns.size(); ++i) fn_index[fns[i]] = static_cast<uint32_t>(i);
    st.functions = static_cast<uint32_t>(fns.size());
    for (uint64_t f : fns) st.pdata_translated += roots.pdata.count(f) ? 1 : 0;

    // Phase 2: emit chunks in parallel.
    out.common_header = PreludeText();
    const size_t per = std::max<size_t>(1, opt.functions_per_chunk);
    const size_t nchunks = (fns.size() + per - 1) / per;
    out.chunks.assign(nchunks, std::string());
    struct FnMeta {
        uint64_t begin = 0, end = 0, hash = 0;
        std::vector<uint64_t> resume;
    };
    std::vector<FnMeta> meta(fns.size());
    std::vector<X64LiftStats> part(nchunks);
    std::vector<std::vector<uint8_t>> decoded(img.Sections().size());
    for (size_t i = 0; i < decoded.size(); ++i) decoded[i].assign(img.Sections()[i].end - img.Sections()[i].begin, 0);
    std::mutex dec_mu;
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < nthreads; ++t) {
        pool.emplace_back([&]() {
            FnCode f;
            for (size_t ci; (ci = next.fetch_add(1)) < nchunks;) {
                std::string body;
                std::set<uint64_t> callees;
                Ctx ctx{img, roots, fn_index, part[ci], callees};
                std::vector<std::pair<uint64_t, uint64_t>> ranges;
                for (size_t k = ci * per; k < std::min(fns.size(), (ci + 1) * per); ++k) {
                    DecodeFunction(img, roots, fns[k], opt.max_instructions_per_function, f);
                    FnEmitter(ctx, f, body).Emit();
                    FnMeta& m = meta[k];
                    m.begin = f.insns.begin()->first;
                    m.end = m.begin;
                    for (const auto& [va, d] : f.insns) {
                        m.end = std::max(m.end, va + static_cast<uint64_t>(std::max(d.len, 1)));
                        if (d.len) ranges.push_back({va, va + static_cast<uint64_t>(d.len)});
                    }
                    size_t avail = 0;
                    const uint8_t* p = img.At(m.begin, avail);
                    m.hash = X64Lifter::HashBytes(p, static_cast<size_t>(std::min<uint64_t>(avail, m.end - m.begin)));
                    m.resume.assign(f.resume.begin(), f.resume.end());
                    m.resume.erase(std::remove_if(m.resume.begin(), m.resume.end(), [&](uint64_t v) { return !f.leaders.count(v); }),
                                   m.resume.end());
                }
                std::string head = "#include \"module_common.hpp\"\n";
                if (body.find("mx_fmap") != std::string::npos) head += kFmaHelpers;
                for (uint64_t c : callees) head += "int F_" + HexName(c) + "(X64State*);\n";
                out.chunks[ci] = head + body;
                std::lock_guard<std::mutex> lock(dec_mu);
                for (const auto& [b, e] : ranges) {
                    for (size_t si = 0; si < img.Sections().size(); ++si) {
                        const auto& s = img.Sections()[si];
                        if (b >= s.begin && b < s.end) {
                            for (uint64_t a = b; a < e && a < s.end; ++a) decoded[si][a - s.begin] = 1;
                        }
                    }
                }
            }
        });
    }
    for (auto& t : pool) t.join();
    for (const auto& p : part) {
        st.instructions += p.instructions;
        st.native += p.native;
        st.stepped += p.stepped;
        st.exits += p.exits;
        for (const auto& [k, v] : p.stepped_opcodes) st.stepped_opcodes[k] += v;
    }
    for (const auto& d : decoded) for (uint8_t v : d) st.decoded_bytes += v;

    // Dispatch: tables and the extern "C" ABI.
    std::vector<std::pair<uint64_t, uint32_t>> entries;
    for (size_t i = 0; i < fns.size(); ++i) {
        for (uint64_t r : meta[i].resume) entries.push_back({r, static_cast<uint32_t>(i)});
    }
    std::sort(entries.begin(), entries.end());
    // One function per entry: the one that starts there, else the first.
    std::vector<std::pair<uint64_t, uint32_t>> uniq;
    for (const auto& e : entries) {
        if (!uniq.empty() && uniq.back().first == e.first) {
            if (fns[e.second] == e.first) uniq.back().second = e.second;
            continue;
        }
        uniq.push_back(e);
    }
    st.leaders = uniq.size();
    std::string ds = "#include \"module_common.hpp\"\n";
    for (uint64_t f : fns) ds += "int F_" + HexName(f) + "(X64State*);\n";
    ds += "static const X64ModuleFunction kFns[] = {\n";
    for (size_t i = 0; i < fns.size(); ++i) {
        ds += "{F_" + HexName(fns[i]) + "," + Hex(meta[i].begin) + "," + Hex(meta[i].end) + "," + Hex(meta[i].hash) + "},\n";
    }
    if (fns.empty()) ds += "{0,0,0,0}\n";
    ds += "};\nstatic const X64ModuleEntry kEntries[] = {\n";
    for (const auto& [va, fi] : uniq) ds += "{" + Hex(va) + "," + std::to_string(fi) + "u,0},\n";
    if (uniq.empty()) ds += "{0,0,0}\n";
    char tail[1024];
    std::snprintf(tail, sizeof(tail),
                  "};\n#define MX_EXPORT extern \"C\" __attribute__((visibility(\"default\")))\n"
                  "MX_EXPORT uint32_t macky_x64_abi_version() { return %uu; }\n"
                  "MX_EXPORT uint64_t macky_x64_image_base() { return 0x%llxull; }\n"
                  "MX_EXPORT uint64_t macky_x64_image_hash() { return 0x%llxull; }\n"
                  "MX_EXPORT size_t macky_x64_entry_count() { return %zuu; }\n"
                  "MX_EXPORT const X64ModuleEntry* macky_x64_entries() { return kEntries; }\n"
                  "MX_EXPORT size_t macky_x64_function_count() { return %zuu; }\n"
                  "MX_EXPORT const X64ModuleFunction* macky_x64_functions() { return kFns; }\n",
                  ModuleAbiVersion(), static_cast<unsigned long long>(pe.ImageBase()),
                  static_cast<unsigned long long>(ImageCodeHash(pe)), uniq.size(), fns.size());
    ds += tail;
    out.dispatch_source = std::move(ds);
    out.success = true;
    return out;
}

std::string X64Lifter::Explain(const Pe64Image& pe, const X64LiftOptions& opt, const std::vector<uint64_t>& vas) {
    std::string out, err;
    const Pe64Image* code = CodeImage(pe, opt, err);
    if (!code) return "explain: " + err + "\n";
    Image img(*code);
    Roots roots;
    X64LiftStats st;
    CollectRoots(pe, img, opt, roots, st);
    std::set<uint64_t> reloc_targets;
    for (uint64_t v : Dir64Targets(pe)) reloc_targets.insert(v);
    char line[512];
    std::snprintf(line, sizeof(line),
                  "roots %zu: .pdata %zu, call rel32 targets %u, lea targets %u, DIR64 relocation targets %u (of %u in code: %u "
                  "inside .pdata functions, %u not code)\n",
                  roots.range.size(), roots.pdata.size(), st.roots_from_calls, st.roots_from_lea, st.roots_from_relocs, st.reloc_targets,
                  st.relocs_inside_pdata, st.relocs_not_code);
    out += line;
    { // How many of them decode (what LiftModule would translate), without emitting anything.
        std::vector<uint64_t> all;
        for (const auto& [r, e] : roots.range) all.push_back(r);
        std::atomic<size_t> next{0}, ok{0}, big{0};
        std::vector<std::thread> pool;
        const unsigned nthreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
        for (unsigned t = 0; t < nthreads; ++t) {
            pool.emplace_back([&]() {
                FnCode f;
                for (size_t i; (i = next.fetch_add(1)) < all.size();) {
                    if (DecodeFunction(img, roots, all[i], opt.max_instructions_per_function, f)) ++ok;
                    else if (f.insns.size() > opt.max_instructions_per_function) ++big;
                }
            });
        }
        for (auto& t : pool) t.join();
        std::snprintf(line, sizeof(line), "decodable %zu, too big %zu, not decodable at the entry %zu\n", ok.load(), big.load(),
                      all.size() - ok.load() - big.load());
        out += line;
    }
    auto source = [&](uint64_t r) -> const char* {
        if (roots.pdata.count(r)) return ".pdata";
        if (roots.relocs.count(r)) return "DIR64 relocation target";
        if (roots.calls.count(r)) return "call rel32 target";
        if (roots.leas.count(r)) return "RIP-relative lea target";
        if (r == pe.EntryPointVa()) return "entry point";
        return "export / TLS callback / extra";
    };
    for (uint64_t va : vas) {
        std::snprintf(line, sizeof(line), "0x%llx:", static_cast<unsigned long long>(va));
        out += line;
        size_t avail = 0;
        const uint8_t* p = img.At(va, avail);
        if (!p) {
            out += " not in an executable section with file data\n";
            continue;
        }
        out += " bytes";
        for (size_t i = 0; i < std::min<size_t>(avail, 12); ++i) {
            std::snprintf(line, sizeof(line), " %02x", p[i]);
            out += line;
        }
        out += "\n";
        uint32_t rva = 0;
        const Pe64RuntimeFunction* rf = pe.VaToRva(va, rva) ? pe.FindRuntimeFunction(rva) : nullptr;
        if (rf) {
            std::snprintf(line, sizeof(line), "  .pdata: 0x%llx..0x%llx\n", static_cast<unsigned long long>(pe.ImageBase() + rf->begin_rva),
                          static_cast<unsigned long long>(pe.ImageBase() + rf->end_rva));
            out += line;
        } else {
            out += "  .pdata: no entry covers it\n";
        }
        const bool is_reloc = reloc_targets.count(va) != 0;
        if (roots.IsRoot(va)) {
            out += std::string("  root: yes (") + source(va) + ")" + (is_reloc && !roots.relocs.count(va) ? ", also a DIR64 relocation target" : "") + "\n";
        } else {
            out += "  root: no";
            if (is_reloc) {
                const char* why = RelocRootVerdict(pe, img, va);
                out += std::string(" (DIR64 relocation target ") +
                       (!opt.use_relocs ? "but relocation roots are off" : why ? std::string("rejected: ") + why : std::string("?")) + ")";
            } else {
                const char* why = RelocRootVerdict(pe, img, va);
                out += std::string(" (not a DIR64 relocation target; not a call rel32 or lea target of a decoded function") +
                       (why ? std::string("; as code: ") + why : std::string()) + ")";
            }
            out += "\n";
        }
        // Functions whose decoded instructions contain va: the root there, the .pdata function, and the
        // closest roots below it (their range runs up to the next root).
        std::set<uint64_t> cand;
        if (roots.IsRoot(va)) cand.insert(va);
        if (rf) cand.insert(pe.ImageBase() + rf->begin_rva);
        auto it = roots.range.upper_bound(va);
        for (int k = 0; k < 16 && it != roots.range.begin(); ++k) cand.insert((--it)->first);
        bool any = false;
        for (uint64_t r : cand) {
            if (!roots.IsRoot(r)) continue;
            FnCode f;
            const bool ok = DecodeFunction(img, roots, r, opt.max_instructions_per_function, f);
            if (!ok) {
                if (r == va) {
                    out += f.insns.size() > opt.max_instructions_per_function ? "  function: too big (interpreted)\n"
                                                                                 : "  function: not decodable at the entry (encrypted on disk or not code): interpreted\n";
                    any = true;
                }
                continue;
            }
            auto at = f.insns.upper_bound(va);
            if (at == f.insns.begin()) continue;
            --at;
            if (at->first != va && !(at->second.len && at->second.Next() > va)) continue;
            any = true;
            X64LiftStats fs;
            std::set<uint64_t> callees;
            const std::unordered_map<uint64_t, uint32_t> no_index;
            Ctx ctx{img, roots, no_index, fs, callees};
            std::string body;
            FnEmitter(ctx, f, body).Emit();
            uint64_t end = r;
            for (const auto& [a, d] : f.insns) end = std::max(end, a + static_cast<uint64_t>(std::max(d.len, 1)));
            std::snprintf(line, sizeof(line),
                          "  function 0x%llx..0x%llx (%s): %zu instructions, native %llu, step hook %llu, exits %llu, %zu native entries\n",
                          static_cast<unsigned long long>(r), static_cast<unsigned long long>(end), source(r), f.insns.size(),
                          static_cast<unsigned long long>(fs.native), static_cast<unsigned long long>(fs.stepped),
                          static_cast<unsigned long long>(fs.exits), f.resume.size());
            out += line;
            const bool start = at->first == va;
            const bool leader = start && f.leaders.count(va);
            const bool entry = leader && f.resume.count(va);
            out += std::string("    at va: ") + (!start ? "inside an instruction (overlapping code)" : entry ? "instruction start, native entry"
                                                                                       : leader ? "instruction start, block start (not an entry)"
                                                                                                : "instruction start") +
                   (start && at->second.len == 0 ? ", unknown length: exits to the interpreter" : "") + "\n";
            if (!fs.stepped_opcodes.empty()) {
                out += "    step-hook opcodes:";
                for (const auto& [k, v] : fs.stepped_opcodes) {
                    std::snprintf(line, sizeof(line), " [%s]x%llu", k.c_str(), static_cast<unsigned long long>(v));
                    out += line;
                }
                out += "\n";
            }
        }
        if (!any) out += "  function: no translated function contains it (interpreted)\n";
    }
    return out;
}

} // namespace macky
