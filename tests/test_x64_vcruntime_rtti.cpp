// x64 shims: vcruntime140 RTTI (__RTDynamicCast, __RTCastToVoid, __RTtypeid), __std_type_info_*, __std_exception_* against
// hand-built MSVC x64 RTTI records (RVAs relative to an image base recovered from the locator's pSelf).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kImage = 0x30000000, kImageSize = 0x20000, kObj = 0x50000, kHeap = 0x60000;
constexpr uint32_t kPriv = 0x04;

struct Rig {
    X64HybridExecutor ex;
    uint64_t rva_next = 0x1000;   // bump allocator inside the "image"
    Rig() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code") && ex.MapRegion(kImage, kImageSize, "image") &&
               ex.MapRegion(kObj, 0x10000, "obj") && ex.MapRegion(kHeap, 0x10000, "scratch"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Alloc(uint64_t n) { const uint64_t r = rva_next; rva_next += (n + 15) & ~15ull; return r; }
    void W32(uint64_t va, int32_t v) { assert(ex.WriteMem(va, &v, 4)); }
    void W64(uint64_t va, uint64_t v) { assert(ex.WriteU64(va, v)); }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("vcruntime140.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    // TypeDescriptor with decorated name ".?AV<n>@@"; returns its RVA.
    uint64_t Td(const std::string& n) {
        const std::string dec = ".?AV" + n + "@@";
        const uint64_t rva = Alloc(0x10 + dec.size() + 1);
        assert(ex.WriteMem(kImage + rva + 0x10, dec.c_str(), dec.size() + 1));
        return rva;
    }
    struct Bcd { uint64_t td; uint32_t contained; int32_t mdisp, pdisp, vdisp; uint32_t attrs; };
    // Builds CHD (+ base array + BCDs) and a COL; returns {col_va}. vtable (col at -8) allocated, returns vptr in `vptr`.
    uint64_t Hierarchy(uint64_t td, uint32_t chd_attrs, const std::vector<Bcd>& bases, uint32_t offset, uint32_t cd, uint64_t& vptr) {
        const uint64_t arr = Alloc(4 * bases.size());
        for (size_t i = 0; i < bases.size(); ++i) {
            const uint64_t b = Alloc(0x1C);
            W32(kImage + b + 0, static_cast<int32_t>(bases[i].td));
            W32(kImage + b + 4, static_cast<int32_t>(bases[i].contained));
            W32(kImage + b + 8, bases[i].mdisp);
            W32(kImage + b + 0xC, bases[i].pdisp);
            W32(kImage + b + 0x10, bases[i].vdisp);
            W32(kImage + b + 0x14, static_cast<int32_t>(bases[i].attrs));
            W32(kImage + arr + 4 * i, static_cast<int32_t>(b));
        }
        const uint64_t chd = Alloc(0x10);
        W32(kImage + chd + 0, 0);
        W32(kImage + chd + 4, static_cast<int32_t>(chd_attrs));
        W32(kImage + chd + 8, static_cast<int32_t>(bases.size()));
        W32(kImage + chd + 0xC, static_cast<int32_t>(arr));
        const uint64_t col = Alloc(0x18);
        W32(kImage + col + 0, 1);
        W32(kImage + col + 4, static_cast<int32_t>(offset));
        W32(kImage + col + 8, static_cast<int32_t>(cd));
        W32(kImage + col + 0xC, static_cast<int32_t>(td));
        W32(kImage + col + 0x10, static_cast<int32_t>(chd));
        W32(kImage + col + 0x14, static_cast<int32_t>(col)); // pSelf
        const uint64_t vt = Alloc(16);
        W64(kImage + vt, kImage + col);
        vptr = kImage + vt + 8;
        return kImage + col;
    }
};

} // namespace

int main() {
    Rig t;
    auto& ex = t.ex;

    // ---- single inheritance: A <- B <- C ----
    const uint64_t tdA = t.Td("A"), tdB = t.Td("B"), tdC = t.Td("C");
    uint64_t vA, vB, vC;
    t.Hierarchy(tdA, 0, {{tdA, 0, 0, -1, 0, 0}}, 0, 0, vA);
    t.Hierarchy(tdB, 0, {{tdB, 1, 0, -1, 0, 0}, {tdA, 0, 0, -1, 0, 0}}, 0, 0, vB);
    t.Hierarchy(tdC, 0, {{tdC, 2, 0, -1, 0, 0}, {tdB, 1, 0, -1, 0, 0}, {tdA, 0, 0, -1, 0, 0}}, 0, 0, vC);
    const uint64_t oA = kObj, oB = kObj + 0x100, oC = kObj + 0x200;
    t.W64(oA, vA); t.W64(oB, vB); t.W64(oC, vC);
    const uint64_t A = kImage + tdA, B = kImage + tdB, C = kImage + tdC;

    assert(t.Call("__RTDynamicCast", {0, 0, A, B, 0}) == 0);              // nullptr
    assert(t.Call("__RTDynamicCast", {oB, 0, B, B, 0}) == oB);            // same class
    assert(t.Call("__RTDynamicCast", {oC, 0, C, A, 0}) == oC);            // up-cast
    assert(t.Call("__RTDynamicCast", {oC, 0, A, C, 0}) == oC);            // down-cast OK (A* really a C)
    assert(t.Call("__RTDynamicCast", {oC, 0, A, B, 0}) == oC);            // down to the middle
    assert(t.Call("__RTDynamicCast", {oA, 0, A, B, 0}) == 0);             // down-cast fails: A is only an A
    assert(t.Call("__RTDynamicCast", {oB, 0, A, C, 0}) == 0);             // B is not a C
    assert(t.Call("__RTDynamicCast", {oA, 0, A, B, 1}) == 0);             // reference form: logs, no crash

    // ---- multiple inheritance: X, Y <- Z (Y at +0x10, vtable offset 0x10); also Q : Z with a private Y ----
    const uint64_t tdX = t.Td("X"), tdY = t.Td("Y"), tdZ = t.Td("Z");
    uint64_t vX, vY, vZ0, vZ1;
    t.Hierarchy(tdX, 0, {{tdX, 0, 0, -1, 0, 0}}, 0, 0, vX);
    t.Hierarchy(tdY, 0, {{tdY, 0, 0, -1, 0, 0}}, 0, 0, vY);
    t.Hierarchy(tdZ, 1, {{tdZ, 2, 0, -1, 0, 0}, {tdX, 0, 0, -1, 0, 0}, {tdY, 0, 0x10, -1, 0, 0}}, 0, 0, vZ0);
    t.Hierarchy(tdZ, 1, {{tdZ, 2, 0, -1, 0, 0}, {tdX, 0, 0, -1, 0, 0}, {tdY, 0, 0x10, -1, 0, 0}}, 0x10, 0, vZ1); // Y-in-Z vtable
    (void)vX; (void)vY;
    const uint64_t oZ = kObj + 0x400;
    t.W64(oZ, vZ0); t.W64(oZ + 0x10, vZ1);
    const uint64_t X = kImage + tdX, Y = kImage + tdY, Z = kImage + tdZ;
    assert(t.Call("__RTDynamicCast", {oZ, 0, X, Z, 0}) == oZ);                 // down X* -> Z*
    assert(t.Call("__RTDynamicCast", {oZ + 0x10, 0, Y, Z, 0}) == oZ);          // down from the offset base (offset != 0)
    assert(t.Call("__RTDynamicCast", {oZ, 0, X, Y, 0}) == oZ + 0x10);          // cross-cast X* -> Y* (mdisp != 0)
    assert(t.Call("__RTDynamicCast", {oZ + 0x10, 0, Y, X, 0}) == oZ);          // cross-cast Y* -> X*
    assert(t.Call("__RTCastToVoid", {oZ + 0x10}) == oZ && t.Call("__RTCastToVoid", {0}) == 0);
    assert(t.Call("__RTtypeid", {oZ + 0x10}) == Z && t.Call("__RTtypeid", {oC}) == C && t.Call("__RTtypeid", {0}) == 0);

    // Private base: Q : Z, private Y. Cross-cast X*->Y* must fail; public X still reachable.
    const uint64_t tdQ = t.Td("Q");
    uint64_t vQ0, vQ1;
    t.Hierarchy(tdQ, 1, {{tdQ, 2, 0, -1, 0, 0}, {tdX, 0, 0, -1, 0, 0}, {tdY, 0, 0x10, -1, 0, kPriv}}, 0, 0, vQ0);
    t.Hierarchy(tdQ, 1, {{tdQ, 2, 0, -1, 0, 0}, {tdX, 0, 0, -1, 0, 0}, {tdY, 0, 0x10, -1, 0, kPriv}}, 0x10, 0, vQ1);
    const uint64_t oQ = kObj + 0x500;
    t.W64(oQ, vQ0); t.W64(oQ + 0x10, vQ1);
    assert(t.Call("__RTDynamicCast", {oQ, 0, X, Y, 0}) == 0);
    assert(t.Call("__RTDynamicCast", {oQ + 0x10, 0, Y, kImage + tdQ, 0}) == 0);      // Y is a private base of Q: no down-cast
    assert(t.Call("__RTDynamicCast", {oQ, 0, X, kImage + tdQ, 0}) == oQ);            // X is public: down-cast works

    // ---- ambiguity: W holds two X sub-objects; W* -> X* is ambiguous ----
    const uint64_t tdW = t.Td("W");
    uint64_t vW;
    t.Hierarchy(tdW, 1 | 4, {{tdW, 2, 0, -1, 0, 0}, {tdX, 0, 0, -1, 0, 0}, {tdX, 0, 0x10, -1, 0, 0}}, 0, 0, vW);
    const uint64_t oW = kObj + 0x600;
    t.W64(oW, vW);
    assert(t.Call("__RTDynamicCast", {oW, 0, kImage + tdW, X, 0}) == 0);

    // ---- virtual inheritance: D : virtual V. D {vptr @0, vbptr @8}; V at oD+0x20 (vbtable[1] = 0x18, pdisp 8) ----
    const uint64_t tdV = t.Td("V"), tdD = t.Td("D");
    uint64_t vD, vVinD;
    t.Hierarchy(tdD, 2, {{tdD, 1, 0, -1, 0, 0}, {tdV, 0, 0, 8, 4, 0x10}}, 0, 0, vD);
    t.Hierarchy(tdD, 2, {{tdD, 1, 0, -1, 0, 0}, {tdV, 0, 0, 8, 4, 0x10}}, 0x20, 0, vVinD);
    const uint64_t oD = kObj + 0x700, vbt = kObj + 0x780;
    t.W64(oD, vD); t.W64(oD + 8, vbt); t.W64(oD + 0x20, vVinD);
    t.W32(vbt, 0); t.W32(vbt + 4, 0x18);
    assert(t.Call("__RTDynamicCast", {oD + 0x20, 0, kImage + tdV, kImage + tdD, 0}) == oD);        // V* -> D* through pdisp/vdisp
    assert(t.Call("__RTDynamicCast", {oD, 0, kImage + tdD, kImage + tdV, 0}) == oD + 0x20);        // D* -> V*
    assert(t.Call("__RTCastToVoid", {oD + 0x20}) == oD);

    // ---- TypeDescriptor equality by decorated name when the addresses differ ----
    const uint64_t tdA2 = t.Td("A");
    assert(tdA2 != tdA);
    assert(t.Call("__RTDynamicCast", {oC, 0, kImage + tdA2, C, 0}) == oC);
    assert(t.Call("__RTDynamicCast", {oC, 0, C, kImage + tdA2, 0}) == oC);

    // ---- __std_type_info_* (data = &type_info + 8) ----
    const uint64_t dA = A + 8, dB = B + 8, dA2 = kImage + tdA2 + 8;
    const uint64_t nm = t.Call("__std_type_info_name", {dA, 0});
    assert(nm != 0 && ex.ReadCString(nm) == "class A");
    assert(t.Call("__std_type_info_name", {dA, 0}) == nm && t.U64(dA) == nm); // cached in _UndecoratedName
    assert(ex.ReadCString(t.Call("__std_type_info_name", {kImage + tdZ + 8, 0})) == "class Z");
    assert(static_cast<int32_t>(t.Call("__std_type_info_compare", {dA, dB})) < 0);
    assert(static_cast<int32_t>(t.Call("__std_type_info_compare", {dB, dA})) > 0);
    assert(static_cast<int32_t>(t.Call("__std_type_info_compare", {dA, dA2})) == 0);
    uint64_t h = 14695981039346656037ull;
    for (const char* p = "?AVA@@"; *p; ++p) { h ^= static_cast<uint8_t>(*p); h *= 1099511628211ull; }
    assert(t.Call("__std_type_info_hash", {dA}) == h && t.Call("__std_type_info_hash", {dA2}) == h);
    assert(t.Call("__std_type_info_hash", {dB}) != h);

    // ---- __std_exception_copy / destroy ----
    const uint64_t from = kHeap, to = kHeap + 0x20, str = kHeap + 0x100;
    assert(ex.WriteMem(str, "boom", 5));
    t.W64(from, str);
    const uint8_t one = 1, zero = 0;
    assert(ex.WriteMem(from + 8, &one, 1));
    t.Call("__std_exception_copy", {from, to});
    const uint64_t copy = t.U64(to);
    uint8_t fl = 0;
    assert(ex.ReadMem(to + 8, &fl, 1) && fl == 1);
    assert(copy != 0 && copy != str && ex.ReadCString(copy) == "boom");
    t.Call("__std_exception_destroy", {to});
    assert(t.U64(to) == 0 && ex.ReadMem(to + 8, &fl, 1) && fl == 0);
    assert(ex.WriteMem(from + 8, &zero, 1));                                   // static message: shared, not freed
    t.Call("__std_exception_copy", {from, to});
    assert(t.U64(to) == str && ex.ReadMem(to + 8, &fl, 1) && fl == 0);
    t.Call("__std_exception_destroy", {to});
    assert(t.U64(to) == 0);

    // ---- per-thread exception slots ----
    const uint64_t ce = t.Call("__current_exception", {});
    assert(ce != 0 && t.Call("__current_exception", {}) == ce && t.Call("__current_exception_context", {}) == ce + 8);

    // ---- _callnewh, __std_type_info_destroy_list, _Syserror_map, _Winerror_map, __ExceptionPtr* ----
    assert(t.Call("_callnewh", {64}) == 0);
    const uint64_t ti_root = kHeap + 0x200;
    const uint64_t ti_node = ex.HeapAlloc(16, true);
    const uint64_t ti_str = ex.HeapAlloc(8, true);
    assert(ti_node && ti_str);
    t.W64(ti_root, ti_node);
    t.W64(ti_node, 0);
    t.W64(ti_node + 8, ti_str);
    t.Call("__std_type_info_destroy_list", {ti_root});
    assert(t.U64(ti_root) == 0);

    const uint64_t se = t.Call("?_Syserror_map@std@@YAPEBDH@Z", {2});
    assert(se != 0 && !ex.ReadCString(se).empty());
    assert(t.Call("?_Syserror_map@std@@YAPEBDH@Z", {2}) == se);
    assert(t.Call("?_Winerror_map@std@@YAHH@Z", {2}) != 0);
    assert(t.Call("?_Winerror_map@std@@YAHH@Z", {0}) == 0);

    const uint64_t ep1 = kHeap + 0x240, ep2 = kHeap + 0x260;
    t.W64(ep1, 0x1111); t.W64(ep1 + 8, 0x2222);
    t.Call("?__ExceptionPtrCreate@@YAXPEAX@Z", {ep1});
    assert(t.U64(ep1) == 0 && t.U64(ep1 + 8) == 0);
    assert(t.Call("?__ExceptionPtrToBool@@YA_NPEBX@Z", {ep1}) == 0);
    t.W64(ep1, 0xCAFE); t.W64(ep1 + 8, 0xBEEF);
    assert(t.Call("?__ExceptionPtrToBool@@YA_NPEBX@Z", {ep1}) == 1);
    t.Call("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", {ep2, ep1});
    assert(t.Call("?__ExceptionPtrCompare@@YA_NPEBX0@Z", {ep1, ep2}) == 1);
    t.Call("?__ExceptionPtrDestroy@@YAXPEAX@Z", {ep2});
    assert(t.Call("?__ExceptionPtrCompare@@YA_NPEBX0@Z", {ep1, ep2}) == 0);

    // ---- __intrinsic_setjmp / longjmp roundtrip ----
    {
        const uint64_t jbuf = kHeap + 0x300;
        const uint64_t setjmp_tramp = ex.AddImportTrampoline("vcruntime140.dll", "__intrinsic_setjmp");
        const uint64_t longjmp_tramp = ex.AddImportTrampoline("vcruntime140.dll", "longjmp");
        assert(setjmp_tramp && longjmp_tramp);

        // Guest snippet:
        //   mov rbx, 0x1122334455667788
        //   mov rcx, jbuf; xor edx, edx; mov rax, setjmp_tramp; call rax
        //   test eax, eax; jnz done
        //   mov rbx, 0xDEADBEEF; mov rcx, jbuf; mov edx, 42; mov rax, longjmp_tramp; call rax
        // done:
        //   add rax, rbx; ret   (should return 42 + 0x1122334455667788)
        std::vector<uint8_t> code;
        auto push64 = [&](uint64_t v) {
            for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(v >> (i * 8)));
        };
        auto emit = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b.begin(), b.end()); };
        emit({0x48, 0x83, 0xEC, 0x28});                               // sub rsp, 0x28
        emit({0x48, 0xBB}); push64(0x1122334455667788ull);            // mov rbx, imm64
        emit({0x48, 0xB9}); push64(jbuf);                             // mov rcx, jbuf
        emit({0x31, 0xD2});                                           // xor edx, edx
        emit({0x48, 0xB8}); push64(setjmp_tramp);                     // mov rax, setjmp_tramp
        emit({0xFF, 0xD0});                                           // call rax
        emit({0x85, 0xC0});                                           // test eax, eax
        const size_t jnz_pos = code.size();
        emit({0x75, 0x00});                                           // jnz done
        emit({0x48, 0xC7, 0xC3, 0xEF, 0xBE, 0xAD, 0xDE});             // mov rbx, 0xffffffffdeadbeef
        emit({0x48, 0xB9}); push64(jbuf);                             // mov rcx, jbuf
        emit({0xBA, 42, 0x00, 0x00, 0x00});                           // mov edx, 42
        emit({0x48, 0xB8}); push64(longjmp_tramp);                    // mov rax, longjmp_tramp
        emit({0xFF, 0xD0});                                           // call rax
        const size_t done_pos = code.size();
        code[jnz_pos + 1] = static_cast<uint8_t>(done_pos - (jnz_pos + 2));
        emit({0x48, 0x01, 0xD8});                                     // add rax, rbx
        emit({0x48, 0x83, 0xC4, 0x28});                               // add rsp, 0x28
        emit({0xC3});                                                 // ret

        const uint64_t code_va = kHeap + 0x500;
        assert(ex.WriteMem(code_va, code.data(), code.size()));
        const auto r = ex.Run(code_va, 10000);
        assert(r.reason == X64StopReason::Returned);
        assert(ex.Cpu().gpr[macky::X64CpuState::RAX] == 0x1122334455667788ull + 42ull);
    }

    std::printf("test_x64_vcruntime_rtti OK\n");
    return 0;
}
