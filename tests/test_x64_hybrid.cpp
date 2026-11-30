#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64RunResult;
using macky::X64StopReason;
namespace fl = macky::x64flags;

namespace {

constexpr uint64_t kCode = 0x10000;
constexpr uint64_t kData = 0x11000;

// Tiny byte emitter for hand-assembled snippets at kCode.
struct Code {
    std::vector<uint8_t> b;
    void Emit(std::initializer_list<uint8_t> bytes) { b.insert(b.end(), bytes); }
    void Imm32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void Imm64(uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    uint64_t Here() const { return kCode + b.size(); }
    // disp32 for a RIP-relative operand to `target`, with `tail` immediate bytes still to come.
    void RipDisp(uint64_t target, size_t tail = 0) { Imm32(static_cast<uint32_t>(target - (Here() + 4 + tail))); }
};

void Setup(X64HybridExecutor& ex, const Code& c) {
    assert(ex.Reset());
    assert(ex.MapRegion(kCode, 0x2000, "code"));
    assert(ex.WriteMem(kCode, c.b.data(), c.b.size()));
}

void TestArithmeticAndFlags() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x48, 0xB8}); c.Imm64(0x7FFFFFFFFFFFFFFFull); // mov rax, INT64_MAX
    c.Emit({0x48, 0x83, 0xC0, 0x01});                     // add rax, 1
    c.Emit({0xC3});
    Setup(ex, c);
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    assert(r.steps == 3);
    assert(r.final_cpu.gpr[X64CpuState::RAX] == 0x8000000000000000ull);
    assert(r.final_cpu.Flag(fl::OF) && r.final_cpu.Flag(fl::SF));
    assert(!r.final_cpu.Flag(fl::CF) && !r.final_cpu.Flag(fl::ZF));

    // Borrow, 32-bit zero extension, ADC, IMUL, shifts, CMP + SETcc / CMOVcc.
    Code d;
    d.Emit({0x31, 0xC0});                         // xor eax, eax
    d.Emit({0x48, 0x83, 0xE8, 0x01});             // sub rax, 1      -> -1, CF=1
    d.Emit({0x48, 0xC7, 0xC3, 0xFF, 0xFF, 0xFF, 0xFF}); // mov rbx, -1
    d.Emit({0xBB, 0x05, 0x00, 0x00, 0x00});       // mov ebx, 5      -> rbx = 5 (zero-extends)
    d.Emit({0x48, 0x83, 0xD3, 0x00});             // adc rbx, 0      (CF from sub was clobbered? no: mov keeps flags) -> 6
    d.Emit({0x48, 0x6B, 0xCB, 0x07});             // imul rcx, rbx, 7 -> 42
    d.Emit({0x48, 0xC1, 0xE1, 0x04});             // shl rcx, 4      -> 672
    d.Emit({0x48, 0x83, 0xF9, 0x10});             // cmp rcx, 16
    d.Emit({0x0F, 0x97, 0xC2});                   // seta dl
    d.Emit({0x48, 0x0F, 0x44, 0xF3});             // cmove rsi, rbx  (not taken)
    d.Emit({0x48, 0x0F, 0x47, 0xFB});             // cmova rdi, rbx  (taken)
    d.Emit({0x48, 0xF7, 0xD8});                   // neg rax         -> 1, CF=1
    d.Emit({0xC3});
    Setup(ex, d);
    ex.Cpu().gpr[X64CpuState::RSI] = 0x1234;
    r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    const auto& g = r.final_cpu.gpr;
    assert(g[X64CpuState::RBX] == 6);
    assert(g[X64CpuState::RCX] == 672);
    assert((g[X64CpuState::RDX] & 0xFF) == 1);
    assert(g[X64CpuState::RSI] == 0x1234);
    assert(g[X64CpuState::RDI] == 6);
    assert(g[X64CpuState::RAX] == 1 && r.final_cpu.Flag(fl::CF));
    std::cout << "[x64_hybrid] arithmetic + flags OK" << std::endl;
}

void TestRipRelative() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x48, 0x8B, 0x05}); c.RipDisp(kData);          // mov rax, [rip -> kData]
    c.Emit({0x48, 0x8D, 0x0D}); c.RipDisp(kData);          // lea rcx, [rip -> kData]
    c.Emit({0x48, 0xC7, 0x05}); c.RipDisp(kData + 8, 4); c.Imm32(42); // mov qword [rip -> kData+8], 42
    c.Emit({0xC3});
    Setup(ex, c);
    assert(ex.WriteU64(kData, 0xDEADBEEFCAFEF00Dull));
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    assert(r.final_cpu.gpr[X64CpuState::RAX] == 0xDEADBEEFCAFEF00Dull);
    assert(r.final_cpu.gpr[X64CpuState::RCX] == kData);
    uint64_t v = 0;
    assert(ex.ReadU64(kData + 8, v) && v == 42);
    std::cout << "[x64_hybrid] RIP-relative OK" << std::endl;
}

void TestCallRet() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xE8, 0x06, 0x00, 0x00, 0x00}); // call +6 -> kCode + 0x0B
    c.Emit({0x48, 0x83, 0xC0, 0x01});       // add rax, 1
    c.Emit({0xC3});                         // ret
    c.Emit({0xCC});
    c.Emit({0x53});                         // push rbx
    c.Emit({0xB8, 0x0A, 0x00, 0x00, 0x00}); // mov eax, 10
    c.Emit({0x5B});                         // pop rbx
    c.Emit({0xC3});
    Setup(ex, c);
    const uint64_t rsp0 = ex.Cpu().gpr[X64CpuState::RSP] & ~0xFull;
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    assert(r.final_cpu.gpr[X64CpuState::RAX] == 11);
    assert(r.final_cpu.gpr[X64CpuState::RSP] == rsp0); // sentinel popped too
    std::cout << "[x64_hybrid] CALL/RET OK" << std::endl;
}

void TestImportAbi() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x48, 0x83, 0xEC, 0x38});                         // sub rsp, 0x38
    c.Emit({0x48, 0xC7, 0x44, 0x24, 0x20}); c.Imm32(5);       // mov qword [rsp+0x20], 5
    c.Emit({0xB9}); c.Imm32(1);                               // mov ecx, 1
    c.Emit({0xBA}); c.Imm32(2);                               // mov edx, 2
    c.Emit({0x41, 0xB8}); c.Imm32(3);                         // mov r8d, 3
    c.Emit({0x41, 0xB9}); c.Imm32(4);                         // mov r9d, 4
    const uint64_t call_rip = c.Here();
    c.Emit({0xFF, 0x15}); c.RipDisp(kData);                   // call [rip -> IAT slot]
    const uint64_t ret_rip = c.Here();
    c.Emit({0x48, 0x83, 0xC4, 0x38});                         // add rsp, 0x38
    c.Emit({0xC3});
    Setup(ex, c);
    const uint64_t tramp = ex.AddImportTrampoline("KERNEL32.dll", "Sum5");
    assert(tramp != 0 && ex.TrampolineFor("kernel32.dll", "Sum5") == tramp);
    assert(ex.WriteU64(kData, tramp));
    bool called = false;
    ex.RegisterImport("kernel32.dll!Sum5", [&](X64CpuState& cpu, X64HybridExecutor& e) {
        called = true;
        assert(e.Arg(0) == 1 && e.Arg(1) == 2 && e.Arg(2) == 3 && e.Arg(3) == 4 && e.Arg(4) == 5);
        uint64_t ret = 0;
        assert(e.ReadU64(cpu.gpr[X64CpuState::RSP], ret) && ret == ret_rip);
        assert((cpu.gpr[X64CpuState::RSP] & 0xF) == 8); // aligned call site
        cpu.gpr[X64CpuState::RAX] = e.Arg(0) * 10000 + e.Arg(1) * 1000 + e.Arg(2) * 100 + e.Arg(3) * 10 + e.Arg(4);
        return true;
    });
    X64RunResult r = ex.Run(kCode, 100);
    assert(called);
    assert(r.reason == X64StopReason::Returned);
    assert(r.final_cpu.gpr[X64CpuState::RAX] == 12345);
    assert(ex.ImportLog().size() == 1 && ex.ImportLog()[0].caller_rip == call_rip);

    // Same call with no shim: clean stop with DLL, function and caller.
    X64HybridExecutor ex2;
    Setup(ex2, c);
    const uint64_t t2 = ex2.AddImportTrampoline("USER32.dll", "MessageBoxA");
    assert(ex2.WriteU64(kData, t2));
    r = ex2.Run(kCode, 100);
    assert(r.reason == X64StopReason::UnsupportedImport);
    assert(r.import_dll == "user32.dll" && r.import_function == "MessageBoxA");
    assert(r.import_caller_rip == call_rip && r.import_return_address == ret_rip);
    std::cout << "[x64_hybrid] Windows x64 import ABI (4 regs + stack arg + shadow) OK" << std::endl;
}


// CallGuest from a shim: Windows x64 ABI (aligned call site, shadow space, stack args), nested
// guest calls, RSP restored, and the callee's stop propagated through Run.
void TestCallGuest() {
    X64HybridExecutor ex;
    Code c;
    // main: call [rip -> kData] (import "host!Outer"), ret
    c.Emit({0x48, 0x83, 0xEC, 0x28});                 // sub rsp, 0x28
    c.Emit({0xFF, 0x15}); c.RipDisp(kData);           // call [Outer]
    c.Emit({0x48, 0x83, 0xC4, 0x28});                 // add rsp, 0x28
    c.Emit({0xC3});
    const uint64_t callee = c.Here();
    // callee(a, b, c, d, e, f) = a + 2b + 3c + 4d + 5e + 6f; also records rsp & 0xF at entry in r11
    c.Emit({0x49, 0x89, 0xE3});                       // mov r11, rsp
    c.Emit({0x48, 0x8D, 0x04, 0x51});                 // lea rax, [rcx + rdx*2]
    c.Emit({0x4B, 0x8D, 0x0C, 0x40});                 // lea rcx, [r8 + r8*2]
    c.Emit({0x48, 0x01, 0xC8});                       // add rax, rcx
    c.Emit({0x4A, 0x8D, 0x04, 0x88});                 // lea rax, [rax + r9*4]
    c.Emit({0x48, 0x8B, 0x4C, 0x24, 0x28});           // mov rcx, [rsp+0x28]  (arg 4)
    c.Emit({0x48, 0x8D, 0x0C, 0x89});                 // lea rcx, [rcx + rcx*4]
    c.Emit({0x48, 0x01, 0xC8});                       // add rax, rcx
    c.Emit({0x48, 0x6B, 0x4C, 0x24, 0x30, 0x06});     // imul rcx, [rsp+0x30], 6 (arg 5)
    c.Emit({0x48, 0x01, 0xC8});                       // add rax, rcx
    c.Emit({0xC3});
    const uint64_t faulty = c.Here();
    c.Emit({0x0F, 0x0B});                             // ud2
    Setup(ex, c);
    const uint64_t t = ex.AddImportTrampoline("host.dll", "Outer");
    assert(ex.WriteU64(kData, t));
    uint64_t got = 0, entry_rsp_low = 99;
    ex.RegisterImport("host.dll!Outer", [&](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t rsp_before = cpu.gpr[X64CpuState::RSP];
        got = e.CallGuest(callee, {1, 2, 3, 4, 5, 6});
        if (e.GuestCallFailed()) return false;
        entry_rsp_low = cpu.gpr[X64CpuState::R11] & 0xF;
        assert(cpu.gpr[X64CpuState::RSP] == rsp_before);
        cpu.gpr[X64CpuState::RAX] = got;
        return true;
    });
    X64RunResult r = ex.Run(kCode, 1000);
    assert(r.reason == X64StopReason::Returned);
    assert(got == 1 + 4 + 9 + 16 + 25 + 36 && r.final_cpu.gpr[X64CpuState::RAX] == got);
    assert(entry_rsp_low == 8); // RSP % 16 == 0 before the CALL -> 8 at entry

    // A callee that stops: Run reports the callee's stop, not ShimFailed.
    ex.RegisterImport("host.dll!Outer", [&](X64CpuState&, X64HybridExecutor& e) {
        e.CallGuest(faulty, {});
        return !e.GuestCallFailed();
    });
    ex.Cpu().gpr[X64CpuState::RSP] = 0x7F0FFF00;
    r = ex.Run(kCode, 1000);
    assert(r.reason == X64StopReason::Breakpoint && r.rip == faulty);
    std::cout << "[x64_hybrid] CallGuest (ABI, stack args, stop propagation) OK" << std::endl;
}

void TestHeapAndVirtualMemory() {
    X64HybridExecutor ex;
    assert(ex.Reset());
    const uint64_t a = ex.HeapAlloc(24, false), b = ex.HeapAlloc(100, true);
    assert(a >= X64HybridExecutor::kHeapBase && (a & 0xF) == 0 && (b & 0xF) == 0 && b >= a + 32);
    assert(ex.HeapSize(a) == 24 && ex.HeapSize(b) == 100);
    assert(ex.WriteU64(a, 0x1122334455667788ull));
    assert(ex.HeapFree(a) && !ex.HeapFree(a) && ex.HeapSize(a) == ~0ull);
    const uint64_t c2 = ex.HeapAlloc(20, true); // same 32-byte class: reuses a, zeroed
    uint64_t v = 1;
    assert(c2 == a && ex.ReadU64(c2, v) && v == 0);
    const uint64_t g = ex.HeapReAlloc(c2, 300, true);
    assert(g != c2 && ex.HeapSize(g) == 300 && ex.HeapLiveBlocks() == 2);

    const uint64_t res = ex.VirtualAlloc(0, 0x30000, X64HybridExecutor::kMemReserve, 0x04);
    assert(res >= X64HybridExecutor::kVirtualBase && (res & 0xFFFF) == 0);
    X64HybridExecutor::MemoryInfo mi;
    assert(ex.VirtualQuery(res + 0x1234, mi) && mi.state == X64HybridExecutor::kMemReserve && mi.base == res + 0x1000);
    assert(mi.allocation_base == res && mi.region_size == 0x2F000 && mi.protect == 0);
    assert(ex.VirtualAlloc(res + 0x10000, 0x2000, X64HybridExecutor::kMemCommit, 0x04) == res + 0x10000);
    assert(ex.VirtualQuery(res + 0x10000, mi) && mi.state == X64HybridExecutor::kMemCommit && mi.region_size == 0x2000);
    uint32_t old = 0;
    assert(ex.VirtualProtect(res + 0x10000, 0x1000, 0x02, &old) && old == 0x04);
    assert(!ex.VirtualProtect(res, 0x1000, 0x02, &old)); // reserved only
    assert(ex.VirtualQuery(res + 0x10000, mi) && mi.protect == 0x02 && mi.region_size == 0x1000);
    assert(!ex.VirtualFree(res + 0x1000, 0, X64HybridExecutor::kMemRelease));
    assert(ex.VirtualFree(res, 0, X64HybridExecutor::kMemRelease));
    assert(ex.VirtualQuery(res, mi) && mi.state == X64HybridExecutor::kMemFree);
    const uint64_t both = ex.VirtualAlloc(0, 5000, X64HybridExecutor::kMemCommit, 0x40); // commit implies reserve
    assert(both == res && ex.VirtualQuery(both, mi) && mi.region_size == 0x2000 && mi.protect == 0x40);
    std::cout << "[x64_hybrid] guest heap + VirtualAlloc/Protect/Query/Free OK" << std::endl;
}

// Direct NT system calls: ntdll's Nt*/Zw* exports point at real Windows x64 stubs whose
// `mov eax, imm32` is the service number, and SYSCALL runs the registered handler with the NT
// ABI (R10, RDX, R8, R9, then [rsp + 0x28]). Resolution as AoMRT_s.exe's anti-tamper does it:
// walk ntdll's export directory, rank the Nt* exports by address (0x14389a11e..0x14389a3d4).
void TestDirectSyscalls() {
    using E = X64HybridExecutor;
    // Export lookup through the guest-visible directory, not through the executor's tables.
    auto find_export = [](E& ex, uint64_t base, const std::string& name) -> uint64_t {
        uint32_t pe = 0, dir = 0, n = 0, funcs = 0, names = 0, ords = 0;
        assert(ex.ReadU32(base + 0x3C, pe) && ex.ReadU32(base + pe + 0x88, dir));
        ex.ReadU32(base + dir + 24, n);
        ex.ReadU32(base + dir + 28, funcs);
        ex.ReadU32(base + dir + 32, names);
        ex.ReadU32(base + dir + 36, ords);
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t nr = 0, fr = 0;
            uint16_t o = 0;
            ex.ReadU32(base + names + 4 * i, nr);
            if (ex.ReadCString(base + nr) != name) continue;
            ex.ReadMem(base + ords + 2 * i, &o, 2);
            ex.ReadU32(base + funcs + 4 * o, fr);
            return base + fr;
        }
        return 0;
    };

    // 1. Layout: Nt/Zw share a stub, stubs are 0x20 apart in number order, bytes as on Windows.
    {
        E ex;
        assert(ex.Reset());
        const uint64_t nt = ex.AddLoaderModule("ntdll.dll");
        assert(nt != 0);
        const uint64_t close_nt = find_export(ex, nt, "NtClose"), close_zw = find_export(ex, nt, "ZwClose");
        assert(close_nt != 0 && close_nt == close_zw && close_nt == ex.SyscallStub("ZwClose"));
        const int n = E::SyscallNumber("NtClose");
        assert(n >= 0 && E::SyscallNumber("ZwClose") == n && E::SyscallNumber("NtGetTickCount") == -1);
        uint8_t stub[24] = {};
        assert(ex.ReadMem(close_nt, stub, sizeof(stub)));
        const uint8_t head[] = {0x4C, 0x8B, 0xD1, 0xB8};
        assert(std::memcmp(stub, head, 4) == 0);
        uint32_t imm = 0;
        std::memcpy(&imm, stub + 4, 4);
        assert(static_cast<int>(imm) == n);
        assert(stub[18] == 0x0F && stub[19] == 0x05 && stub[20] == 0xC3); // syscall; ret
        // Ranking every Nt* export by address gives the same numbers (SysWhispers2 resolution).
        std::vector<std::pair<uint64_t, std::string>> by_addr;
        for (const std::string& name : E::NtSyscallNames()) by_addr.emplace_back(find_export(ex, nt, name), name);
        std::sort(by_addr.begin(), by_addr.end());
        for (size_t i = 0; i < by_addr.size(); ++i) assert(E::SyscallNumber(by_addr[i].second) == static_cast<int>(i));
        // KiUserExceptionDispatcher: cld; mov rax, [rip + Wow64PrepareForException].
        const uint64_t ki = find_export(ex, nt, "KiUserExceptionDispatcher");
        uint8_t kb[8] = {};
        assert(ki != 0 && ex.ReadMem(ki, kb, sizeof(kb)) && kb[0] == 0xFC && kb[1] == 0x48 && kb[2] == 0x8B && kb[3] == 0x05);
        int32_t disp = 0;
        std::memcpy(&disp, kb + 4, 4);
        assert(ki + 8 + static_cast<int64_t>(disp) == ex.Wow64PrepareForExceptionSlot());
    }

    // 2. Calls through the stub (with stack arguments) and a Hell's Gate inline SYSCALL.
    {
        E ex;
        const uint64_t base_var = kData, size_var = kData + 8, st1 = kData + 0x10, st2 = kData + 0x14, rcx_after = kData + 0x18;
        Code c;
        c.Emit({0x48, 0x83, 0xEC, 0x38});                        // sub rsp, 0x38
        c.Emit({0x48, 0xC7, 0xC1, 0xFF, 0xFF, 0xFF, 0xFF});      // mov rcx, -1 (current process)
        c.Emit({0x48, 0x8D, 0x15}); c.RipDisp(base_var);         // lea rdx, [base_var]
        c.Emit({0x45, 0x31, 0xC0});                              // xor r8d, r8d (ZeroBits)
        c.Emit({0x4C, 0x8D, 0x0D}); c.RipDisp(size_var);         // lea r9, [size_var]
        c.Emit({0x48, 0xC7, 0x44, 0x24, 0x20}); c.Imm32(0x3000); // [rsp+0x20] = MEM_COMMIT | MEM_RESERVE
        c.Emit({0x48, 0xC7, 0x44, 0x24, 0x28}); c.Imm32(0x04);   // [rsp+0x28] = PAGE_READWRITE
        const size_t alloc_stub_at = c.b.size() + 2;
        c.Emit({0x48, 0xB8}); c.Imm64(0);                        // mov rax, <ZwAllocateVirtualMemory>
        c.Emit({0xFF, 0xD0});                                    // call rax
        c.Emit({0x89, 0x05}); c.RipDisp(st1);                    // mov [st1], eax
        c.Emit({0x48, 0xC7, 0xC1, 0xFF, 0xFF, 0xFF, 0xFF});      // mov rcx, -1
        c.Emit({0x48, 0x8D, 0x15}); c.RipDisp(base_var);         // lea rdx, [base_var]
        c.Emit({0x4C, 0x8D, 0x05}); c.RipDisp(size_var);         // lea r8, [size_var]
        c.Emit({0x41, 0xB9}); c.Imm32(0x8000);                   // mov r9d, MEM_RELEASE
        const size_t free_stub_at = c.b.size() + 2;
        c.Emit({0x48, 0xB8}); c.Imm64(0);                        // mov rax, <ZwFreeVirtualMemory>
        c.Emit({0x8B, 0x40, 0x04});                              // mov eax, [rax + 4] (number from the stub)
        c.Emit({0x4C, 0x8B, 0xD1});                              // mov r10, rcx
        c.Emit({0x0F, 0x05});                                    // syscall
        const uint64_t after_syscall = c.Here();
        c.Emit({0x89, 0x05}); c.RipDisp(st2);                    // mov [st2], eax
        c.Emit({0x48, 0x89, 0x0D}); c.RipDisp(rcx_after);        // mov [rcx_after], rcx
        c.Emit({0x48, 0x83, 0xC4, 0x38});                        // add rsp, 0x38
        c.Emit({0xC3});
        Setup(ex, c);
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        const uint64_t nt = ex.AddLoaderModule("ntdll.dll");
        const uint64_t alloc = find_export(ex, nt, "ZwAllocateVirtualMemory"), fr = find_export(ex, nt, "ZwFreeVirtualMemory");
        assert(alloc != 0 && fr != 0);
        assert(ex.WriteMem(kCode + alloc_stub_at, &alloc, 8) && ex.WriteMem(kCode + free_stub_at, &fr, 8));
        assert(ex.WriteU64(base_var, 0) && ex.WriteU64(size_var, 0x1234));
        X64RunResult r = ex.Run(kCode, 1000);
        assert(r.reason == X64StopReason::Returned);
        uint32_t s1 = 1, s2 = 1;
        uint64_t b = 0, sz = 0, rc = 0;
        assert(ex.ReadU32(st1, s1) && ex.ReadU32(st2, s2) && s1 == 0 && s2 == 0); // STATUS_SUCCESS
        assert(ex.ReadU64(base_var, b) && b >= E::kVirtualBase && (b & 0xFFFF) == 0);
        assert(ex.ReadU64(size_var, sz) && sz == 0x2000); // released region size, as the kernel writes back
        assert(ex.ReadU64(rcx_after, rc) && rc == after_syscall); // SYSCALL leaves RCX = next RIP
        E::MemoryInfo mi;
        assert(ex.VirtualQuery(b, mi) && mi.state == E::kMemFree);
        int calls = 0;
        for (const auto& call : ex.ImportLog()) calls += call.dll == "syscall" ? 1 : 0;
        assert(calls == 2);

        // The same service through an import (IAT / GetProcAddress): Windows x64 call ABI.
        Code d;
        d.Emit({0x48, 0x83, 0xEC, 0x28});                        // sub rsp, 0x28
        d.Emit({0x48, 0xC7, 0xC1, 0xFF, 0xFF, 0xFF, 0xFF});      // mov rcx, -1
        d.Emit({0x31, 0xD2, 0x45, 0x31, 0xC0});                  // xor edx, edx; xor r8d, r8d
        d.Emit({0x48, 0xB8}); d.Imm64(ex.AddImportTrampoline("ntdll.dll", "NtFlushInstructionCache"));
        d.Emit({0xFF, 0xD0});                                    // call rax
        d.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});                  // add rsp, 0x28; ret
        assert(ex.WriteMem(kCode, d.b.data(), d.b.size()));
        ex.Cpu().gpr[X64CpuState::RAX] = 0xDEAD;
        r = ex.Run(kCode, 100);
        assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0);
    }

    // 3. A service with no handler, and a number outside the table, stop the run by name.
    {
        E ex;
        Code c;
        c.Emit({0xB8}); c.Imm32(static_cast<uint32_t>(E::SyscallNumber("NtClose"))); // mov eax, n
        c.Emit({0x0F, 0x05, 0xC3});                                                  // syscall; ret
        Setup(ex, c);
        X64RunResult r = ex.Run(kCode, 100);
        assert(r.reason == X64StopReason::Syscall && r.rip == kCode + 5);
        assert(r.error.find("NtClose") != std::string::npos && r.error.find("not implemented") != std::string::npos);
        Code d;
        d.Emit({0xB8}); d.Imm32(0x7FF);
        d.Emit({0x0F, 0x05, 0xC3});
        Setup(ex, d);
        r = ex.Run(kCode, 100);
        assert(r.reason == X64StopReason::Syscall && r.error.find("unknown syscall number 0x7ff") != std::string::npos);
    }

    // 4. A reservation at a free address outside the arena (code that probes next to its image).
    {
        E ex;
        assert(ex.Reset());
        const uint64_t a = ex.VirtualAlloc(0x147147000ull, 0x1001000, E::kMemReserve | E::kMemCommit, 0x40);
        assert(a == 0x147140000ull && ex.WriteU64(a + 0x1000000, 7));
        assert(ex.VirtualAlloc(0x147150000ull, 0x1000, E::kMemReserve, 0x04) == 0); // overlaps
        assert(ex.VirtualAlloc(E::kHeapBase + 0x10000, 0x1000, E::kMemReserve, 0x04) == 0); // heap window
        E::MemoryInfo mi;
        assert(ex.VirtualQuery(a + 0x5000, mi) && mi.allocation_base == a && mi.protect == 0x40 && mi.type == E::kMemPrivate);
        assert(ex.VirtualFree(a, 0, E::kMemRelease) && !ex.Memory().IsMapped(a, 1));
    }
    std::cout << "[x64_hybrid] direct NT syscalls (Nt/Zw stubs, ranking, SYSCALL ABI, unknown numbers) OK" << std::endl;
}

// VEX (AVX) and legacy SSE through the same engine: VLMAX zeroing, 3-operand forms, x86 NaN and
// integer-indefinite results.
void TestSimd() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC5, 0xFE, 0x6F, 0x05}); c.RipDisp(kData);          // vmovdqu ymm0, [kData]
    c.Emit({0xC5, 0xFC, 0x58, 0x0D}); c.RipDisp(kData + 0x20);   // vaddps ymm1, ymm0, [kData+0x20]
    c.Emit({0xC5, 0xF9, 0xEF, 0xD1});                            // vpxor xmm2, xmm0, xmm1 (zeroes ymm2 high)
    c.Emit({0x0F, 0x57, 0xDB});                                  // xorps xmm3, xmm3
    c.Emit({0xF3, 0x0F, 0x5E, 0xDB});                            // divss xmm3, xmm3 -> 0/0 = indefinite
    c.Emit({0xF3, 0x0F, 0x2C, 0xC3});                            // cvttss2si eax, xmm3 -> 0x80000000
    c.Emit({0xC5, 0xFE, 0x7F, 0x0D}); c.RipDisp(kData + 0x40);   // vmovdqu [kData+0x40], ymm1
    c.Emit({0xC5, 0xF8, 0x77});                                  // vzeroupper
    c.Emit({0xC3});
    Setup(ex, c);
    for (int i = 0; i < 8; ++i) {
        const float x = static_cast<float>(i), y = 0.5f;
        assert(ex.WriteMem(kData + 4 * i, &x, 4) && ex.WriteMem(kData + 0x20 + 4 * i, &y, 4));
    }
    std::memset(ex.Cpu().ymm[2] + 16, 0xAB, 16);
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    const auto& cpu = r.final_cpu;
    float f = 0;
    assert(ex.ReadMem(kData + 0x40 + 4 * 7, &f, 4) && f == 7.5f); // 256-bit add, lane 7
    std::memcpy(&f, cpu.ymm[1] + 4 * 3, 4);
    assert(f == 3.5f);
    for (int i = 16; i < 32; ++i) assert(cpu.ymm[1][i] == 0 && cpu.ymm[2][i] == 0); // vzeroupper / VLMAX
    uint32_t bits = 0;
    std::memcpy(&bits, cpu.ymm[3], 4);
    assert(bits == 0xFFC00000u);                      // x86 default NaN, not ARM's 0x7FC00000
    assert((cpu.gpr[X64CpuState::RAX] & 0xFFFFFFFF) == 0x80000000u);
    std::cout << "[x64_hybrid] SSE/AVX engine (VEX.256, VLMAX, NaN, indefinite) OK" << std::endl;
}

// Real PE32+: AoMRT_s.exe from the user's Steam library (read-only). Entry 0x1436f9e70 calls
// __security_init_cookie (0x1436fab38), which reads GetSystemTimeAsFileTime, GetCurrentThreadId,
// GetCurrentProcessId and QueryPerformanceCounter, then jumps to __scrt_common_main_seh.
//
// Measured startup (static TLS + 2 TLS callbacks, then the entry point, deterministic):
//  - _initterm_e table 0x143cd7b28..0x143cd7b40: 2/2 initializers return 0.
//  - _initterm table 0x143cc9cd0..0x143cd7b00: 7109 initializers; 14 complete. They read
//    game\config\game.cfg, data.bar, render.bar, create 2 worker threads (start 0x1425d19f0,
//    recorded, not scheduled) and run AVX (VEX) code from the first one on (0x1400f9350).
//  - Initializer #15 (0x143709580) allocates through 0x143898824, which resolves RtlCreateHeap /
//    RtlAllocateHeap / RtlFreeHeap / RtlReAllocateHeap / RtlSizeHeap / RtlDestroyHeap by FNV-1a
//    name hash walking PEB->Ldr export tables (0x1438988b1).
//  - Then the anti-tamper builds its syscall table (0x143899f1c): PEB (0x1438b7950, gs:[0x60]) ->
//    Ldr -> 2nd InLoadOrder entry = ntdll; every export named Nt* goes into a map keyed by address;
//    walking it in address order gives each name's number (NtGetTickCount, not a stub, is skipped),
//    stored as hash(name) -> number. 53 SYSCALL wrappers (0x1438b797e, 0x1438c5cxx..0x1438c85xx)
//    pass hash("Nt...") to the lookup at 0x14389ddc4 and SYSCALL; after the first ones they jump to
//    a `syscall; ret` gadget planted in a random RWX page. The same walk keeps
//    KiUserExceptionDispatcher and 5 more entry points by hash; 0x14376a0c6 reads the
//    `mov rax, [rip + x]` of KiUserExceptionDispatcher and writes its handler 0x143896b99 into
//    Wow64PrepareForException (exception hook; a mismatch jumps into still-encrypted code).
//  - Syscalls seen: NtAllocateVirtualMemory (a 16 MiB RWX block probed right after the image,
//    0x147147000 step 0x1001000), NtProtectVirtualMemory, NtFlushInstructionCache, a Toolhelp
//    process snapshot looking for lsass.exe (NtQuerySystemInformation(5) + NtCreateSection +
//    NtMapViewOfSection/NtUnmapViewOfSection + NtClose), NtQueryInformationProcess(0) +
//    NtReadVirtualMemory over PEB->Ldr, NtQueryVirtualMemory(MemoryMappedFilenameInformation) on
//    the image, which it formats as \\.\GLOBALROOT + NT path with swprintf_s(L"%.*ls") at 0x1410c4590.
//  - Stop: __stdio_common_vswprintf_s has no shim (no printf-family formatter yet).
//  - WinMain (0x1401221b0) is not reached.
void TestAomRetoldPrologue() {
    const char* path = "/Volumes/Teban SD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe";
    if (!std::filesystem::exists(path)) {
        std::cout << "[x64_hybrid] AoMRT_s.exe not found, real test skipped" << std::endl;
        return;
    }
    macky::Pe64Image pe;
    assert(pe.LoadFromFile(path));
    assert(pe.EntryPointVa() == 0x1436f9e70ull);

    X64HybridExecutor ex;
    assert(ex.LoadPe(pe));
    constexpr uint64_t kCookieVa = 0x1450dacc0ull;    // __security_cookie
    constexpr uint64_t kCookieNotVa = 0x1450dad00ull; // __security_cookie_complement
    constexpr uint64_t kDefaultCookie = 0x2b992ddfa232ull;
    uint64_t cookie = 0;
    assert(ex.ReadU64(kCookieVa, cookie) && cookie == kDefaultCookie);

    macky::X64CrtShimStats stats;
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Age of Mythology Retold\\AoMRT_s.exe";
    cfg.stats = &stats;
    cfg.path_map.emplace_back("C:\\Program Files (x86)\\Steam\\steamapps\\common\\Age of Mythology Retold",
                              std::filesystem::path(path).parent_path().string());
    cfg.trace_files = std::getenv("MACKY_X64_TRACE_FILES") != nullptr;
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    // Fixed values for __security_init_cookie (deterministic cookie for the asserts below).
    ex.RegisterImport("GetSystemTimeAsFileTime", [](X64CpuState&, X64HybridExecutor& e) {
        return e.WriteU64(e.Arg(0), 0x01DB4A2B3C4D5E6Full);
    });
    ex.RegisterImport("QueryPerformanceCounter", [](X64CpuState& cpu, X64HybridExecutor& e) {
        cpu.gpr[X64CpuState::RAX] = 1;
        return e.WriteU64(e.Arg(0), 0x000000123456789Aull);
    });

    std::printf("[x64_hybrid]   static TLS block 0x%llx, %zu TLS callbacks\n",
                static_cast<unsigned long long>(ex.TlsBlock()), ex.TlsCallbacks().size());
    if (!ex.TlsCallbacks().empty()) {
        X64RunResult t = ex.RunTlsCallbacks(1, 1000000);
        std::printf("[x64_hybrid]   TLS callbacks: stop=%s steps=%llu %s\n", macky::X64StopReasonName(t.reason),
                    static_cast<unsigned long long>(t.steps), t.error.c_str());
        assert(t.reason == X64StopReason::Returned);
    }
    X64RunResult r = ex.RunFromEntry(50000000);
    std::printf("[x64_hybrid] AoMRT_s.exe: stop=%s steps=%llu rip=0x%llx (%s) %s\n", macky::X64StopReasonName(r.reason),
                static_cast<unsigned long long>(r.steps), static_cast<unsigned long long>(r.rip),
                ex.Memory().SegmentName(r.rip).c_str(), r.error.c_str());
    std::printf("[x64_hybrid]   _initterm_e: %llu/%llu initializers, _initterm: %llu/%llu, last initializer 0x%llx, "
                "heap blocks %llu, imports dispatched %zu\n",
                static_cast<unsigned long long>(stats.initterm_e_done), static_cast<unsigned long long>(stats.initterm_e_total),
                static_cast<unsigned long long>(stats.initterm_done), static_cast<unsigned long long>(stats.initterm_total),
                static_cast<unsigned long long>(stats.current_initializer),
                static_cast<unsigned long long>(ex.HeapLiveBlocks()), ex.ImportLog().size());
    for (const auto& t : stats.threads) {
        std::printf("[x64_hybrid]   thread created (not scheduled): start 0x%llx param 0x%llx id 0x%x\n",
                    static_cast<unsigned long long>(t.start), static_cast<unsigned long long>(t.param), t.id);
    }
    // Distinct imports, in first-call order.
    std::vector<std::string> seen;
    for (const auto& call : ex.ImportLog()) {
        std::string key = call.dll + "!" + call.function;
        if (std::find(seen.begin(), seen.end(), key) == seen.end()) seen.push_back(key);
    }
    std::printf("[x64_hybrid]   %zu distinct imports:", seen.size());
    for (const auto& k : seen) std::printf(" %s", k.c_str());
    std::printf("\n");
    if (r.reason == X64StopReason::UnsupportedImport) {
        std::printf("[x64_hybrid]   first import without shim: %s!%s, called from 0x%llx (returns to 0x%llx)\n",
                    r.import_dll.c_str(), r.import_function.c_str(),
                    static_cast<unsigned long long>(r.import_caller_rip),
                    static_cast<unsigned long long>(r.import_return_address));
    }

    // __security_init_cookie ran to completion: new cookie and its complement.
    assert(ex.ReadU64(kCookieVa, cookie));
    uint64_t complement = 0;
    assert(ex.ReadU64(kCookieNotVa, complement));
    assert(cookie != kDefaultCookie && cookie != 0);
    assert((cookie >> 48) == 0);
    assert(complement == ~cookie);
    assert(ex.ImportLog().size() >= 4);
    assert(ex.ImportLog()[0].function == "GetSystemTimeAsFileTime");
    assert(ex.ImportLog()[1].function == "GetCurrentThreadId");
    assert(ex.ImportLog()[2].function == "GetCurrentProcessId");
    assert(ex.ImportLog()[3].function == "QueryPerformanceCounter");

    // Startup progress (see the comment above the test).
    assert(ex.TlsCallbacks().size() == 2);
    assert(stats.initterm_e_total == 2 && stats.initterm_e_done == 2);
    assert(stats.initterm_total == 7109 && stats.initterm_done >= 14);
    assert(stats.threads.size() >= 2 && stats.threads[0].start == 0x1425d19f0ull);
    auto called = [&](const char* fn) {
        return std::any_of(ex.ImportLog().begin(), ex.ImportLog().end(), [&](const macky::X64ImportCall& c) { return c.function == fn; });
    };
    assert(called("_initterm_e") && called("_initterm") && called("GetFileAttributesW"));
    assert(called("RtlCreateHeap") && called("RtlAllocateHeap")); // resolved through PEB->Ldr
    for (const char* nt : {"NtAllocateVirtualMemory", "NtProtectVirtualMemory", "NtFlushInstructionCache",
                           "NtQuerySystemInformation", "NtCreateSection", "NtMapViewOfSection", "NtUnmapViewOfSection",
                           "NtClose", "NtQueryInformationProcess", "NtReadVirtualMemory", "NtQueryVirtualMemory"}) {
        assert(called(nt)); // direct SYSCALLs from the anti-tamper (logged as "syscall!Nt...")
    }
    uint64_t hook = 0;
    assert(ex.ReadU64(ex.Wow64PrepareForExceptionSlot(), hook) && hook == 0x143896b99ull);
    X64HybridExecutor::MemoryInfo near_image;
    assert(ex.VirtualQuery(0x147140000ull, near_image) && near_image.state == X64HybridExecutor::kMemCommit &&
           near_image.protect == 0x40);
    if (stats.initterm_done == 14) {
        assert(stats.current_initializer == 0x143709580ull);
        assert(r.reason == X64StopReason::UnsupportedImport && r.import_function == "__stdio_common_vswprintf_s");
        assert(r.import_caller_rip == 0x1410c45cfull);
    }
}

} // namespace

int main() {
    TestArithmeticAndFlags();
    TestRipRelative();
    TestCallRet();
    TestImportAbi();
    TestCallGuest();
    TestHeapAndVirtualMemory();
    TestSimd();
    TestDirectSyscalls();
    TestAomRetoldPrologue();
    std::cout << "[x64_hybrid] all tests passed" << std::endl;
    return 0;
}
