#include "macky/x86_lifter.hpp"

#include <cstring>
#include <iomanip>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <vector>

namespace macky {

namespace {

uint16_t ReadU16LE(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

int32_t ReadI32LE(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

std::string Hex32(uint32_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::setw(8) << std::setfill('0') << v << "u";
    return oss.str();
}

std::string Hex8Raw(uint32_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::setw(8) << std::setfill('0') << v;
    return oss.str();
}

std::string LabelName(uint32_t va) {
    return "label_" + Hex8Raw(va);
}

std::string SubName(uint32_t va) {
    return "sub_" + Hex8Raw(va);
}

const char* RegName(uint8_t idx) {
    static constexpr const char* kRegs[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    return kRegs[idx & 7u];
}

std::string StateReg(uint8_t idx) {
    return std::string("s.") + RegName(idx);
}

const char* JccConditionExpr(uint8_t cc) {
    switch (cc & 0x0Fu) {
        case 0x2: return "s.cf";
        case 0x3: return "!s.cf";
        case 0x4: return "s.zf";
        case 0x5: return "!s.zf";
        case 0x6: return "(s.cf || s.zf)";
        case 0x7: return "(!s.cf && !s.zf)";
        case 0x8: return "s.sf";
        case 0x9: return "!s.sf";
        case 0xC: return "(s.sf != s.of)";
        case 0xD: return "(s.sf == s.of)";
        case 0xE: return "(s.zf || (s.sf != s.of))";
        case 0xF: return "(!s.zf && (s.sf == s.of))";
        default: return nullptr;
    }
}

struct ModRmDecoded {
    uint8_t mod = 0;
    uint8_t reg = 0;
    uint8_t rm = 0;
    uint32_t extra_bytes = 0; // bytes starting at modrm (includes modrm, sib, disp)
    std::string addr_expr;    // valid when mod != 3
};

bool DecodeModRm(const PeImage& pe, uint32_t va, uint32_t modrm_off, ModRmDecoded& out) {
    const uint8_t* p = pe.DataAtVa(va + modrm_off, 1);
    if (!p) return false;
    const uint8_t modrm = p[0];
    out.mod = (modrm >> 6) & 3u;
    out.reg = (modrm >> 3) & 7u;
    out.rm = modrm & 7u;

    if (out.mod == 3u) {
        out.extra_bytes = 1;
        return true;
    }

    uint32_t bytes = 1;
    std::ostringstream expr;

    if (out.rm == 4u) { // SIB follows
        const uint8_t* sib_p = pe.DataAtVa(va + modrm_off + bytes, 1);
        if (!sib_p) return false;
        const uint8_t sib = sib_p[0];
        bytes += 1;
        const uint8_t scale = static_cast<uint8_t>(1u << ((sib >> 6) & 3u));
        const uint8_t index = (sib >> 3) & 7u;
        const uint8_t base = sib & 7u;

        bool has_term = false;
        if (base == 5u && out.mod == 0u) {
            const uint8_t* disp_p = pe.DataAtVa(va + modrm_off + bytes, 4);
            if (!disp_p) return false;
            expr << Hex32(ReadU32LE(disp_p));
            bytes += 4;
            has_term = true;
        } else {
            expr << StateReg(base);
            has_term = true;
        }

        if (index != 4u) {
            if (has_term) expr << " + ";
            expr << StateReg(index);
            if (scale > 1u) expr << " * " << static_cast<unsigned>(scale) << "u";
        }
    } else if (out.rm == 5u && out.mod == 0u) {
        const uint8_t* disp_p = pe.DataAtVa(va + modrm_off + bytes, 4);
        if (!disp_p) return false;
        expr << Hex32(ReadU32LE(disp_p));
        bytes += 4;
    } else {
        expr << StateReg(out.rm);
    }

    if (out.mod == 1u) {
        const uint8_t* disp_p = pe.DataAtVa(va + modrm_off + bytes, 1);
        if (!disp_p) return false;
        const int32_t disp = static_cast<int8_t>(disp_p[0]);
        bytes += 1;
        if (disp >= 0) {
            expr << " + " << disp << "u";
        } else {
            expr << " - " << (-disp) << "u";
        }
    } else if (out.mod == 2u) {
        const uint8_t* disp_p = pe.DataAtVa(va + modrm_off + bytes, 4);
        if (!disp_p) return false;
        const uint32_t disp = ReadU32LE(disp_p);
        bytes += 4;
        expr << " + " << Hex32(disp);
    }

    out.addr_expr = "static_cast<uint32_t>(" + expr.str() + ")";
    out.extra_bytes = bytes;
    return true;
}

struct DecodedInsn {
    uint32_t va = 0;
    uint32_t len = 0;
    std::string code;
    bool falls_through = true;
    bool is_ret = false;
};

struct LiftedFunction {
    uint32_t entry_va = 0;
    bool is_entry = false;
    std::map<uint32_t, DecodedInsn> insns;
    std::set<uint32_t> branch_targets;
};

bool DecodeInstruction(
    const PeImage& pe,
    uint32_t va,
    bool is_entry,
    DecodedInsn& out,
    std::vector<uint32_t>& out_local_targets,
    std::vector<uint32_t>& out_call_targets,
    uint32_t& wrapped_calls_resolved,
    std::string& error_out) {

    const uint8_t* p = pe.DataAtVa(va, 1);
    if (!p) {
        error_out = "Instruction VA outside mapped sections: " + Hex32(va);
        return false;
    }
    const uint8_t op = p[0];
    out.va = va;
    out.falls_through = true;
    out.is_ret = false;

    if (op == 0x90) { // NOP
        out.len = 1;
        return true;
    }
    if (op == 0xC3) { // RET
        out.len = 1;
        out.falls_through = false;
        out.is_ret = true;
        out.code = is_entry ? "return s.eax;" : "(void)s.pop32(); return;";
        return true;
    }
    if (op == 0xC2) { // RET imm16
        const uint8_t* imm_p = pe.DataAtVa(va, 3);
        if (!imm_p) {
            error_out = "Truncated RET imm16 at " + Hex32(va);
            return false;
        }
        const uint16_t imm16 = ReadU16LE(imm_p + 1);
        out.len = 3;
        out.falls_through = false;
        out.is_ret = true;
        if (is_entry) {
            out.code = "return s.eax;";
        } else {
            out.code = "(void)s.pop32(); s.esp += " + std::to_string(imm16) + "u; return;";
        }
        return true;
    }
    if (op >= 0x50 && op <= 0x57) { // PUSH r32
        out.len = 1;
        out.code = "s.push32(" + StateReg(op - 0x50) + ");";
        return true;
    }
    if (op >= 0x58 && op <= 0x5F) { // POP r32
        out.len = 1;
        out.code = StateReg(op - 0x58) + " = s.pop32();";
        return true;
    }
    if (op >= 0x40 && op <= 0x47) { // INC r32
        out.len = 1;
        const std::string r = StateReg(op - 0x40);
        out.code = "{ uint32_t old_v = " + r + "; uint32_t res_v = old_v + 1u; s.zf = (res_v == 0); s.sf = (res_v >> 31) != 0; s.of = (old_v == 0x7FFFFFFFu); " + r + " = res_v; }";
        return true;
    }
    if (op >= 0x48 && op <= 0x4F) { // DEC r32
        out.len = 1;
        const std::string r = StateReg(op - 0x48);
        out.code = "{ uint32_t old_v = " + r + "; uint32_t res_v = old_v - 1u; s.zf = (res_v == 0); s.sf = (res_v >> 31) != 0; s.of = (old_v == 0x80000000u); " + r + " = res_v; }";
        return true;
    }
    if (op == 0x6A) { // PUSH imm8
        const uint8_t* imm_p = pe.DataAtVa(va, 2);
        if (!imm_p) return false;
        const int32_t imm = static_cast<int8_t>(imm_p[1]);
        out.len = 2;
        out.code = "s.push32(" + Hex32(static_cast<uint32_t>(imm)) + ");";
        return true;
    }
    if (op == 0x68) { // PUSH imm32
        const uint8_t* imm_p = pe.DataAtVa(va, 5);
        if (!imm_p) return false;
        out.len = 5;
        out.code = "s.push32(" + Hex32(ReadU32LE(imm_p + 1)) + ");";
        return true;
    }
    if (op >= 0xB8 && op <= 0xBF) { // MOV r32, imm32
        const uint8_t* imm_p = pe.DataAtVa(va, 5);
        if (!imm_p) return false;
        out.len = 5;
        out.code = StateReg(op - 0xB8) + " = " + Hex32(ReadU32LE(imm_p + 1)) + ";";
        return true;
    }
    if (op == 0x3D) { // CMP eax, imm32
        const uint8_t* imm_p = pe.DataAtVa(va, 5);
        if (!imm_p) return false;
        out.len = 5;
        out.code = "s.set_sub_flags(s.eax, " + Hex32(ReadU32LE(imm_p + 1)) + ");";
        return true;
    }
    if (op == 0xEB) { // JMP rel8
        const uint8_t* jp = pe.DataAtVa(va, 2);
        if (!jp) return false;
        const int32_t rel = static_cast<int8_t>(jp[1]);
        const uint32_t target = va + 2u + static_cast<uint32_t>(rel);
        out.len = 2;
        out.falls_through = false;
        out.code = "goto " + LabelName(target) + ";";
        out_local_targets.push_back(target);
        return true;
    }
    if (op == 0xE9) { // JMP rel32
        const uint8_t* jp = pe.DataAtVa(va, 5);
        if (!jp) return false;
        const int32_t rel = ReadI32LE(jp + 1);
        const uint32_t target = va + 5u + static_cast<uint32_t>(rel);
        out.len = 5;
        out.falls_through = false;
        out.code = "goto " + LabelName(target) + ";";
        out_local_targets.push_back(target);
        return true;
    }
    if (op == 0xE8) { // CALL rel32 (internal call)
        const uint8_t* cp = pe.DataAtVa(va, 5);
        if (!cp) return false;
        const int32_t rel = ReadI32LE(cp + 1);
        const uint32_t target = va + 5u + static_cast<uint32_t>(rel);
        out.len = 5;
        out.code = "s.push32(" + Hex32(va + 5u) + "); " + SubName(target) + "(s);";
        out_call_targets.push_back(target);
        return true;
    }
    if (op >= 0x70 && op <= 0x7F) { // Jcc rel8
        const char* cond = JccConditionExpr(op);
        if (cond) {
            const uint8_t* jp = pe.DataAtVa(va, 2);
            if (!jp) return false;
            const int32_t rel = static_cast<int8_t>(jp[1]);
            const uint32_t target = va + 2u + static_cast<uint32_t>(rel);
            out.len = 2;
            out.code = std::string("if (") + cond + ") goto " + LabelName(target) + ";";
            out_local_targets.push_back(target);
            return true;
        }
    }
    if (op == 0x0F) { // 2-byte opcodes
        const uint8_t* p2 = pe.DataAtVa(va, 2);
        if (!p2) return false;
        const uint8_t op2 = p2[1];
        if (op2 >= 0x80 && op2 <= 0x8F) { // Jcc rel32
            const char* cond = JccConditionExpr(op2);
            if (cond) {
                const uint8_t* jp = pe.DataAtVa(va, 6);
                if (!jp) return false;
                const int32_t rel = ReadI32LE(jp + 2);
                const uint32_t target = va + 6u + static_cast<uint32_t>(rel);
                out.len = 6;
                out.code = std::string("if (") + cond + ") goto " + LabelName(target) + ";";
                out_local_targets.push_back(target);
                return true;
            }
        }
    }

    // ALU / MOV with ModRM
    if (op == 0x31 || op == 0x33 || op == 0x89 || op == 0x8B ||
        op == 0x39 || op == 0x3B || op == 0x85 ||
        op == 0x01 || op == 0x03 || op == 0x29 || op == 0x2B) {
        ModRmDecoded m;
        if (!DecodeModRm(pe, va, 1, m)) return false;
        out.len = 1 + m.extra_bytes;
        const std::string rm_read = (m.mod == 3u) ? StateReg(m.rm) : ("s.read_u32(" + m.addr_expr + ")");
        const std::string reg_s = StateReg(m.reg);

        if (op == 0x89) { // MOV r/m32, r32
            out.code = (m.mod == 3u)
                ? (StateReg(m.rm) + " = " + reg_s + ";")
                : ("s.write_u32(" + m.addr_expr + ", " + reg_s + ");");
            return true;
        }
        if (op == 0x8B) { // MOV r32, r/m32
            out.code = reg_s + " = " + rm_read + ";";
            return true;
        }
        if (op == 0x39) { // CMP r/m32, r32
            out.code = "s.set_sub_flags(" + rm_read + ", " + reg_s + ");";
            return true;
        }
        if (op == 0x3B) { // CMP r32, r/m32
            out.code = "s.set_sub_flags(" + reg_s + ", " + rm_read + ");";
            return true;
        }
        if (op == 0x85) { // TEST r/m32, r32
            out.code = "s.set_logic_flags(" + rm_read + " & " + reg_s + ");";
            return true;
        }
        if (op == 0x31) { // XOR r/m32, r32
            if (m.mod == 3u) {
                out.code = StateReg(m.rm) + " ^= " + reg_s + "; s.set_logic_flags(" + StateReg(m.rm) + ");";
            } else {
                out.code = "{ uint32_t v = " + rm_read + " ^ " + reg_s + "; s.write_u32(" + m.addr_expr + ", v); s.set_logic_flags(v); }";
            }
            return true;
        }
        if (op == 0x33) { // XOR r32, r/m32
            out.code = reg_s + " ^= " + rm_read + "; s.set_logic_flags(" + reg_s + ");";
            return true;
        }
        if (op == 0x01) { // ADD r/m32, r32
            if (m.mod == 3u) {
                out.code = "{ uint32_t a = " + StateReg(m.rm) + ", b = " + reg_s + "; s.set_add_flags(a, b); " + StateReg(m.rm) + " = a + b; }";
            } else {
                out.code = "{ uint32_t addr = " + m.addr_expr + ", a = s.read_u32(addr), b = " + reg_s + "; s.set_add_flags(a, b); s.write_u32(addr, a + b); }";
            }
            return true;
        }
        if (op == 0x03) { // ADD r32, r/m32
            out.code = "{ uint32_t a = " + reg_s + ", b = " + rm_read + "; s.set_add_flags(a, b); " + reg_s + " = a + b; }";
            return true;
        }
        if (op == 0x29) { // SUB r/m32, r32
            if (m.mod == 3u) {
                out.code = "{ uint32_t a = " + StateReg(m.rm) + ", b = " + reg_s + "; s.set_sub_flags(a, b); " + StateReg(m.rm) + " = a - b; }";
            } else {
                out.code = "{ uint32_t addr = " + m.addr_expr + ", a = s.read_u32(addr), b = " + reg_s + "; s.set_sub_flags(a, b); s.write_u32(addr, a - b); }";
            }
            return true;
        }
        if (op == 0x2B) { // SUB r32, r/m32
            out.code = "{ uint32_t a = " + reg_s + ", b = " + rm_read + "; s.set_sub_flags(a, b); " + reg_s + " = a - b; }";
            return true;
        }
    }

    if (op == 0x83 || op == 0x81) { // ADD/SUB/CMP r/m32, imm8/imm32
        ModRmDecoded m;
        if (!DecodeModRm(pe, va, 1, m)) return false;
        const uint32_t imm_size = (op == 0x83) ? 1u : 4u;
        const uint8_t* imm_p = pe.DataAtVa(va + 1 + m.extra_bytes, imm_size);
        if (!imm_p) return false;
        const uint32_t imm = (op == 0x83)
            ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(imm_p[0])))
            : ReadU32LE(imm_p);
        out.len = 1 + m.extra_bytes + imm_size;
        const std::string rm_read = (m.mod == 3u) ? StateReg(m.rm) : ("s.read_u32(" + m.addr_expr + ")");
        const std::string imm_s = Hex32(imm);

        if (m.reg == 0u) { // ADD
            if (m.mod == 3u) {
                out.code = "{ uint32_t a = " + StateReg(m.rm) + "; s.set_add_flags(a, " + imm_s + "); " + StateReg(m.rm) + " = a + " + imm_s + "; }";
            } else {
                out.code = "{ uint32_t addr = " + m.addr_expr + ", a = s.read_u32(addr); s.set_add_flags(a, " + imm_s + "); s.write_u32(addr, a + " + imm_s + "); }";
            }
            return true;
        }
        if (m.reg == 5u) { // SUB
            if (m.mod == 3u) {
                out.code = "{ uint32_t a = " + StateReg(m.rm) + "; s.set_sub_flags(a, " + imm_s + "); " + StateReg(m.rm) + " = a - " + imm_s + "; }";
            } else {
                out.code = "{ uint32_t addr = " + m.addr_expr + ", a = s.read_u32(addr); s.set_sub_flags(a, " + imm_s + "); s.write_u32(addr, a - " + imm_s + "); }";
            }
            return true;
        }
        if (m.reg == 7u) { // CMP
            out.code = "s.set_sub_flags(" + rm_read + ", " + imm_s + ");";
            return true;
        }
    }

    // x87 FPU instructions (0xD8, 0xD9, 0xDC, 0xDD, 0xDE)
    if (op == 0xD8 || op == 0xD9 || op == 0xDC || op == 0xDD || op == 0xDE) {
        ModRmDecoded m;
        if (!DecodeModRm(pe, va, 1, m)) return false;
        out.len = 1 + m.extra_bytes;

        if (op == 0xD9) {
            if (m.mod == 3u) {
                const uint8_t b1 = pe.DataAtVa(va + 1, 1)[0];
                if (b1 == 0xE8) { // fld1
                    out.code = "s.fpu_push(1.0);";
                    return true;
                }
                if (b1 == 0xEE) { // fldz
                    out.code = "s.fpu_push(0.0);";
                    return true;
                }
                if (b1 >= 0xC0 && b1 <= 0xC7) { // fld st(i)
                    out.code = "s.fpu_push(s.st_ref(" + std::to_string(b1 - 0xC0) + "));";
                    return true;
                }
                if (b1 >= 0xC8 && b1 <= 0xCF) { // fxch st(i)
                    out.code = "{ double t = s.st_ref(0); s.st_ref(0) = s.st_ref(" + std::to_string(b1 - 0xC8) + "); s.st_ref(" + std::to_string(b1 - 0xC8) + ") = t; }";
                    return true;
                }
            } else {
                if (m.reg == 0u) { // fld dword [mem]
                    out.code = "s.fpu_push(s.read_f32(" + m.addr_expr + "));";
                    return true;
                }
                if (m.reg == 2u) { // fst dword [mem]
                    out.code = "s.write_f32(" + m.addr_expr + ", s.st_ref(0));";
                    return true;
                }
                if (m.reg == 3u) { // fstp dword [mem]
                    out.code = "s.write_f32(" + m.addr_expr + ", s.fpu_pop());";
                    return true;
                }
            }
        } else if (op == 0xDD) {
            if (m.mod == 3u) {
                const uint8_t b1 = pe.DataAtVa(va + 1, 1)[0];
                if (b1 >= 0xD8 && b1 <= 0xDF) { // fstp st(i)
                    out.code = "s.st_ref(" + std::to_string(b1 - 0xD8) + ") = s.st_ref(0); (void)s.fpu_pop();";
                    return true;
                }
            } else {
                if (m.reg == 0u) { // fld qword [mem]
                    out.code = "s.fpu_push(s.read_f64(" + m.addr_expr + "));";
                    return true;
                }
                if (m.reg == 3u) { // fstp qword [mem]
                    out.code = "s.write_f64(" + m.addr_expr + ", s.fpu_pop());";
                    return true;
                }
            }
        } else if (op == 0xD8) {
            if (m.mod == 3u) {
                const uint8_t b1 = pe.DataAtVa(va + 1, 1)[0];
                if (b1 >= 0xC0 && b1 <= 0xC7) { // fadd st(0), st(i)
                    out.code = "s.st_ref(0) += s.st_ref(" + std::to_string(b1 - 0xC0) + ");";
                    return true;
                }
                if (b1 >= 0xC8 && b1 <= 0xCF) { // fmul st(0), st(i)
                    out.code = "s.st_ref(0) *= s.st_ref(" + std::to_string(b1 - 0xC8) + ");";
                    return true;
                }
                if (b1 >= 0xE0 && b1 <= 0xE7) { // fsub st(0), st(i)
                    out.code = "s.st_ref(0) -= s.st_ref(" + std::to_string(b1 - 0xE0) + ");";
                    return true;
                }
                if (b1 >= 0xE8 && b1 <= 0xEF) { // fsubr st(0), st(i)
                    out.code = "s.st_ref(0) = s.st_ref(" + std::to_string(b1 - 0xE8) + ") - s.st_ref(0);";
                    return true;
                }
            } else {
                if (m.reg == 0u) { // fadd dword [mem]
                    out.code = "s.st_ref(0) += s.read_f32(" + m.addr_expr + ");";
                    return true;
                }
                if (m.reg == 1u) { // fmul dword [mem]
                    out.code = "s.st_ref(0) *= s.read_f32(" + m.addr_expr + ");";
                    return true;
                }
                if (m.reg == 4u) { // fsub dword [mem]
                    out.code = "s.st_ref(0) -= s.read_f32(" + m.addr_expr + ");";
                    return true;
                }
                if (m.reg == 5u) { // fsubr dword [mem]
                    out.code = "s.st_ref(0) = s.read_f32(" + m.addr_expr + ") - s.st_ref(0);";
                    return true;
                }
            }
        } else if (op == 0xDC) {
            if (m.mod == 3u) {
                const uint8_t b1 = pe.DataAtVa(va + 1, 1)[0];
                if (b1 >= 0xC0 && b1 <= 0xC7) { // fadd st(i), st(0)
                    out.code = "s.st_ref(" + std::to_string(b1 - 0xC0) + ") += s.st_ref(0);";
                    return true;
                }
                if (b1 >= 0xC8 && b1 <= 0xCF) { // fmul st(i), st(0)
                    out.code = "s.st_ref(" + std::to_string(b1 - 0xC8) + ") *= s.st_ref(0);";
                    return true;
                }
                if (b1 >= 0xE0 && b1 <= 0xE7) { // fsubr st(i), st(0)
                    out.code = "s.st_ref(" + std::to_string(b1 - 0xE0) + ") = s.st_ref(0) - s.st_ref(" + std::to_string(b1 - 0xE0) + ");";
                    return true;
                }
                if (b1 >= 0xE8 && b1 <= 0xEF) { // fsub st(i), st(0)
                    out.code = "s.st_ref(" + std::to_string(b1 - 0xE8) + ") -= s.st_ref(0);";
                    return true;
                }
            } else {
                if (m.reg == 0u) { // fadd qword [mem]
                    out.code = "s.st_ref(0) += s.read_f64(" + m.addr_expr + ");";
                    return true;
                }
                if (m.reg == 1u) { // fmul qword [mem]
                    out.code = "s.st_ref(0) *= s.read_f64(" + m.addr_expr + ");";
                    return true;
                }
                if (m.reg == 4u) { // fsub qword [mem]
                    out.code = "s.st_ref(0) -= s.read_f64(" + m.addr_expr + ");";
                    return true;
                }
            }
        } else if (op == 0xDE && m.mod == 3u) {
            const uint8_t b1 = pe.DataAtVa(va + 1, 1)[0];
            if (b1 >= 0xC0 && b1 <= 0xC7) { // faddp st(i), st(0)
                out.code = "s.st_ref(" + std::to_string(b1 - 0xC0) + ") += s.st_ref(0); (void)s.fpu_pop();";
                return true;
            }
            if (b1 >= 0xC8 && b1 <= 0xCF) { // fmulp st(i), st(0)
                out.code = "s.st_ref(" + std::to_string(b1 - 0xC8) + ") *= s.st_ref(0); (void)s.fpu_pop();";
                return true;
            }
            if (b1 >= 0xE0 && b1 <= 0xE7) { // fsubrp st(i), st(0)
                out.code = "s.st_ref(" + std::to_string(b1 - 0xE0) + ") = s.st_ref(0) - s.st_ref(" + std::to_string(b1 - 0xE0) + "); (void)s.fpu_pop();";
                return true;
            }
            if (b1 >= 0xE8 && b1 <= 0xEF) { // fsubp st(i), st(0)
                out.code = "s.st_ref(" + std::to_string(b1 - 0xE8) + ") -= s.st_ref(0); (void)s.fpu_pop();";
                return true;
            }
        }
    }

    if (op == 0xFF) { // CALL [disp32] (IAT indirect call: FF 15 <va32>)
        const uint8_t* call_p = pe.DataAtVa(va, 6);
        if (call_p && call_p[1] == 0x15) {
            const uint32_t target_va = ReadU32LE(call_p + 2);
            const PeImport* imp = pe.FindImportByIatVa(target_va);
            if (!imp) {
                error_out = "Unresolved IAT call at VA " + Hex32(target_va);
                return false;
            }
            ++wrapped_calls_resolved;
            out.len = 6;

            std::ostringstream call_code;
            if (imp->function_name == "CreateFileA") {
                call_code << "{ uint32_t a0 = s.pop32(), a1 = s.pop32(), a2 = s.pop32(), a3 = s.pop32(), a4 = s.pop32(), a5 = s.pop32(), a6 = s.pop32(); "
                          << "(void)a3; (void)a6; "
                          << "macky::HANDLE h = macky::CreateFileA(reinterpret_cast<const char*>(s.guest_mem + a0), a1, a2, nullptr, a4, a5, nullptr); "
                          << "s.eax = macky::RegisterGuestHandle(h); }";
            } else if (imp->function_name == "ReadFile") {
                call_code << "{ uint32_t a0 = s.pop32(), a1 = s.pop32(), a2 = s.pop32(), a3 = s.pop32(), a4 = s.pop32(); "
                          << "(void)a4; macky::DWORD br = 0; "
                          << "s.eax = static_cast<uint32_t>(macky::ReadFile(macky::LookupGuestHandle(a0), s.guest_mem + a1, a2, &br, nullptr)); "
                          << "if (a3) std::memcpy(s.guest_mem + a3, &br, 4); }";
            } else if (imp->function_name == "CloseHandle") {
                call_code << "{ uint32_t a0 = s.pop32(); "
                          << "s.eax = static_cast<uint32_t>(macky::CloseGuestHandle(a0)); }";
            } else {
                error_out = "Unsupported wrapped import: " + imp->dll_name + "!" + imp->function_name;
                return false;
            }
            out.code = call_code.str();
            return true;
        }
    }

    std::ostringstream err;
    err << "Unsupported x86 opcode 0x" << std::hex << static_cast<int>(op)
        << " at VA " << Hex32(va);
    error_out = err.str();
    return false;
}

} // namespace

LiftResult X86StaticLifter::LiftEntryFunction(const PeImage& pe, const std::string& function_name) {
    return LiftAtVa(pe, pe.EntryPointVa(), function_name);
}

LiftResult X86StaticLifter::LiftAtVa(const PeImage& pe, uint32_t start_va, const std::string& function_name) {
    LiftResult res;
    const uint32_t entry_va = start_va;
    if (!pe.DataAtVa(entry_va, 1)) {
        res.error = "Entry point VA outside mapped sections";
        return res;
    }

    std::queue<uint32_t> func_queue;
    std::set<uint32_t> discovered_funcs;
    std::vector<LiftedFunction> functions;

    func_queue.push(entry_va);
    discovered_funcs.insert(entry_va);

    constexpr size_t kMaxFuncs = 256;
    constexpr size_t kMaxInsnsPerFunc = 4096;

    while (!func_queue.empty()) {
        if (functions.size() >= kMaxFuncs) {
            res.error = "Exceeded maximum function count during CFG discovery";
            return res;
        }

        const uint32_t func_va = func_queue.front();
        func_queue.pop();

        LiftedFunction fn;
        fn.entry_va = func_va;
        fn.is_entry = (func_va == entry_va);

        std::queue<uint32_t> pc_queue;
        std::set<uint32_t> visited;
        pc_queue.push(func_va);
        visited.insert(func_va);

        bool has_ret = false;

        while (!pc_queue.empty()) {
            const uint32_t va = pc_queue.front();
            pc_queue.pop();

            if (fn.insns.size() >= kMaxInsnsPerFunc) {
                res.error = "Exceeded maximum instruction count in function " + Hex32(func_va);
                return res;
            }

            DecodedInsn insn;
            std::vector<uint32_t> local_targets;
            std::vector<uint32_t> call_targets;
            std::string decode_err;

            if (!DecodeInstruction(pe, va, fn.is_entry, insn, local_targets, call_targets,
                                   res.wrapped_calls_resolved, decode_err)) {
                res.error = decode_err.empty() ? ("Decode failed at VA " + Hex32(va)) : decode_err;
                return res;
            }

            if (insn.is_ret) {
                has_ret = true;
            }

            fn.insns.emplace(va, insn);
            ++res.instructions_lifted;

            for (uint32_t target : local_targets) {
                fn.branch_targets.insert(target);
                if (visited.insert(target).second) {
                    pc_queue.push(target);
                }
            }
            for (uint32_t target : call_targets) {
                if (discovered_funcs.insert(target).second) {
                    func_queue.push(target);
                }
            }
            if (insn.falls_through) {
                const uint32_t next_va = va + insn.len;
                if (visited.insert(next_va).second) {
                    pc_queue.push(next_va);
                }
            }
        }

        if (!has_ret) {
            res.error = "Function " + Hex32(func_va) + " did not terminate with RET";
            return res;
        }

        // Count basic blocks: entry + branch targets + fallthroughs after branches
        std::set<uint32_t> block_starts = fn.branch_targets;
        block_starts.insert(fn.entry_va);
        for (const auto& [va, insn] : fn.insns) {
            if (!insn.falls_through || insn.code.rfind("if (", 0) == 0) {
                const uint32_t next_va = va + insn.len;
                if (fn.insns.count(next_va)) {
                    block_starts.insert(next_va);
                }
            }
        }
        res.basic_blocks_discovered += static_cast<uint32_t>(block_starts.size());
        functions.push_back(std::move(fn));
    }

    res.functions_lifted = static_cast<uint32_t>(functions.size());

    std::ostringstream out;
    out << "#include \"macky/win32_vfs.hpp\"\n"
        << "#include <cstdint>\n"
        << "#include <cstring>\n\n"
        << "namespace {\n\n"
        << "struct X86State {\n"
        << "    uint8_t* guest_mem = nullptr;\n"
        << "    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0;\n"
        << "    uint32_t esp = 0, ebp = 0, esi = 0, edi = 0;\n"
        << "    bool zf = false, sf = false, cf = false, of = false;\n"
        << "    double st[8] = {};\n"
        << "    int top = 0;\n\n"
        << "    void push32(uint32_t val) {\n"
        << "        esp -= 4;\n"
        << "        std::memcpy(guest_mem + esp, &val, 4);\n"
        << "    }\n"
        << "    uint32_t pop32() {\n"
        << "        uint32_t val = 0;\n"
        << "        std::memcpy(&val, guest_mem + esp, 4);\n"
        << "        esp += 4;\n"
        << "        return val;\n"
        << "    }\n"
        << "    uint32_t read_u32(uint32_t addr) const {\n"
        << "        uint32_t val = 0;\n"
        << "        std::memcpy(&val, guest_mem + addr, 4);\n"
        << "        return val;\n"
        << "    }\n"
        << "    void write_u32(uint32_t addr, uint32_t val) {\n"
        << "        std::memcpy(guest_mem + addr, &val, 4);\n"
        << "    }\n"
        << "    void set_sub_flags(uint32_t a, uint32_t b) {\n"
        << "        uint32_t res = a - b;\n"
        << "        zf = (res == 0);\n"
        << "        sf = (res >> 31) != 0;\n"
        << "        cf = (a < b);\n"
        << "        of = (((a ^ b) & (a ^ res)) >> 31) != 0;\n"
        << "    }\n"
        << "    void set_add_flags(uint32_t a, uint32_t b) {\n"
        << "        uint32_t res = a + b;\n"
        << "        zf = (res == 0);\n"
        << "        sf = (res >> 31) != 0;\n"
        << "        cf = (res < a);\n"
        << "        of = (((~(a ^ b)) & (a ^ res)) >> 31) != 0;\n"
        << "    }\n"
        << "    void set_logic_flags(uint32_t res) {\n"
        << "        zf = (res == 0);\n"
        << "        sf = (res >> 31) != 0;\n"
        << "        cf = false;\n"
        << "        of = false;\n"
        << "    }\n"
        << "    double& st_ref(int i) { return st[(top + i) & 7]; }\n"
        << "    void fpu_push(double v) { top = (top - 1) & 7; st[top] = v; }\n"
        << "    double fpu_pop() { double v = st[top]; top = (top + 1) & 7; return v; }\n"
        << "    double read_f32(uint32_t addr) const {\n"
        << "        float f = 0.0f;\n"
        << "        std::memcpy(&f, guest_mem + addr, 4);\n"
        << "        return static_cast<double>(f);\n"
        << "    }\n"
        << "    void write_f32(uint32_t addr, double v) {\n"
        << "        float f = static_cast<float>(v);\n"
        << "        std::memcpy(guest_mem + addr, &f, 4);\n"
        << "    }\n"
        << "    double read_f64(uint32_t addr) const {\n"
        << "        double d = 0.0;\n"
        << "        std::memcpy(&d, guest_mem + addr, 8);\n"
        << "        return d;\n"
        << "    }\n"
        << "    void write_f64(uint32_t addr, double v) {\n"
        << "        std::memcpy(guest_mem + addr, &v, 8);\n"
        << "    }\n"
        << "};\n\n";

    // Forward-declare internal subroutines
    for (const auto& fn : functions) {
        if (!fn.is_entry) {
            out << "void " << SubName(fn.entry_va) << "(X86State& s);\n";
        }
    }
    if (functions.size() > 1) {
        out << "\n";
    }

    auto emit_body = [&](const LiftedFunction& fn) {
        for (const auto& [va, insn] : fn.insns) {
            if (fn.branch_targets.count(va)) {
                out << LabelName(va) << ":\n";
            }
            if (!insn.code.empty()) {
                out << "    " << insn.code << "\n";
            }
        }
    };

    for (const auto& fn : functions) {
        if (!fn.is_entry) {
            out << "void " << SubName(fn.entry_va) << "(X86State& s) {\n";
            emit_body(fn);
            out << "}\n\n";
        }
    }

    out << "} // namespace\n\n"
        << "extern \"C\" uint32_t " << function_name << "(uint8_t* guest_mem, uint32_t guest_stack_top) {\n"
        << "    X86State s;\n"
        << "    s.guest_mem = guest_mem;\n"
        << "    s.esp = guest_stack_top;\n";
    emit_body(functions.front());
    out << "}\n";

    res.cpp_source = out.str();
    res.success = true;
    return res;
}

} // namespace macky
