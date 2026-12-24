#include "macky/x64_recomp/x64_shims_vcruntime_rtti.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky {

namespace vcruntime_rtti {
namespace {

using E = X64HybridExecutor;

template <class E> uint64_t U64(E& e, uint64_t va) { uint64_t v = 0; e.ReadU64(va, v); return v; }
template <class E> int32_t I32(E& e, uint64_t va) { int32_t v = 0; e.ReadMem(va, &v, 4); return v; }
template <class E> uint32_t U32(E& e, uint64_t va) { uint32_t v = 0; e.ReadMem(va, &v, 4); return v; }

struct Col {
    uint64_t addr = 0, image = 0;
    uint32_t offset = 0, cd_offset = 0;
    int32_t p_type = 0, p_chd = 0;
};

template <class E> bool ReadCol(E& e, uint64_t inptr, Col& c) {
    const uint64_t vptr = U64(e, inptr);
    if (!vptr) return false;
    c.addr = U64(e, vptr - 8);
    uint32_t probe = 0;
    if (!c.addr || !e.ReadMem(c.addr, &probe, 4) || !e.ReadMem(c.addr + 0x14, &probe, 4)) return false;
    if (U32(e, c.addr) != 1) return false; // signature: 1 on x64
    c.offset = U32(e, c.addr + 4);
    c.cd_offset = U32(e, c.addr + 8);
    c.p_type = I32(e, c.addr + 0xC);
    c.p_chd = I32(e, c.addr + 0x10);
    c.image = c.addr - static_cast<uint64_t>(static_cast<int64_t>(I32(e, c.addr + 0x14)));
    return true;
}

template <class E> std::string TdName(E& e, uint64_t td) { return e.ReadCString(td + 0x10, 256); }
template <class E> bool TypeEq(E& e, uint64_t a, uint64_t b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return TdName(e, a) == TdName(e, b);
}

// where{mdisp, pdisp, vdisp} -> displacement of the base inside the complete object.
template <class E> int64_t PmdOffset(E& e, uint64_t complete, uint64_t bcd) {
    int64_t off = I32(e, bcd + 8);
    const int32_t pdisp = I32(e, bcd + 0xC), vdisp = I32(e, bcd + 0x10);
    if (pdisp >= 0) {
        off += pdisp;
        const uint64_t vbptr = U64(e, complete + static_cast<int64_t>(pdisp));
        off += I32(e, vbptr + static_cast<int64_t>(vdisp));
    }
    return off;
}

struct Base {
    uint64_t bcd, type;
    int64_t off;
    uint32_t num_contained, attrs;
};

template <class E> uint64_t DynamicCastIn(E& e, uint64_t inptr, int32_t vf_delta, uint64_t src_type, uint64_t target_type, bool* failed_ref) {
    if (failed_ref) *failed_ref = false;
    if (!inptr) return 0;
    if (vf_delta) inptr += static_cast<int64_t>(vf_delta);
    Col c;
    if (!ReadCol(e, inptr, c)) return 0;
    // MSVC: complete = inptr - offset; the construction displacement (read at inptr - cdOffset) is ADDED when present.
    uint64_t complete = inptr - c.offset;
    if (c.cd_offset) complete += static_cast<uint64_t>(static_cast<int64_t>(I32(e, inptr - c.cd_offset)));
    const int64_t src_off = static_cast<int64_t>(inptr - complete);

    const uint64_t chd = c.image + static_cast<uint64_t>(static_cast<int64_t>(c.p_chd));
    const uint32_t n = U32(e, chd + 8);
    const uint64_t arr = c.image + static_cast<uint64_t>(static_cast<int64_t>(I32(e, chd + 0xC)));
    if (n == 0 || n > 4096) return 0;
    std::vector<Base> bases(n);
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t bcd = c.image + static_cast<uint64_t>(static_cast<int64_t>(I32(e, arr + 4ull * i)));
        Base& b = bases[i];
        b.bcd = bcd;
        b.type = c.image + static_cast<uint64_t>(static_cast<int64_t>(I32(e, bcd)));
        b.num_contained = U32(e, bcd + 4);
        b.attrs = U32(e, bcd + 0x14);
        b.off = PmdOffset(e, complete, bcd);
    }

    bool found = false, ambiguous = false;
    int64_t result = 0;
    auto record = [&](int64_t off) {
        if (!found) { found = true; result = off; }
        else if (result != off) ambiguous = true;
    };

    // Pass 1, down-cast / identity: a target base that holds the source (itself or a contained base) as a public base at the
    // source's offset.
    for (uint32_t i = 0; i < n; ++i) {
        const Base& b = bases[i];
        if (!TypeEq(e, b.type, target_type)) continue;
        bool holds_src = false;
        if (TypeEq(e, b.type, src_type) && b.off == src_off) holds_src = true;
        for (uint32_t j = 1; !holds_src && j <= b.num_contained && i + j < n; ++j) {
            const Base& s = bases[i + j];
            if (TypeEq(e, s.type, src_type) && s.off == src_off && !(s.attrs & kBcdPrivOrProtBase)) holds_src = true;
        }
        if (holds_src) record(b.off);
    }
    if (ambiguous) return 0;

    // Pass 2, up-/cross-cast: the source must be a public base of the complete object, the target a unique public base.
    if (!found) {
        bool src_public = false;
        for (uint32_t i = 0; i < n && !src_public; ++i) {
            const Base& b = bases[i];
            if (TypeEq(e, b.type, src_type) && b.off == src_off && !(b.attrs & kBcdPrivOrProtBase)) src_public = true;
        }
        if (src_public) {
            for (uint32_t i = 0; i < n; ++i) {
                const Base& b = bases[i];
                if (TypeEq(e, b.type, target_type) && !(b.attrs & kBcdPrivOrProtBase)) record(b.off);
            }
            if (ambiguous) return 0;
        }
    }
    if (!found) {
        if (failed_ref) *failed_ref = true;
        return 0;
    }
    return complete + static_cast<uint64_t>(result);
}

} // namespace

uint64_t DynamicCast(E& e, uint64_t inptr, int32_t vf_delta, uint64_t src_type, uint64_t target_type, bool* failed_ref) {
    return DynamicCastIn(e, inptr, vf_delta, src_type, target_type, failed_ref);
}

uint64_t CastToVoid(E& e, uint64_t inptr) {
    if (!inptr) return 0;
    Col c;
    if (!ReadCol(e, inptr, c)) return 0;
    uint64_t complete = inptr - c.offset;
    if (c.cd_offset) complete += static_cast<uint64_t>(static_cast<int64_t>(I32(e, inptr - c.cd_offset)));
    return complete;
}

uint64_t TypeId(E& e, uint64_t inptr) {
    if (!inptr) return 0;
    Col c;
    if (!ReadCol(e, inptr, c)) return 0;
    return c.image + static_cast<uint64_t>(static_cast<int64_t>(c.p_type));
}

} // namespace vcruntime_rtti

namespace {

using E = X64HybridExecutor;
using R = X64CpuState;

uint64_t Ret(R& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; return v; }

// Minimal undecoration of ".?AV<name>@<scope>@@" -> "class scope::name" (templates and others keep the decorated body).
std::string Undecorate(const std::string& dec) {
    if (dec.size() < 5 || dec.compare(0, 3, ".?A") != 0) return dec;
    const char kind = dec[3];
    const char* kw = kind == 'V' ? "class " : kind == 'U' ? "struct " : kind == 'T' ? "union " : nullptr;
    std::string body = dec.substr(4);
    if (!kw || body.size() < 2 || body.compare(body.size() - 2, 2, "@@") != 0 || body.find('?') != std::string::npos) return dec.substr(1);
    body.resize(body.size() - 2);
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= body.size()) {
        const size_t at = body.find('@', pos);
        parts.push_back(body.substr(pos, at == std::string::npos ? std::string::npos : at - pos));
        if (at == std::string::npos) break;
        pos = at + 1;
    }
    std::string out = kw;
    for (size_t i = parts.size(); i-- > 0;) {
        out += parts[i];
        if (i) out += "::";
    }
    return out;
}

struct Slots {
    std::mutex mu;
    std::map<uint32_t, uint64_t> cells; // thread id -> 16-byte cell {exception, context}
};

} // namespace

void RegisterX64VcruntimeRttiShims(X64HybridExecutor& ex, X64VcruntimeHooks hooks) {
    auto warned = std::make_shared<bool>(false);
    auto slots = std::make_shared<Slots>();
    auto reg = [&](const char* name, X64HybridExecutor::ImportHandler h) { ex.RegisterImport(name, std::move(h)); };

    // void* __RTDynamicCast(void* inptr, long VfDelta, void* SrcType, void* TargetType, int isReference)
    reg("__RTDynamicCast", [warned](R& cpu, E& e) {
        bool failed = false;
        const uint64_t r = vcruntime_rtti::DynamicCast(e, e.Arg(0), static_cast<int32_t>(e.Arg(1)), e.Arg(2), e.Arg(3), &failed);
        if (failed && static_cast<uint32_t>(e.Arg(4)) != 0 && !*warned) {
            *warned = true;
            std::fprintf(stderr, "[rtti] dynamic_cast<T&> failed (would throw std::bad_cast); returning null instead\n");
        }
        Ret(cpu, r);
        return true;
    });
    ex.SetInlineImport("__RTDynamicCast", [](X64InlineCall& c) {
        try {
            const X64InlineArgs e{c};
            bool failed = false;
            const uint64_t r = vcruntime_rtti::DynamicCastIn(e, e.Arg(0), static_cast<int32_t>(e.Arg(1)), e.Arg(2), e.Arg(3), &failed);
            if (failed && static_cast<uint32_t>(e.Arg(4)) != 0) return false; // the shim says so once
            c.Ret(r);
            return true;
        } catch (const X64InlineMiss&) {
            return false;
        }
    });
    reg("__RTCastToVoid", [](R& cpu, E& e) { Ret(cpu, vcruntime_rtti::CastToVoid(e, e.Arg(0))); return true; });
    reg("__RTtypeid", [warned](R& cpu, E& e) {
        if (!e.Arg(0) && !*warned) {
            *warned = true;
            std::fprintf(stderr, "[rtti] typeid(*nullptr) (would throw std::bad_typeid); returning null\n");
        }
        Ret(cpu, vcruntime_rtti::TypeId(e, e.Arg(0)));
        return true;
    });
    // const char* __std_type_info_name(__std_type_info_data* data, __type_info_node* root): data = &type_info + 8.
    reg("__std_type_info_name", [](R& cpu, E& e) {
        const uint64_t data = e.Arg(0);
        uint64_t cached = 0;
        if (!e.ReadU64(data, cached)) return false;
        if (!cached) {
            const std::string name = Undecorate(e.ReadCString(data + 8, 512));
            cached = e.HeapAlloc(name.size() + 1, true);
            if (!cached || !e.WriteMem(cached, name.c_str(), name.size() + 1) || !e.WriteU64(data, cached)) return false;
        }
        Ret(cpu, cached);
        return true;
    });
    reg("__std_type_info_compare", [](R& cpu, E& e) {
        const int r = std::strcmp(e.ReadCString(e.Arg(0) + 8, 512).c_str(), e.ReadCString(e.Arg(1) + 8, 512).c_str());
        Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0)));
        return true;
    });
    reg("__std_type_info_hash", [](R& cpu, E& e) {
        const std::string n = e.ReadCString(e.Arg(0) + 8, 512); // FNV-1a 64, skipping the leading '.' like the CRT
        uint64_t h = 14695981039346656037ull;
        for (size_t i = n.empty() ? 0 : 1; i < n.size(); ++i) {
            h ^= static_cast<uint8_t>(n[i]);
            h *= 1099511628211ull;
        }
        Ret(cpu, h);
        return true;
    });
    // void __std_exception_copy(const __std_exception_data* from, __std_exception_data* to): {const char* what; bool do_free}.
    reg("__std_exception_copy", [](R&, E& e) {
        const uint64_t from = e.Arg(0), to = e.Arg(1);
        uint64_t what = 0;
        uint8_t do_free = 0;
        if (!e.ReadU64(from, what) || !e.ReadMem(from + 8, &do_free, 1)) return false;
        uint64_t out = what;
        uint8_t out_free = 0;
        if (what && do_free) {
            const std::string s = e.ReadCString(what, 1 << 16);
            out = e.HeapAlloc(s.size() + 1, true);
            if (!out || !e.WriteMem(out, s.c_str(), s.size() + 1)) return false;
            out_free = 1;
        }
        return e.WriteU64(to, out) && e.WriteMem(to + 8, &out_free, 1);
    });
    reg("__std_exception_destroy", [](R&, E& e) {
        const uint64_t d = e.Arg(0);
        uint64_t what = 0;
        uint8_t do_free = 0;
        if (!e.ReadU64(d, what) || !e.ReadMem(d + 8, &do_free, 1)) return false;
        if (do_free && what) e.HeapFree(what);
        const uint8_t zero = 0;
        return e.WriteU64(d, 0) && e.WriteMem(d + 8, &zero, 1);
    });
    // Pending-exception slots (std::exception_ptr plumbing): one 16-byte cell per guest thread.
    auto slot = [slots](E& e, uint64_t delta) -> uint64_t {
        std::lock_guard<std::mutex> lk(slots->mu);
        uint64_t& cell = slots->cells[e.CurrentThreadId()];
        if (!cell) cell = e.HeapAlloc(16, true);
        return cell ? cell + delta : 0;
    };
    reg("__current_exception", [slot](R& cpu, E& e) { Ret(cpu, slot(e, 0)); return true; });
    reg("__current_exception_context", [slot](R& cpu, E& e) { Ret(cpu, slot(e, 8)); return true; });
    // void __cdecl _purecall(): the handler set by _set_purecall_handler, else R6025 and exit(3) like the CRT's abort path.
    reg("_purecall", [hooks](R&, E& e) {
        const uint64_t h = hooks.purecall_handler ? hooks.purecall_handler() : 0;
        if (h) {
            e.CallGuest(h, {});
            if (e.GuestCallFailed()) return false;
        } else {
            std::fprintf(stderr, "[crt] R6025 - pure virtual function call\n");
        }
        e.RequestExit(3);
        return true;
    });
    // void __std_terminate(): the set_terminate handler (if it returns, abort), else exit code 3.
    reg("__std_terminate", [hooks](R&, E& e) {
        const uint64_t h = hooks.terminate_handler ? hooks.terminate_handler() : 0;
        if (h) {
            e.CallGuest(h, {});
            if (e.GuestCallFailed()) return false;
        }
        e.RequestExit(3);
        return true;
    });
    // void __std_type_info_destroy_list(__type_info_node* root): clears cached undecorated names on DLL unload.
    reg("__std_type_info_destroy_list", [](R&, E& e) {
        const uint64_t root = e.Arg(0);
        if (!root) return true;
        uint64_t cur = 0;
        if (e.ReadU64(root, cur)) {
            int guard = 0;
            while (cur && ++guard < 65536) {
                uint64_t next = 0, name_ptr = 0;
                if (!e.ReadU64(cur, next)) break;
                if (e.ReadU64(cur + 8, name_ptr) && name_ptr) e.HeapFree(name_ptr);
                e.HeapFree(cur);
                cur = next;
            }
            e.WriteU64(root, 0);
        }
        return true;
    });
    // int _callnewh(size_t size): no custom new_handler installed -> return 0 (do not retry allocation).
    reg("_callnewh", [](R& cpu, E&) { Ret(cpu, 0); return true; });

    // msvcp140 error mapping: _Syserror_map(int err) -> const char*, _Winerror_map(int winerr) -> int (POSIX errno).
    struct SysErrCache {
        std::mutex mu;
        std::map<int, uint64_t> strings;
    };
    auto syserr = std::make_shared<SysErrCache>();
    reg("?_Syserror_map@std@@YAPEBDH@Z", [syserr](R& cpu, E& e) {
        const int err = static_cast<int>(e.Arg(0) & 0xFFFFFFFFull);
        std::lock_guard<std::mutex> lk(syserr->mu);
        auto it = syserr->strings.find(err);
        if (it != syserr->strings.end()) {
            Ret(cpu, it->second);
            return true;
        }
        const char* msg = std::strerror(err);
        if (!msg) msg = "unknown error";
        const size_t n = std::strlen(msg) + 1;
        const uint64_t p = e.HeapAlloc(n, true);
        if (!p || !e.WriteMem(p, msg, n)) return false;
        syserr->strings[err] = p;
        Ret(cpu, p);
        return true;
    });
    reg("?_Winerror_map@std@@YAHH@Z", [](R& cpu, E& e) {
        const uint32_t w = static_cast<uint32_t>(e.Arg(0));
        int posix = 0;
        switch (w) {
            case 0: posix = 0; break;
            case 2: case 3: posix = ENOENT; break;
            case 5: posix = EACCES; break;
            case 6: posix = EBADF; break;
            case 8: case 14: posix = ENOMEM; break;
            case 13: case 87: posix = EINVAL; break;
            case 32: case 33: posix = EBUSY; break;
            case 80: case 183: posix = EEXIST; break;
            case 109: case 232: posix = EPIPE; break;
            case 258: posix = ETIMEDOUT; break;
            default: posix = EIO; break;
        }
        Ret(cpu, static_cast<uint32_t>(posix));
        return true;
    });

    // msvcp140 std::exception_ptr (16-byte {_Data1, _Data2} on MSVC x64).
    reg("?__ExceptionPtrCreate@@YAXPEAX@Z", [](R&, E& e) {
        const uint64_t p = e.Arg(0);
        return !p || (e.WriteU64(p, 0) && e.WriteU64(p + 8, 0));
    });
    reg("?__ExceptionPtrDestroy@@YAXPEAX@Z", [](R&, E& e) {
        const uint64_t p = e.Arg(0);
        return !p || (e.WriteU64(p, 0) && e.WriteU64(p + 8, 0));
    });
    reg("?__ExceptionPtrCurrentException@@YAXPEAX@Z", [](R&, E& e) {
        const uint64_t p = e.Arg(0);
        return !p || (e.WriteU64(p, 0) && e.WriteU64(p + 8, 0));
    });
    auto copy_eptr = [](R&, E& e) {
        const uint64_t dst = e.Arg(0), src = e.Arg(1);
        uint64_t a = 0, b = 0;
        if (src) { e.ReadU64(src, a); e.ReadU64(src + 8, b); }
        return !dst || (e.WriteU64(dst, a) && e.WriteU64(dst + 8, b));
    };
    reg("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", copy_eptr);
    reg("?__ExceptionPtrAssign@@YAXPEAXPEBX@Z", copy_eptr);
    reg("?__ExceptionPtrToBool@@YA_NPEBX@Z", [](R& cpu, E& e) {
        const uint64_t p = e.Arg(0);
        uint64_t a = 0, b = 0;
        if (p) { e.ReadU64(p, a); e.ReadU64(p + 8, b); }
        Ret(cpu, (a || b) ? 1 : 0);
        return true;
    });
    reg("?__ExceptionPtrCompare@@YA_NPEBX0@Z", [](R& cpu, E& e) {
        uint64_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
        if (e.Arg(0)) { e.ReadU64(e.Arg(0), a0); e.ReadU64(e.Arg(0) + 8, a1); }
        if (e.Arg(1)) { e.ReadU64(e.Arg(1), b0); e.ReadU64(e.Arg(1) + 8, b1); }
        Ret(cpu, (a0 == b0 && a1 == b1) ? 1 : 0);
        return true;
    });
    reg("?__ExceptionPtrSwap@@YAXPEAX0@Z", [](R&, E& e) {
        const uint64_t pa = e.Arg(0), pb = e.Arg(1);
        if (!pa || !pb) return true;
        uint64_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
        e.ReadU64(pa, a0); e.ReadU64(pa + 8, a1);
        e.ReadU64(pb, b0); e.ReadU64(pb + 8, b1);
        return e.WriteU64(pa, b0) && e.WriteU64(pa + 8, b1) && e.WriteU64(pb, a0) && e.WriteU64(pb + 8, a1);
    });

    // msvcp140 fatal throw helpers: log explicitly and exit cleanly (no C++ EH unwinding yet).
    auto throw_str = [](const char* kind) {
        return [kind](R&, E& e) {
            const std::string msg = e.Arg(0) ? e.ReadCString(e.Arg(0), 512) : "";
            std::fprintf(stderr, "[msvcp140] %s(\"%s\")\n", kind, msg.c_str());
            e.RequestExit(3);
            return true;
        };
    };
    auto throw_code = [](const char* kind) {
        return [kind](R&, E& e) {
            std::fprintf(stderr, "[msvcp140] %s(%d)\n", kind, static_cast<int>(e.Arg(0)));
            e.RequestExit(3);
            return true;
        };
    };
    reg("?_Xbad_alloc@std@@YAXXZ", [](R&, E& e) { std::fprintf(stderr, "[msvcp140] _Xbad_alloc\n"); e.RequestExit(3); return true; });
    reg("?_Xbad_function_call@std@@YAXXZ", [](R&, E& e) { std::fprintf(stderr, "[msvcp140] _Xbad_function_call\n"); e.RequestExit(3); return true; });
    reg("?_Xlength_error@std@@YAXPEBD@Z", throw_str("_Xlength_error"));
    reg("?_Xout_of_range@std@@YAXPEBD@Z", throw_str("_Xout_of_range"));
    reg("?_Throw_C_error@std@@YAXH@Z", throw_code("_Throw_C_error"));
    reg("?_Throw_Cpp_error@std@@YAXH@Z", throw_code("_Throw_Cpp_error"));

    // Windows x64 _JUMP_BUFFER (256 bytes, MSVC <setjmp.h>):
    // +0x00 Frame, +0x08 Rbx, +0x10 Rsp, +0x18 Rbp, +0x20 Rsi, +0x28 Rdi,
    // +0x30 R12, +0x38 R13, +0x40 R14, +0x48 R15, +0x50 Rip, +0x58 MxCsr(u32)+FpCsr(u16)+Spare(u16),
    // +0x60..+0xFF Xmm6..Xmm15 (10 x 16 bytes).
    auto do_setjmp = [](R& cpu, E& e) {
        const uint64_t buf = e.Arg(0);
        const uint64_t frame = e.Arg(1);
        uint64_t ret_rip = 0;
        if (!buf || !e.ReadU64(cpu.gpr[R::RSP], ret_rip)) return false;
        const bool ok =
            e.WriteU64(buf + 0x00, frame) &&
            e.WriteU64(buf + 0x08, cpu.gpr[R::RBX]) &&
            e.WriteU64(buf + 0x10, cpu.gpr[R::RSP] + 8) &&
            e.WriteU64(buf + 0x18, cpu.gpr[R::RBP]) &&
            e.WriteU64(buf + 0x20, cpu.gpr[R::RSI]) &&
            e.WriteU64(buf + 0x28, cpu.gpr[R::RDI]) &&
            e.WriteU64(buf + 0x30, cpu.gpr[R::R12]) &&
            e.WriteU64(buf + 0x38, cpu.gpr[R::R13]) &&
            e.WriteU64(buf + 0x40, cpu.gpr[R::R14]) &&
            e.WriteU64(buf + 0x48, cpu.gpr[R::R15]) &&
            e.WriteU64(buf + 0x50, ret_rip) &&
            e.WriteU32(buf + 0x58, cpu.mxcsr) &&
            e.WriteU32(buf + 0x5C, 0x0000027Fu);
        if (!ok) return false;
        for (int i = 0; i < 10; ++i) {
            if (!e.WriteMem(buf + 0x60 + static_cast<uint64_t>(i) * 16, cpu.ymm[6 + i], 16)) return false;
        }
        Ret(cpu, 0);
        return true;
    };
    reg("__intrinsic_setjmp", do_setjmp);
    reg("__intrinsic_setjmpex", do_setjmp);
    reg("_setjmp", do_setjmp);
    reg("_setjmpex", do_setjmp);
    reg("setjmp", do_setjmp);

    auto do_longjmp = [](R& cpu, E& e) {
        const uint64_t buf = e.Arg(0);
        int val = static_cast<int>(static_cast<uint32_t>(e.Arg(1)));
        if (val == 0) val = 1;
        if (!buf) return false;
        X64CpuState next = cpu;
        uint32_t mxcsr = cpu.mxcsr;
        const bool ok =
            e.ReadU64(buf + 0x08, next.gpr[R::RBX]) &&
            e.ReadU64(buf + 0x10, next.gpr[R::RSP]) &&
            e.ReadU64(buf + 0x18, next.gpr[R::RBP]) &&
            e.ReadU64(buf + 0x20, next.gpr[R::RSI]) &&
            e.ReadU64(buf + 0x28, next.gpr[R::RDI]) &&
            e.ReadU64(buf + 0x30, next.gpr[R::R12]) &&
            e.ReadU64(buf + 0x38, next.gpr[R::R13]) &&
            e.ReadU64(buf + 0x40, next.gpr[R::R14]) &&
            e.ReadU64(buf + 0x48, next.gpr[R::R15]) &&
            e.ReadU64(buf + 0x50, next.rip) &&
            e.ReadU32(buf + 0x58, mxcsr);
        if (!ok) return false;
        next.mxcsr = mxcsr;
        for (int i = 0; i < 10; ++i) {
            if (!e.ReadMem(buf + 0x60 + static_cast<uint64_t>(i) * 16, next.ymm[6 + i], 16)) return false;
        }
        next.gpr[R::RAX] = static_cast<uint64_t>(static_cast<uint32_t>(val));
        e.ResumeGuest(next);
        return true;
    };
    reg("longjmp", do_longjmp);
    reg("_longjmp", do_longjmp);
}

} // namespace macky
