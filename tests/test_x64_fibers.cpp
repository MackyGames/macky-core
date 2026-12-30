// x64 shims: Win32 fibers and Fiber Local Storage.
//
// This test runs real x64 guest machine code (hand-assembled bytes in a mapped guest code segment) that:
//   - converts the main thread to a fiber with ConvertThreadToFiber(paramA) and checks gs:[0x20] and
//     *(uint64_t*)fiber == paramA;
//   - creates a second fiber with CreateFiber(0, fiberB, paramB);
//   - ping-pongs A -> SwitchToFiber(B) -> B changes shared state and switches back to A; A checks
//     callee-saved registers (RBX, R12, XMM6), switches to B again; B resumes after its own switch,
//     checks its callee-saved registers, records progress and switches back to A;
//   - deletes B, converts the thread back with ConvertFiberToThread, verifies IsThreadAFiber() == FALSE,
//     and finally exercises ConvertThreadToFiberEx.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_fibers.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
using E = X64HybridExecutor;

namespace {

constexpr uint64_t kCode = 0x10000, kCodeSize = 0x2000;
constexpr uint64_t kScratch = 0x60000, kScratchSize = 0x10000;
constexpr uint64_t kFiberBOffset = 0x1000;

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12 };

enum Off : uint64_t {
    FIBER_A = 0x00,
    A_TEB_FIBER = 0x08,
    A_FIBER_DATA = 0x10,
    A_IS_FIBER = 0x18,
    A_GET_CURRENT = 0x20,
    A_GET_DATA = 0x28,
    FIBER_B = 0x30,
    PARAM_B = 0x38,
    B_TEB_FIBER = 0x40,
    B_GET_CURRENT = 0x48,
    B_GET_DATA = 0x50,
    B_RAN = 0x58,
    B_STATE_DONE = 0x60,
    A_RBX_1 = 0x68,
    A_R12_1 = 0x70,
    A_XMM6_1 = 0x78,
    A_RBX_2 = 0x80,
    A_R12_2 = 0x88,
    A_XMM6_2 = 0x90,
    B_RBX = 0x98,
    B_R12 = 0xA0,
    B_XMM6 = 0xA8,
    CONVERTED_BACK = 0xB0,
    A_IS_FIBER_AFTER = 0xB8,
    A_TEB_FIBER_AFTER = 0xC0,
    EX_FIBER = 0xC8,
    EX_FIBER_DATA = 0xD0,
    EX_CURRENT = 0xD8,
    EX_CONVERTED = 0xE0,
};

constexpr uint64_t kParamA = 0x1111AAAA2222BBBBull;
constexpr uint64_t kParamB = 0x3333CCCC4444DDDDull;
constexpr uint64_t kParamC = 0x5555EEEE6666FFFFull;
constexpr uint64_t kARbx = 0x1111222233334444ull;
constexpr uint64_t kAR12 = 0x5555666677778888ull;
constexpr uint64_t kAXmm6 = 0x8899AABBCCDDEEFFull;
constexpr uint64_t kBRbx = 0xBBBB1111BBBB2222ull;
constexpr uint64_t kBR12 = 0xCCCC3333CCCC4444ull;
constexpr uint64_t kBXmm6 = 0xDDDD5555DDDD6666ull;

struct Asm {
    std::vector<uint8_t> b;
    void byte(uint8_t v) { b.push_back(v); }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void mov_imm64(int reg, uint64_t v) {
        byte(static_cast<uint8_t>(0x48 | (reg >= 8 ? 1 : 0)));
        byte(static_cast<uint8_t>(0xB8 + (reg & 7)));
        u64(v);
    }
    void mov_rr(int dst, int src) {
        byte(static_cast<uint8_t>(0x48 | (src >= 8 ? 4 : 0) | (dst >= 8 ? 1 : 0)));
        byte(0x89);
        byte(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
    }
    void call_rax() {
        byte(0xFF);
        byte(0xD0);
    }
    void call_import(uint64_t target) {
        mov_imm64(RAX, target);
        call_rax();
    }
    // mov r10, va; mov [r10], rax
    void store_rax_at(uint64_t va) {
        mov_imm64(R10, va);
        byte(0x49);
        byte(0x89);
        byte(0x02);
    }
    // mov r10, va; mov rax, [r10]
    void load_rax_at(uint64_t va) {
        mov_imm64(R10, va);
        byte(0x49);
        byte(0x8B);
        byte(0x02);
    }
    // mov rax, qword ptr gs:[0x20]  (TEB.NtTib.FiberData)
    void mov_rax_gs_fiber() {
        for (uint8_t v : {0x65, 0x48, 0x8B, 0x04, 0x25, 0x20, 0x00, 0x00, 0x00}) byte(v);
    }
    // mov rax, [rax]
    void mov_rax_ptr_rax() {
        for (uint8_t v : {0x48, 0x8B, 0x00}) byte(v);
    }
    // movq xmm6, rax
    void movq_xmm6_rax() {
        for (uint8_t v : {0x66, 0x48, 0x0F, 0x6E, 0xF0}) byte(v);
    }
    // movq rax, xmm6
    void movq_rax_xmm6() {
        for (uint8_t v : {0x66, 0x48, 0x0F, 0x7E, 0xF0}) byte(v);
    }
    void ret() { byte(0xC3); }
    void pad_to(size_t off) {
        while (b.size() < off) byte(0x90);
    }
};

struct Rig {
    E ex;
    Rig() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, kCodeSize, "code"));
        assert(ex.MapRegion(kScratch, kScratchSize, "scratch"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    }
    uint64_t T(const char* fn) { return ex.AddImportTrampoline("kernel32.dll", fn); }
    uint64_t U64(uint64_t off) {
        uint64_t v = 0;
        assert(ex.ReadU64(kScratch + off, v));
        return v;
    }
    void Load(const Asm& a) { assert(ex.WriteMem(kCode, a.b.data(), a.b.size())); }
};

void TestFibers() {
    Rig r;
    const uint64_t tConvert = r.T("ConvertThreadToFiber");
    const uint64_t tConvertEx = r.T("ConvertThreadToFiberEx");
    const uint64_t tCreate = r.T("CreateFiber");
    const uint64_t tSwitch = r.T("SwitchToFiber");
    const uint64_t tDelete = r.T("DeleteFiber");
    const uint64_t tToThread = r.T("ConvertFiberToThread");
    const uint64_t tGetCurrent = r.T("GetCurrentFiber");
    const uint64_t tGetData = r.T("GetFiberData");
    const uint64_t tIsFiber = r.T("IsThreadAFiber");
    const auto S = [](uint64_t off) { return kScratch + off; };
    const uint64_t fiberBVa = kCode + kFiberBOffset;

    Asm a;
    // ---- main fiber A ----
    a.mov_imm64(RCX, kParamA);
    a.call_import(tConvert);
    a.store_rax_at(S(FIBER_A));

    a.mov_rax_gs_fiber();
    a.store_rax_at(S(A_TEB_FIBER));

    a.mov_rax_gs_fiber();
    a.mov_rax_ptr_rax();
    a.store_rax_at(S(A_FIBER_DATA));

    a.call_import(tIsFiber);
    a.store_rax_at(S(A_IS_FIBER));

    a.call_import(tGetCurrent);
    a.store_rax_at(S(A_GET_CURRENT));

    a.call_import(tGetData);
    a.store_rax_at(S(A_GET_DATA));

    // CreateFiber(0, fiberB, paramB)
    a.mov_imm64(RCX, 0);
    a.mov_imm64(RDX, fiberBVa);
    a.mov_imm64(R8, kParamB);
    a.call_import(tCreate);
    a.store_rax_at(S(FIBER_B));

    a.mov_imm64(RBX, kARbx);
    a.mov_imm64(R12, kAR12);
    a.mov_imm64(RAX, kAXmm6);
    a.movq_xmm6_rax();

    // SwitchToFiber(B); resumes here after B's first switch back to A
    a.load_rax_at(S(FIBER_B));
    a.mov_rr(RCX, RAX);
    a.call_import(tSwitch);
    a.mov_rr(RAX, RBX);
    a.store_rax_at(S(A_RBX_1));
    a.mov_rr(RAX, R12);
    a.store_rax_at(S(A_R12_1));
    a.movq_rax_xmm6();
    a.store_rax_at(S(A_XMM6_1));

    // SwitchToFiber(B) again; resumes here after B completes and switches back
    a.load_rax_at(S(FIBER_B));
    a.mov_rr(RCX, RAX);
    a.call_import(tSwitch);
    a.mov_rr(RAX, RBX);
    a.store_rax_at(S(A_RBX_2));
    a.mov_rr(RAX, R12);
    a.store_rax_at(S(A_R12_2));
    a.movq_rax_xmm6();
    a.store_rax_at(S(A_XMM6_2));

    // DeleteFiber(B)
    a.load_rax_at(S(FIBER_B));
    a.mov_rr(RCX, RAX);
    a.call_import(tDelete);

    a.call_import(tToThread);
    a.store_rax_at(S(CONVERTED_BACK));

    a.call_import(tIsFiber);
    a.store_rax_at(S(A_IS_FIBER_AFTER));

    a.mov_rax_gs_fiber();
    a.store_rax_at(S(A_TEB_FIBER_AFTER));

    // ConvertThreadToFiberEx(paramC, FIBER_FLAG_FLOAT_SWITCH)
    a.mov_imm64(RCX, kParamC);
    a.mov_imm64(RDX, 1);
    a.call_import(tConvertEx);
    a.store_rax_at(S(EX_FIBER));
    a.mov_rax_ptr_rax();
    a.store_rax_at(S(EX_FIBER_DATA));
    a.call_import(tGetCurrent);
    a.store_rax_at(S(EX_CURRENT));
    a.call_import(tToThread);
    a.store_rax_at(S(EX_CONVERTED));
    a.ret();

    a.pad_to(kFiberBOffset);

    // ---- fiber B: starts with RCX = paramB ----
    a.mov_rr(RAX, RCX);
    a.store_rax_at(S(PARAM_B));
    a.mov_rax_gs_fiber();
    a.store_rax_at(S(B_TEB_FIBER));
    a.call_import(tGetCurrent);
    a.store_rax_at(S(B_GET_CURRENT));
    a.call_import(tGetData);
    a.store_rax_at(S(B_GET_DATA));

    a.mov_imm64(RBX, kBRbx);
    a.mov_imm64(R12, kBR12);
    a.mov_imm64(RAX, kBXmm6);
    a.movq_xmm6_rax();

    a.mov_imm64(RAX, 1);
    a.store_rax_at(S(B_RAN));

    // SwitchToFiber(A)
    a.load_rax_at(S(FIBER_A));
    a.mov_rr(RCX, RAX);
    a.call_import(tSwitch);

    // B resumes here after A's second switch to B
    a.mov_rr(RAX, RBX);
    a.store_rax_at(S(B_RBX));
    a.mov_rr(RAX, R12);
    a.store_rax_at(S(B_R12));
    a.movq_rax_xmm6();
    a.store_rax_at(S(B_XMM6));

    a.mov_imm64(RAX, 2);
    a.store_rax_at(S(B_STATE_DONE));

    // final SwitchToFiber(A)
    a.load_rax_at(S(FIBER_A));
    a.mov_rr(RCX, RAX);
    a.call_import(tSwitch);
    a.ret();

    r.Load(a);
    const auto res = r.ex.Run(kCode, 1000000);
    if (res.reason != X64StopReason::Returned)
        std::fprintf(stderr, "test_x64_fibers: run ended reason=%d %s rip=0x%llx\n", static_cast<int>(res.reason),
                     res.error.c_str(), static_cast<unsigned long long>(res.rip));
    assert(res.reason == X64StopReason::Returned);

    const uint64_t fiberA = r.U64(FIBER_A);
    const uint64_t fiberB = r.U64(FIBER_B);
    const uint64_t exFiber = r.U64(EX_FIBER);
    assert(fiberA != 0 && fiberB != 0 && exFiber != 0);
    assert(r.U64(A_TEB_FIBER) == fiberA);
    assert(r.U64(A_FIBER_DATA) == kParamA);
    assert(r.U64(A_IS_FIBER) == 1);
    assert(r.U64(A_GET_CURRENT) == fiberA);
    assert(r.U64(A_GET_DATA) == kParamA);

    assert(r.U64(PARAM_B) == kParamB);
    assert(r.U64(B_TEB_FIBER) == fiberB);
    assert(r.U64(B_GET_CURRENT) == fiberB);
    assert(r.U64(B_GET_DATA) == kParamB);
    assert(r.U64(B_RAN) == 1);
    assert(r.U64(B_STATE_DONE) == 2);

    assert(r.U64(A_RBX_1) == kARbx && r.U64(A_RBX_2) == kARbx);
    assert(r.U64(A_R12_1) == kAR12 && r.U64(A_R12_2) == kAR12);
    assert(r.U64(A_XMM6_1) == kAXmm6 && r.U64(A_XMM6_2) == kAXmm6);
    assert(r.U64(B_RBX) == kBRbx);
    assert(r.U64(B_R12) == kBR12);
    assert(r.U64(B_XMM6) == kBXmm6);

    assert(r.U64(CONVERTED_BACK) == 1);
    assert(r.U64(A_IS_FIBER_AFTER) == 0);
    assert(r.U64(A_TEB_FIBER_AFTER) == 0);

    assert(r.U64(EX_FIBER_DATA) == kParamC);
    assert(r.U64(EX_CURRENT) == exFiber);
    assert(r.U64(EX_CONVERTED) == 1);
    std::printf("[test_x64_fibers] fiber ping-pong, callee-saved registers and gs:[0x20] OK (%llu imports)\n",
                static_cast<unsigned long long>(r.ex.ImportLog().size()));
}

void TestFiberReturnStopsRun() {
    Rig r;
    const uint64_t tConvert = r.T("ConvertThreadToFiber");
    const uint64_t tCreate = r.T("CreateFiber");
    const uint64_t tSwitch = r.T("SwitchToFiber");
    const auto S = [](uint64_t off) { return kScratch + off; };
    const uint64_t fiberVa = kCode + kFiberBOffset;

    Asm a;
    a.mov_imm64(RCX, kParamA);
    a.call_import(tConvert);
    a.store_rax_at(S(FIBER_A));
    a.mov_imm64(RCX, 0);
    a.mov_imm64(RDX, fiberVa);
    a.mov_imm64(R8, kParamB);
    a.call_import(tCreate);
    a.store_rax_at(S(FIBER_B));
    a.load_rax_at(S(FIBER_B));
    a.mov_rr(RCX, RAX);
    a.call_import(tSwitch);
    a.ret();
    a.pad_to(kFiberBOffset);
    a.ret(); // fiber start routine returns without SwitchToFiber: must stop cleanly

    r.Load(a);
    const auto res = r.ex.Run(kCode, 1000000);
    assert(res.reason == X64StopReason::ShimFailed);
    assert(res.error.find("fiber") != std::string::npos);
    std::printf("[test_x64_fibers] fiber return sentinel stops the run cleanly OK\n");
}

} // namespace

int main() {
    TestFibers();
    TestFiberReturnStopsRun();
    std::printf("[test_x64_fibers] OK\n");
    return 0;
}
