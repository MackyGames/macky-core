#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cassert>
#include <cstdio>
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

// Real PE32+: AoMRT_s.exe from the user's Steam library (read-only). Entry 0x1436f9e70 calls
// __security_init_cookie (0x1436fab38), which reads GetSystemTimeAsFileTime, GetCurrentThreadId,
// GetCurrentProcessId and QueryPerformanceCounter, then jumps to __scrt_common_main_seh.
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

    // Test-only shims with fixed values (deterministic; the real shims belong to the game port).
    ex.RegisterImport("GetSystemTimeAsFileTime", [](X64CpuState&, X64HybridExecutor& e) {
        return e.WriteU64(e.Arg(0), 0x01DB4A2B3C4D5E6Full);
    });
    ex.RegisterImport("GetCurrentThreadId", [](X64CpuState& cpu, X64HybridExecutor&) {
        cpu.gpr[X64CpuState::RAX] = X64HybridExecutor::kGuestThreadId;
        return true;
    });
    ex.RegisterImport("GetCurrentProcessId", [](X64CpuState& cpu, X64HybridExecutor&) {
        cpu.gpr[X64CpuState::RAX] = X64HybridExecutor::kGuestProcessId;
        return true;
    });
    ex.RegisterImport("QueryPerformanceCounter", [](X64CpuState& cpu, X64HybridExecutor& e) {
        cpu.gpr[X64CpuState::RAX] = 1;
        return e.WriteU64(e.Arg(0), 0x000000123456789Aull);
    });

    X64RunResult r = ex.RunFromEntry(10000000);
    std::printf("[x64_hybrid] AoMRT_s.exe: stop=%s steps=%llu rip=0x%llx %s\n", macky::X64StopReasonName(r.reason),
                static_cast<unsigned long long>(r.steps), static_cast<unsigned long long>(r.rip), r.error.c_str());
    for (const auto& call : ex.ImportLog()) {
        std::printf("[x64_hybrid]   import %s!%s from 0x%llx (step %llu)\n", call.dll.c_str(), call.function.c_str(),
                    static_cast<unsigned long long>(call.caller_rip), static_cast<unsigned long long>(call.step));
    }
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
    // The run must end at an import boundary, never inside the decoder.
    assert(r.reason == X64StopReason::UnsupportedImport);
}

} // namespace

int main() {
    TestArithmeticAndFlags();
    TestRipRelative();
    TestCallRet();
    TestImportAbi();
    TestAomRetoldPrologue();
    std::cout << "[x64_hybrid] all tests passed" << std::endl;
    return 0;
}
