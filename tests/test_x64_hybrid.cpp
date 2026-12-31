#include "macky/image_snapshot.hpp"
#include "macky/win32_system.hpp"
#include "macky/window_layer.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/close_flow.hpp"
#include "macky/shared_cache.hpp"
#include "macky/x64_recomp/x64_d3d12_bridge.hpp"
#include "macky/x64_recomp/x64_exceptions.hpp"
#include "macky/x64_recomp/x64_files.hpp"
#include "macky/x64_recomp/x64_paths.hpp"
#include "macky/x64_recomp/x64_guest_math.hpp"
#include "macky/x64_recomp/x64_code_capture.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_printf.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_locale.hpp"
#include "macky/x64_recomp/x64_shims_iphlpapi.hpp"
#include "macky/x64_recomp/x64_shims_sysinfo.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"
#include "macky/x64_recomp/x64_time.hpp"
#include "macky/game_guest.hpp"
#include "macky/game_input.hpp"
#include "macky/guion.hpp"
#include "macky/boot_screen.hpp"
#include "macky/loading_overlay.hpp"
#include "macky/locale.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/dxgi/dxgi_device.hpp"
#include "macky/x64_game_host.hpp"

#include <pthread/qos.h>
#include <CoreGraphics/CoreGraphics.h>
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <pthread.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <set>
#include <tuple>
#include <vector>
#include <ctime>

#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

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

// X64GuestMemory lookup with many segments (binary search on a miss of the last-hit cache), reads that straddle two
// adjacent segments or run into a gap, and an instruction fetch at the very end of a segment (fewer than 15 bytes).
void TestGuestMemoryLookup() {
    macky::X64GuestMemory m;
    // 2000 segments of 0x1000 with 0x1000 gaps, mapped out of order; then two adjacent ones.
    for (int i = 1999; i >= 0; --i) assert(m.Map(0x10000000ull + 0x2000ull * i, 0x1000, "seg"));
    assert(m.Map(0x20000000ull, 0x1000, "a") && m.Map(0x20001000ull, 0x1000, "b"));
    for (int i = 0; i < 2000; i += 37) {
        const uint64_t va = 0x10000000ull + 0x2000ull * i;
        const uint32_t v = 0xA5000000u | static_cast<uint32_t>(i);
        assert(m.Write(va + 0xFFC, &v, 4));
        uint32_t back = 0;
        assert(m.Read(va + 0xFFC, &back, 4) && back == v);
        assert(!m.Read(va + 0xFFE, &back, 4));      // runs into the gap
        assert(!m.Read(va + 0x1000, &back, 1));     // inside the gap
        assert(m.SegmentName(va + 0x800) == "seg");
    }
    assert(!m.Read(0x0FFFFFFFull, nullptr, 1) && !m.IsMapped(0x30000000ull, 1));
    const uint64_t q = 0x1122334455667788ull;
    assert(m.Write(0x20000FFCull, &q, 8));           // straddles a and b
    uint64_t back = 0;
    assert(m.Read(0x20000FFCull, &back, 8) && back == q);

    // ret (C3) as the last byte of a segment: the fetch gets 1 byte and the instruction still runs.
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    const uint64_t end_page = 0x7A000000ull;
    assert(ex.Memory().Map(end_page, 0x1000, "tail"));
    const uint8_t code[] = {0x48, 0xC7, 0xC0, 0x2A, 0x00, 0x00, 0x00, 0xC3}; // mov rax, 42; ret
    assert(ex.WriteMem(end_page + 0x1000 - sizeof(code), code, sizeof(code)));
    X64RunResult r = ex.Run(end_page + 0x1000 - sizeof(code), 100);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 42);
    std::cout << "[x64_hybrid] guest memory lookup and segment-end fetch OK" << std::endl;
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

// PEB.ProcessHeap / PEB.ProcessHeaps point at a valid Windows 10 x64 _HEAP header and agree with GetProcessHeap().
void TestProcessHeapHeader() {
    X64HybridExecutor ex;
    assert(ex.Reset());
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    auto u32 = [&](uint64_t va) { uint32_t v = 0xDEAD; assert(ex.ReadMem(va, &v, 4)); return v; };
    auto u64 = [&](uint64_t va) { uint64_t v = 0xDEAD; assert(ex.ReadU64(va, v)); return v; };
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> a) {
        return ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), a);
    };
    const uint64_t peb = X64HybridExecutor::kPebVa, heap = u64(peb + 0x30);
    assert(heap != 0 && k32("GetProcessHeap", {}) == heap);
    assert(u32(heap + 0x10) == 0xFFEEFFEE && u32(heap + 0x70) == 0x2 && u32(heap + 0x74) == 0 && u32(heap + 0x78) == 0 && u32(heap + 0x7C) == 0);
    assert(u32(peb + 0xE8) >= 1 && u32(peb + 0xEC) >= u32(peb + 0xE8) && u64(u64(peb + 0xF0)) == heap);
    const uint64_t p = k32("HeapAlloc", {heap, 8, 64});
    assert(p != 0 && ex.HeapSize(p) == 64 && k32("HeapFree", {heap, 0, p}) == 1);
    const uint64_t q = k32("RtlAllocateHeap", {u64(u64(peb + 0xF0)), 0, 32});
    assert(q != 0 && k32("RtlFreeHeap", {heap, 0, q}) == 1);
    // PEB.ProcessParameters: the static CRT's thread exit reads its Flags (fmod.dll 2.03 RVA 0x13cef6), and the strings say what
    // GetCommandLineW and GetModuleFileName do. It survives a Reset.
    for (int round = 0; round < 2; ++round) {
        const uint64_t pp = u64(peb + 0x20);
        assert(pp != 0 && u32(pp + 8) == 1);
        auto text = [&](uint64_t at) {
            std::u16string s((u32(at) & 0xFFFF) / 2, u'?');
            assert(ex.ReadMem(u64(at + 8), s.data(), s.size() * 2) && u32(at) >> 16 == s.size() * 2 + 2);
            return s;
        };
        assert(text(pp + 0x60) == u"C:\\Game\\game.exe" && text(pp + 0x70) == u"\"C:\\Game\\game.exe\"" && text(pp + 0x38) == u"C:\\Game");
        if (round == 0) assert(ex.Reset());
    }
    // HeapCreate / RtlCreateHeap return mapped headers with HEAP_GROWABLE and ForceFlags 0.
    for (const char* fn : {"HeapCreate", "RtlCreateHeap"}) {
        const uint64_t h = k32(fn, {0, 0, 0, 0, 0, 0});
        assert(h != 0 && h != heap && u32(h + 0x70) == 0x2 && u32(h + 0x74) == 0 && u32(h + 0x10) == 0xFFEEFFEE);
        const uint64_t b = k32("HeapAlloc", {h, 0, 16});
        assert(b != 0 && k32("HeapFree", {h, 0, b}) == 1);
    }
    std::cout << "[x64_hybrid] PEB.ProcessHeap / ProcessHeaps -> valid _HEAP header, GetProcessHeap agrees OK" << std::endl;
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
// walk ntdll's export directory, rank the Nt* exports by address (0x14389a11e..0x14389a3d4 on the build before 26901076).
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

// VEX two-operand compares: vcomiss / vucomisd / vptest take their first operand from ModRM.reg; VEX.vvvv is reserved
// (1111b, which decodes as register 0). xmm0 holds a decoy that gives different flags if vvvv were read as a source.
void TestVexTwoOperandCompares() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC5, 0xF8, 0x2F, 0xCA});                          // vcomiss xmm1, xmm2
    c.Emit({0x0F, 0x92, 0xC0, 0x0F, 0x94, 0xC1});              // setb al; sete cl
    c.Emit({0xC5, 0xF9, 0x2E, 0xE5});                          // vucomisd xmm4, xmm5
    c.Emit({0x0F, 0x92, 0xC2, 0x0F, 0x94, 0xC3});              // setb dl; sete bl
    c.Emit({0xC4, 0xE2, 0x79, 0x17, 0xF7});                    // vptest xmm6, xmm7
    c.Emit({0x41, 0x0F, 0x92, 0xC0, 0x41, 0x0F, 0x94, 0xC1});  // setb r8b; sete r9b
    c.Emit({0xC5, 0x78, 0x2F, 0x0D}); c.RipDisp(kData);        // vcomiss xmm9, [kData]
    c.Emit({0x41, 0x0F, 0x92, 0xC2});                          // setb r10b
    c.Emit({0xC3});
    Setup(ex, c);
    const float three = 3.0f;
    assert(ex.WriteMem(kData, &three, 4));
    auto& in = ex.Cpu();
    const float f5 = 5.0f, f1 = 1.0f, f2 = 2.0f;
    const double d3 = 3.0;
    std::memcpy(in.ymm[0], &f5, 4);  // decoy: 5.0f (as a double, a tiny positive denormal)
    std::memcpy(in.ymm[1], &f1, 4);
    std::memcpy(in.ymm[2], &f2, 4);
    std::memcpy(in.ymm[4], &d3, 8);
    std::memcpy(in.ymm[5], &d3, 8);
    std::memset(in.ymm[6], 0xFF, 16);
    in.ymm[7][0] = 1;
    std::memcpy(in.ymm[9], &f1, 4);
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    const auto& g = r.final_cpu.gpr;
    auto lo = [&](int i) { return g[i] & 0xFF; };
    assert(lo(X64CpuState::RAX) == 1 && lo(X64CpuState::RCX) == 0); // 1.0 < 2.0 (decoy: 5.0 > 2.0)
    assert(lo(X64CpuState::RDX) == 0 && lo(X64CpuState::RBX) == 1); // 3.0 == 3.0 (decoy: denormal < 3.0)
    assert(lo(X64CpuState::R8) == 1 && lo(X64CpuState::R9) == 0);   // xmm6 & xmm7 != 0, ~xmm6 & xmm7 == 0
    assert(lo(X64CpuState::R10) == 1);                                // 1.0 < [3.0] (decoy: 5.0 > 3.0)
    std::cout << "[x64_hybrid] VEX vcomis / vucomis / vptest read ModRM.reg, not vvvv OK" << std::endl;
}

// CPUID leaf 1: CLFLUSH line size (EBX bits 15:8, 8-byte units) is the host's real cache line (128 bytes on Apple
// Silicon), one logical processor per package and HTT (EDX bit 28) off: no SMT. The extended leaves stop at
// 0x80000001 (no 0x80000006 L2 descriptor to keep in step).
void TestCpuidTopology() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xB8, 0x01, 0x00, 0x00, 0x00}); // mov eax, 1
    c.Emit({0x31, 0xC9});                   // xor ecx, ecx
    c.Emit({0x0F, 0xA2});                   // cpuid
    c.Emit({0xC3});
    Setup(ex, c);
    X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    const uint32_t ebx = static_cast<uint32_t>(r.final_cpu.gpr[X64CpuState::RBX]);
    const uint32_t edx = static_cast<uint32_t>(r.final_cpu.gpr[X64CpuState::RDX]);
    assert(((ebx >> 8) & 0xFF) * 8 == macky::X64HostCacheLineSize());
    assert(((ebx >> 16) & 0xFF) == 1);
    assert((edx & (1u << 28)) == 0); // HTT
    int64_t host_line = 0;
    size_t len = sizeof(host_line);
    if (sysctlbyname("hw.cachelinesize", &host_line, &len, nullptr, 0) == 0) assert(macky::X64HostCacheLineSize() == host_line);
    Code e;
    e.Emit({0xB8, 0x00, 0x00, 0x00, 0x80}); // mov eax, 0x80000000
    e.Emit({0x0F, 0xA2});                   // cpuid
    e.Emit({0xC3});
    Setup(ex, e);
    r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x80000001u);
    std::cout << "[x64_hybrid] CPUID: CLFLUSH line " << macky::X64HostCacheLineSize() << " bytes (host), no HTT OK" << std::endl;
}

// FXSAVE / FXRSTOR: MXCSR (24), MXCSR_MASK (28, DAZ allowed) and XMM0..15 (160), what FMOD's mixer thread reads to turn
// denormals off; 0F AE /0 stopped the run before.
void TestFxsave() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x48, 0x81, 0xEC, 0x08, 0x02, 0x00, 0x00});       // sub rsp, 0x208
    c.Emit({0xB8, 0x78, 0x56, 0x34, 0x12});                   // mov eax, 0x12345678
    c.Emit({0x66, 0x44, 0x0F, 0x6E, 0xF8});                   // movd xmm15, eax
    c.Emit({0x0F, 0xAE, 0x04, 0x24});                         // fxsave [rsp]
    c.Emit({0x8B, 0x4C, 0x24, 0x18});                         // mov ecx, [rsp+24] (MXCSR)
    c.Emit({0x8B, 0x54, 0x24, 0x1C});                         // mov edx, [rsp+28] (mask)
    c.Emit({0x44, 0x8B, 0x84, 0x24, 0x90, 0x01, 0x00, 0x00}); // mov r8d, [rsp+0x190] (XMM15)
    c.Emit({0x66, 0x45, 0x0F, 0xEF, 0xFF});                   // pxor xmm15, xmm15
    c.Emit({0xC7, 0x44, 0x24, 0x18, 0xC0, 0x9F, 0x00, 0x00}); // mov dword [rsp+24], 0x9FC0
    c.Emit({0x0F, 0xAE, 0x0C, 0x24});                         // fxrstor [rsp]
    c.Emit({0x66, 0x45, 0x0F, 0x7E, 0xF9});                   // movd r9d, xmm15
    c.Emit({0x48, 0x81, 0xC4, 0x08, 0x02, 0x00, 0x00, 0xC3}); // add rsp, 0x208; ret
    Setup(ex, c);
    const X64RunResult r = ex.Run(kCode, 100);
    assert(r.reason == X64StopReason::Returned);
    const auto& g = r.final_cpu.gpr;
    assert(g[X64CpuState::RCX] == 0x1F80 && g[X64CpuState::RDX] == 0xFFFF && g[X64CpuState::R8] == 0x12345678);
    assert(g[X64CpuState::R9] == 0x12345678 && r.final_cpu.mxcsr == 0x9FC0);
    std::cout << "[x64_hybrid] FXSAVE / FXRSTOR OK" << std::endl;
}

// VMASKMOVPS (VEX.66.0F38 2C / 2E): only the elements whose mask is negative are read or written, the rest load as zero
// and are not touched in memory, even when they lie in an unmapped page (FMOD's mixer ends its blocks with them).
void TestMaskMov() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC5, 0xFC, 0x10, 0x01});             // vmovups ymm0, [rcx]        (mask)
    c.Emit({0xC4, 0xE2, 0x7D, 0x2C, 0x0A});       // vmaskmovps ymm1, ymm0, [rdx]
    c.Emit({0xC4, 0xC2, 0x7D, 0x2E, 0x08});       // vmaskmovps [r8], ymm0, ymm1
    c.Emit({0xC3});
    Setup(ex, c);
    assert(ex.MapRegion(0x500000, 0x1000, "maskmov"));
    const uint32_t mask[8] = {0x80000000u, 0, 0xFFFFFFFFu, 0x7FFFFFFFu, 0, 0, 0, 0};
    const float src[4] = {1.0f, 2.0f, 3.0f, 4.0f}, old[4] = {9.0f, 9.0f, 9.0f, 9.0f};
    ex.WriteMem(0x500000, mask, sizeof mask);
    ex.WriteMem(0x500FF0, src, sizeof src);       // the upper half of both operands is past the mapped page
    ex.WriteMem(0x500100, old, sizeof old);
    auto run = [&](uint64_t load, uint64_t store) {
        ex.Cpu().gpr[X64CpuState::RCX] = 0x500000;
        ex.Cpu().gpr[X64CpuState::RDX] = load;
        ex.Cpu().gpr[X64CpuState::R8] = store;
        return ex.Run(kCode, 100);
    };
    const X64RunResult r = run(0x500FF0, 0x500100);
    assert(r.reason == X64StopReason::Returned);
    float got[8], mem[4];
    std::memcpy(got, r.final_cpu.ymm[1], 32);
    ex.ReadMem(0x500100, mem, sizeof mem);
    assert(got[0] == 1.0f && got[1] == 0.0f && got[2] == 3.0f && got[3] == 0.0f && got[4] == 0.0f && got[7] == 0.0f);
    assert(mem[0] == 1.0f && mem[1] == 9.0f && mem[2] == 3.0f && mem[3] == 9.0f);
    std::cout << "[x64_hybrid] VMASKMOVPS OK" << std::endl;
}

// SSE4.1 variable blends without VEX (66 0F 38 10/14/15): the mask is implicit in XMM0 and only the top bit of each
// element (byte / dword / qword) counts. Register and memory sources, mixed masks, and the high YMM half untouched.
void TestSse41VariableBlend() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xF3, 0x0F, 0x6F, 0x05}); c.RipDisp(kData);          // movdqu xmm0, [mask]
    c.Emit({0xF3, 0x0F, 0x6F, 0x0D}); c.RipDisp(kData + 0x10);   // movdqu xmm1, [A]
    c.Emit({0xF3, 0x0F, 0x6F, 0x15}); c.RipDisp(kData + 0x20);   // movdqu xmm2, [B]
    c.Emit({0x0F, 0x28, 0xD9});                                  // movaps xmm3, xmm1
    c.Emit({0x0F, 0x28, 0xE1});                                  // movaps xmm4, xmm1
    c.Emit({0x0F, 0x28, 0xE9});                                  // movaps xmm5, xmm1
    c.Emit({0x0F, 0x28, 0xF1});                                  // movaps xmm6, xmm1
    c.Emit({0x0F, 0x28, 0xF9});                                  // movaps xmm7, xmm1
    c.Emit({0x66, 0x0F, 0x38, 0x10, 0xCA});                      // pblendvb xmm1, xmm2, xmm0
    c.Emit({0x66, 0x0F, 0x38, 0x10, 0x1D}); c.RipDisp(kData + 0x20); // pblendvb xmm3, [B], xmm0
    c.Emit({0x66, 0x0F, 0x38, 0x14, 0xE2});                      // blendvps xmm4, xmm2, xmm0
    c.Emit({0x66, 0x0F, 0x38, 0x14, 0x2D}); c.RipDisp(kData + 0x20); // blendvps xmm5, [B], xmm0
    c.Emit({0x66, 0x0F, 0x38, 0x15, 0xF2});                      // blendvpd xmm6, xmm2, xmm0
    c.Emit({0x66, 0x0F, 0x38, 0x15, 0x3D}); c.RipDisp(kData + 0x20); // blendvpd xmm7, [B], xmm0
    c.Emit({0xF3, 0x0F, 0x7F, 0x0D}); c.RipDisp(kData + 0x40);   // movdqu [..], xmm1
    c.Emit({0xF3, 0x0F, 0x7F, 0x1D}); c.RipDisp(kData + 0x50);   // xmm3
    c.Emit({0xF3, 0x0F, 0x7F, 0x25}); c.RipDisp(kData + 0x60);   // xmm4
    c.Emit({0xF3, 0x0F, 0x7F, 0x2D}); c.RipDisp(kData + 0x70);   // xmm5
    c.Emit({0xF3, 0x0F, 0x7F, 0x35}); c.RipDisp(kData + 0x80);   // xmm6
    c.Emit({0xF3, 0x0F, 0x7F, 0x3D}); c.RipDisp(kData + 0x90);   // xmm7
    c.Emit({0xC3});
    Setup(ex, c);
    uint8_t mask[16], a[16], b[16];
    const uint32_t mdw[4] = {0x80000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x80000001u};
    std::memcpy(mask, mdw, 16);
    for (int i = 0; i < 16; ++i) { a[i] = static_cast<uint8_t>(0x11 + i); b[i] = static_cast<uint8_t>(0xA0 + i); }
    assert(ex.WriteMem(kData, mask, 16) && ex.WriteMem(kData + 0x10, a, 16) && ex.WriteMem(kData + 0x20, b, 16));
    std::memset(ex.Cpu().ymm[1] + 16, 0xAB, 16); // the legacy-SSE form leaves bits 255:128 alone
    X64RunResult r = ex.Run(kCode, 200);
    assert(r.reason == X64StopReason::Returned);
    for (int i = 16; i < 32; ++i) assert(r.final_cpu.ymm[1][i] == 0xAB);
    for (int k = 0; k < 6; ++k) {
        const int es = k < 2 ? 1 : (k < 4 ? 4 : 8);
        uint8_t got[16], want[16];
        assert(ex.ReadMem(kData + 0x40 + 0x10 * k, got, 16));
        for (int i = 0; i < 16 / es; ++i) {
            const bool pick = (mask[es * i + es - 1] & 0x80) != 0;
            std::memcpy(want + es * i, (pick ? b : a) + es * i, es);
        }
        assert(std::memcmp(got, want, 16) == 0);
    }
    // Spot checks against the mask by hand: PBLENDVB takes bytes 3, 11, 12? only where the byte's top bit is set.
    uint8_t out[16];
    assert(ex.ReadMem(kData + 0x40, out, 16));
    assert(out[3] == b[3] && out[2] == a[2] && out[7] == a[7] && out[8] == b[8] && out[15] == b[15] && out[12] == a[12]);
    assert(ex.ReadMem(kData + 0x70, out, 16)); // BLENDVPS: dwords 0, 2, 3 from B
    assert(std::memcmp(out, b, 4) == 0 && std::memcmp(out + 4, a + 4, 4) == 0 && std::memcmp(out + 8, b + 8, 8) == 0);
    assert(ex.ReadMem(kData + 0x90, out, 16)); // BLENDVPD: qword 0 from A (bit 63 clear), qword 1 from B
    assert(std::memcmp(out, a, 8) == 0 && std::memcmp(out + 8, b + 8, 8) == 0);
    std::cout << "[x64_hybrid] SSE4.1 PBLENDVB / BLENDVPS / BLENDVPD without VEX OK" << std::endl;
}

// SSE3 horizontal and alternating arithmetic (HADDPS / HSUBPS / HADDPD / ADDSUBPS, legacy and VEX): AoMRT_s.exe's job thread
// stopped at 0x1425bd8bd on `vhaddps xmm2, xmm1, xmm1` (c5 f3 7c d1) after the splash, at 62.6e9 steps.
void TestSse3Horizontal() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x0F, 0x10, 0x0D}); c.RipDisp(kData);                // movups xmm1, [A]
    c.Emit({0x0F, 0x10, 0x15}); c.RipDisp(kData + 0x10);         // movups xmm2, [B]
    c.Emit({0x0F, 0x28, 0xD9});                                  // movaps xmm3, xmm1
    c.Emit({0xF2, 0x0F, 0x7C, 0xDA});                            // haddps xmm3, xmm2
    c.Emit({0x0F, 0x28, 0xE1});                                  // movaps xmm4, xmm1
    c.Emit({0xF2, 0x0F, 0x7D, 0xE2});                            // hsubps xmm4, xmm2
    c.Emit({0xC5, 0xF3, 0x7C, 0xEA});                            // vhaddps xmm5, xmm1, xmm2
    c.Emit({0x0F, 0x28, 0xF1});                                  // movaps xmm6, xmm1
    c.Emit({0xF2, 0x0F, 0xD0, 0xF2});                            // addsubps xmm6, xmm2
    c.Emit({0x66, 0x0F, 0x10, 0x3D}); c.RipDisp(kData + 0x20);   // movupd xmm7, [C]
    c.Emit({0x66, 0x0F, 0x7C, 0xFF});                            // haddpd xmm7, xmm7
    c.Emit({0xF3, 0x0F, 0x7F, 0x1D}); c.RipDisp(kData + 0x40);   // movdqu [..], xmm3
    c.Emit({0xF3, 0x0F, 0x7F, 0x25}); c.RipDisp(kData + 0x50);   // xmm4
    c.Emit({0xF3, 0x0F, 0x7F, 0x2D}); c.RipDisp(kData + 0x60);   // xmm5
    c.Emit({0xF3, 0x0F, 0x7F, 0x35}); c.RipDisp(kData + 0x70);   // xmm6
    c.Emit({0xF3, 0x0F, 0x7F, 0x3D}); c.RipDisp(kData + 0x80);   // xmm7
    c.Emit({0xC3});
    Setup(ex, c);
    const float a[4] = {1, 2, 3, 4}, b[4] = {10, 20, 30, 40};
    const double cd[2] = {1.5, 2.25};
    assert(ex.WriteMem(kData, a, 16) && ex.WriteMem(kData + 0x10, b, 16) && ex.WriteMem(kData + 0x20, cd, 16));
    std::memset(ex.Cpu().ymm[5] + 16, 0xAB, 16); // VEX.128 zeroes bits 255:128
    X64RunResult r = ex.Run(kCode, 200);
    assert(r.reason == X64StopReason::Returned);
    for (int i = 16; i < 32; ++i) assert(r.final_cpu.ymm[5][i] == 0);
    float f[4];
    assert(ex.ReadMem(kData + 0x40, f, 16) && f[0] == 3 && f[1] == 7 && f[2] == 30 && f[3] == 70);
    assert(ex.ReadMem(kData + 0x50, f, 16) && f[0] == -1 && f[1] == -1 && f[2] == -10 && f[3] == -10);
    assert(ex.ReadMem(kData + 0x60, f, 16) && f[0] == 3 && f[1] == 7 && f[2] == 30 && f[3] == 70);
    assert(ex.ReadMem(kData + 0x70, f, 16) && f[0] == -9 && f[1] == 22 && f[2] == -27 && f[3] == 44);
    double dd[2];
    assert(ex.ReadMem(kData + 0x80, dd, 16) && dd[0] == 3.75 && dd[1] == 3.75);
    std::cout << "[x64_hybrid] SSE3 HADDPS / HSUBPS / VHADDPS / ADDSUBPS / HADDPD OK" << std::endl;
}

// DPPS / VDPPS / DPPD (66 0F 3A 40 / 41): AoMRT_s.exe's engine math (0x1404c33b7 is `vdpps xmm0, xmm2, xmm2, 0x7F`, a 3-component
// dot product broadcast to every lane). Products picked by imm[7:4], summed as (p0 + p1) + (p2 + p3), result broadcast by imm[3:0];
// the 256-bit form works on each 128-bit lane with the same immediate.
void TestDotProduct() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x0F, 0x10, 0x0D}); c.RipDisp(kData);                // movups xmm1, [A]
    c.Emit({0x0F, 0x10, 0x15}); c.RipDisp(kData + 0x10);         // movups xmm2, [B]
    c.Emit({0x0F, 0x28, 0xD9});                                  // movaps xmm3, xmm1
    c.Emit({0x66, 0x0F, 0x3A, 0x40, 0xDA, 0x71});                // dpps xmm3, xmm2, 0x71
    c.Emit({0xC4, 0xE3, 0x71, 0x40, 0xE2, 0x7F});                // vdpps xmm4, xmm1, xmm2, 0x7F
    c.Emit({0x0F, 0x28, 0xE9});                                  // movaps xmm5, xmm1
    c.Emit({0x66, 0x0F, 0x3A, 0x40, 0x2D}); c.RipDisp(kData + 0x10, 1); c.Emit({0xFF}); // dpps xmm5, [B], 0xFF
    c.Emit({0xC5, 0xFC, 0x10, 0x35}); c.RipDisp(kData + 0x20);   // vmovups ymm6, [A8]
    c.Emit({0xC4, 0xE3, 0x4D, 0x40, 0x3D}); c.RipDisp(kData + 0x20, 1); c.Emit({0xF1}); // vdpps ymm7, ymm6, [A8], 0xF1
    c.Emit({0x66, 0x0F, 0x10, 0x05}); c.RipDisp(kData + 0x40);   // movupd xmm0, [D1]
    c.Emit({0x66, 0x0F, 0x10, 0x15}); c.RipDisp(kData + 0x50);   // movupd xmm2, [D2]
    c.Emit({0x66, 0x0F, 0x3A, 0x41, 0xC2, 0x32});                // dppd xmm0, xmm2, 0x32
    c.Emit({0x0F, 0x11, 0x1D}); c.RipDisp(kData + 0x60);         // movups [o3], xmm3
    c.Emit({0x0F, 0x11, 0x25}); c.RipDisp(kData + 0x70);         // movups [o4], xmm4
    c.Emit({0x0F, 0x11, 0x2D}); c.RipDisp(kData + 0x80);         // movups [o5], xmm5
    c.Emit({0xC5, 0xFC, 0x11, 0x3D}); c.RipDisp(kData + 0x90);   // vmovups [o7], ymm7
    c.Emit({0x0F, 0x11, 0x05}); c.RipDisp(kData + 0xC0);         // movups [o0], xmm0
    c.Emit({0xC3});
    Setup(ex, c);
    const float a[4] = {1, 2, 3, 4}, b[4] = {5, 6, 7, 8}, a8[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const double d1[2] = {1.5, 2.0}, d2[2] = {4.0, 0.25};
    assert(ex.WriteMem(kData, a, 16) && ex.WriteMem(kData + 0x10, b, 16) && ex.WriteMem(kData + 0x20, a8, 32) &&
           ex.WriteMem(kData + 0x40, d1, 16) && ex.WriteMem(kData + 0x50, d2, 16));
    X64RunResult r = ex.Run(kCode, 200);
    assert(r.reason == X64StopReason::Returned);
    float o[8];
    assert(ex.ReadMem(kData + 0x60, o, 16));
    assert(o[0] == 38 && o[1] == 0 && o[2] == 0 && o[3] == 0);              // 1*5 + 2*6 + 3*7, lane 0 only
    assert(ex.ReadMem(kData + 0x70, o, 16));
    assert(o[0] == 38 && o[1] == 38 && o[2] == 38 && o[3] == 38);           // VEX three-operand, broadcast
    assert(ex.ReadMem(kData + 0x80, o, 16));
    assert(o[0] == 70 && o[1] == 70 && o[2] == 70 && o[3] == 70);           // memory source, all four products
    assert(ex.ReadMem(kData + 0x90, o, 32));
    assert(o[0] == 30 && o[1] == 0 && o[2] == 0 && o[3] == 0);              // low lane: 1 + 4 + 9 + 16
    assert(o[4] == 174 && o[5] == 0 && o[6] == 0 && o[7] == 0);             // high lane: 25 + 36 + 49 + 64
    double od[2];
    assert(ex.ReadMem(kData + 0xC0, od, 16));
    assert(od[0] == 0 && od[1] == 6.5);                                     // 1.5*4 + 2*0.25 into lane 1 only
    std::cout << "[x64_hybrid] DPPS / VDPPS / DPPD OK" << std::endl;
}

// SSE4.2 PCMPESTRI / PCMPESTRM / PCMPISTRI / PCMPISTRM (66 0F 3A 60..63): AoMRT_s.exe hits `66 0f 3a 61 f0 40` at 0x143709cb0.
void TestPcmpStr() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0x0F, 0x10, 0x35}); c.RipDisp(kData);                  // movups xmm6, [needle]
    c.Emit({0x0F, 0x10, 0x05}); c.RipDisp(kData + 0x10);           // movups xmm0, [haystack]
    // 1) PCMPESTRI xmm6, xmm0, 0x40 (Equal Any, MSB index, unsigned bytes): needle "ae" (len 2), haystack "hello world" (len 11) -> 'e' at 1
    c.Emit({0xB8, 2, 0, 0, 0});                                    // mov eax, 2
    c.Emit({0xBA, 11, 0, 0, 0});                                   // mov edx, 11
    c.Emit({0x66, 0x0F, 0x3A, 0x61, 0xF0, 0x40});                  // pcmpestri xmm6, xmm0, 0x40
    c.Emit({0x48, 0x89, 0x0D}); c.RipDisp(kData + 0x40);           // mov [out0], rcx
    // 2) PCMPISTRI xmm6, xmm0, 0x0C (Equal Ordered substring, LSB): needle "wor\0", haystack "hello world\0" -> index 6
    c.Emit({0x0F, 0x10, 0x35}); c.RipDisp(kData + 0x20);           // movups xmm6, ["wor\0"]
    c.Emit({0x66, 0x0F, 0x3A, 0x63, 0xF0, 0x0C});                  // pcmpistri xmm6, xmm0, 0x0C
    c.Emit({0x48, 0x89, 0x0D}); c.RipDisp(kData + 0x48);           // mov [out1], rcx
    // 3) PCMPESTRM xmm6, xmm0, 0x04 (Ranges, bitmask in xmm0): range 'a'..'z' (len 2) vs "A1b2C\0" (len 5) -> bit 2 ('b') = 0x04
    c.Emit({0x0F, 0x10, 0x35}); c.RipDisp(kData + 0x30);           // movups xmm6, ["az"]
    c.Emit({0x0F, 0x10, 0x05}); c.RipDisp(kData + 0x38);           // movups xmm0, ["A1b2C"]
    c.Emit({0xB8, 2, 0, 0, 0});                                    // mov eax, 2
    c.Emit({0xBA, 5, 0, 0, 0});                                    // mov edx, 5
    c.Emit({0x66, 0x0F, 0x3A, 0x60, 0xF0, 0x04});                  // pcmpestrm xmm6, xmm0, 0x04
    c.Emit({0x0F, 0x11, 0x05}); c.RipDisp(kData + 0x50);           // movups [out2], xmm0
    c.Emit({0xC3});
    Setup(ex, c);
    const char s_ae[16] = "ae";
    const char s_hello[16] = "hello world";
    const char s_wor[16] = "wor";
    const char s_az[8] = "az";
    const char s_mix[16] = "A1b2C";
    assert(ex.WriteMem(kData, s_ae, 16) && ex.WriteMem(kData + 0x10, s_hello, 16) && ex.WriteMem(kData + 0x20, s_wor, 16));
    assert(ex.WriteMem(kData + 0x30, s_az, 8) && ex.WriteMem(kData + 0x38, s_mix, 16));
    auto r = ex.Run(kCode, 10000);
    assert(r.reason == X64StopReason::Returned);
    uint64_t idx0 = 99, idx1 = 99, mask2 = 99;
    assert(ex.ReadU64(kData + 0x40, idx0) && ex.ReadU64(kData + 0x48, idx1) && ex.ReadU64(kData + 0x50, mask2));
    assert(idx0 == 1 && idx1 == 6 && mask2 == 0x04);
    std::cout << "[x64_hybrid] SSE4.2 PCMPESTRI / PCMPISTRI / PCMPESTRM OK" << std::endl;
}

// ---- UCRT printf family (__stdio_common_v*printf*) ----
// Drives the registered imports through guest code with the real Windows x64 ABI (7 args: 4 in
// registers + 3 on the stack), so slot reading, stack args and the return value are all exercised.
constexpr uint64_t kPfArgs = 0x20000;   // 7-slot argument block the thunk loads
constexpr uint64_t kPfVa = 0x20100;     // the va_list: consecutive 8-byte slots
constexpr uint64_t kPfBuf = 0x21000;    // output buffer (0x1000 bytes, canary-filled)
constexpr uint64_t kPfFmt = 0x22000;    // format string
constexpr uint64_t kPfStr = 0x23000;    // string arguments
constexpr uint64_t kPfStruct = 0x24000; // ANSI/UNICODE_STRING

struct PfHarness {
    X64HybridExecutor ex;
    uint64_t iat = kData;
    std::vector<uint64_t> trampolines;
    PfHarness() {
        Code c;
        c.Emit({0x48, 0x83, 0xEC, 0x48});                       // sub rsp, 0x48
        c.Emit({0x48, 0xB8}); c.Imm64(kPfArgs);                 // mov rax, kPfArgs
        c.Emit({0x48, 0x8B, 0x08});                             // mov rcx, [rax]
        c.Emit({0x48, 0x8B, 0x50, 0x08});                       // mov rdx, [rax+8]
        c.Emit({0x4C, 0x8B, 0x40, 0x10});                       // mov r8,  [rax+16]
        c.Emit({0x4C, 0x8B, 0x48, 0x18});                       // mov r9,  [rax+24]
        c.Emit({0x4C, 0x8B, 0x50, 0x20});                       // mov r10, [rax+32]
        c.Emit({0x4C, 0x89, 0x54, 0x24, 0x20});                 // mov [rsp+32], r10
        c.Emit({0x4C, 0x8B, 0x50, 0x28});                       // mov r10, [rax+40]
        c.Emit({0x4C, 0x89, 0x54, 0x24, 0x28});                 // mov [rsp+40], r10
        c.Emit({0x4C, 0x8B, 0x50, 0x30});                       // mov r10, [rax+48]
        c.Emit({0x4C, 0x89, 0x54, 0x24, 0x30});                 // mov [rsp+48], r10
        c.Emit({0xFF, 0x15}); c.RipDisp(kData);                 // call [rip -> IAT slot]
        c.Emit({0x48, 0x83, 0xC4, 0x48});                       // add rsp, 0x48
        c.Emit({0xC3});
        Setup(ex, c);
        assert(ex.MapRegion(0x20000, 0x6000, "printf scratch"));
        macky::RegisterX64CrtAndKernelBaseShims(ex);
    }
    // Calls the import `name` with `args` (up to 7); returns EAX as a signed int.
    int Call(const char* name, std::vector<uint64_t> args) {
        const uint64_t t = ex.AddImportTrampoline("api-ms-win-crt-stdio-l1-1-0.dll", name);
        assert(t != 0 && ex.WriteU64(kData, t));
        args.resize(7, 0);
        assert(ex.WriteMem(kPfArgs, args.data(), 7 * 8));
        X64RunResult r = ex.Run(kCode, 100000);
        assert(r.reason == X64StopReason::Returned);
        return static_cast<int32_t>(r.final_cpu.gpr[X64CpuState::RAX]);
    }
    void SetVa(std::initializer_list<uint64_t> slots) {
        std::vector<uint64_t> v(slots);
        v.push_back(0);
        assert(ex.WriteMem(kPfVa, v.data(), v.size() * 8));
    }
    static uint64_t Bits(double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::u16string& s) { assert(ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1))); }
    void FillBuf(uint8_t v) { std::vector<uint8_t> b(0x1000, v); assert(ex.WriteMem(kPfBuf, b.data(), b.size())); }
    std::string BufA() { return ex.ReadCString(kPfBuf, 0xFFF); }
    std::u16string BufW() {
        std::u16string s;
        for (int i = 0; i < 0x7FF; ++i) {
            uint16_t c = 0;
            assert(ex.ReadMem(kPfBuf + 2 * i, &c, 2));
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }
    uint8_t BufByte(size_t i) { uint8_t b = 0; assert(ex.ReadMem(kPfBuf + i, &b, 1)); return b; }
    uint32_t Errno() {
        const uint64_t t = ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno");
        assert(ex.WriteU64(kData, t));
        std::vector<uint64_t> args(7, 0);
        assert(ex.WriteMem(kPfArgs, args.data(), 56));
        X64RunResult r = ex.Run(kCode, 100000);
        uint32_t v = 0;
        assert(r.reason == X64StopReason::Returned && ex.ReadU32(r.final_cpu.gpr[X64CpuState::RAX], v));
        return v;
    }
    // __stdio_common_vsprintf_s with `fmt` and the va_list set by SetVa: text out, or "<fail>".
    std::string Fmt(const std::string& fmt, uint64_t options = 0) {
        PutA(kPfFmt, fmt);
        FillBuf(0xCD);
        const int n = Call("__stdio_common_vsprintf_s", {options, kPfBuf, 0x800, kPfFmt, 0, kPfVa});
        if (n < 0) return "<fail>";
        assert(static_cast<size_t>(n) == BufA().size());
        return BufA();
    }
    std::string FmtW(const std::u16string& fmt, uint64_t options = macky::kCrtPrintfLegacyWide) {
        PutW(kPfFmt, fmt);
        FillBuf(0xCD);
        const int n = Call("__stdio_common_vswprintf_s", {options, kPfBuf, 0x400, kPfFmt, 0, kPfVa});
        if (n < 0) return "<fail>";
        const std::u16string w = BufW();
        assert(static_cast<size_t>(n) == w.size());
        std::string a;
        for (char16_t c : w) a.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        return a;
    }
};

std::u16string W16(const char* s) { std::u16string w; while (*s) w.push_back(static_cast<unsigned char>(*s++)); return w; }

void TestPrintfFormatter() {
    PfHarness h;
    h.PutA(kPfStr, "abc");
    h.PutW(kPfStr + 0x100, W16("wide"));
    // Integers: flags, width, precision, `*`, `.*`, every length modifier (long = 32 bits).
    h.SetVa({42});                    assert(h.Fmt("%d") == "42");
    h.SetVa({static_cast<uint64_t>(-42)}); assert(h.Fmt("%d") == "-42");
    h.SetVa({42, 42, 42, 42, 42});    assert(h.Fmt("[%5d][%-5d][%05d][%+d][% d]") == "[   42][42   ][00042][+42][ 42]");
    h.SetVa({7});                     assert(h.Fmt("%.3d") == "007");
    h.SetVa({0});                     assert(h.Fmt("[%.0d]") == "[]");
    h.SetVa({255, 255, 255, 255});    assert(h.Fmt("%x %X %#x %#o") == "ff FF 0xff 0377");
    h.SetVa({0xFFFFFFFFull});         assert(h.Fmt("%u") == "4294967295");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%u") == "4294967295");          // 32-bit default
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%lu") == "4294967295");         // long = 32 bits on Windows
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%llu") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%I64u") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%Iu") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%zu") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%ju") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%tu") == "8589934591");
    h.SetVa({0x1FFFFFFFFull});        assert(h.Fmt("%I32u") == "4294967295");
    h.SetVa({0x12345});               assert(h.Fmt("%hu") == "9029");
    h.SetVa({0x1FF});                 assert(h.Fmt("%hhu") == "255");
    h.SetVa({0xFF});                  assert(h.Fmt("%hhd") == "-1");
    h.SetVa({0xFFFF});                assert(h.Fmt("%hd") == "-1");
    h.SetVa({static_cast<uint64_t>(-1)}); assert(h.Fmt("%lld") == "-1");
    h.SetVa({static_cast<uint64_t>(INT64_MIN)}); assert(h.Fmt("%I64d") == "-9223372036854775808");
    h.SetVa({8, 5, 42});              assert(h.Fmt("[%*.*d]") == "[   00042]");
    h.SetVa({static_cast<uint64_t>(-6), 42}); assert(h.Fmt("[%*d]") == "[42    ]");        // negative width = '-'
    h.SetVa({static_cast<uint64_t>(-1), 42}); assert(h.Fmt("[%.*d]") == "[42]");            // negative precision = none
    h.SetVa({5});                     assert(h.Fmt("100%% %d") == "100% 5");
    // Strings and chars (narrow function: %s narrow, %S / %ls wide, %hs narrow).
    h.SetVa({kPfStr});                assert(h.Fmt("%s") == "abc");
    h.SetVa({kPfStr, kPfStr, kPfStr, kPfStr}); assert(h.Fmt("[%5s][%-5s][%.2s][%05s]") == "[  abc][abc  ][ab][00abc]");
    h.SetVa({3, kPfStr});             assert(h.Fmt("[%.*s]") == "[abc]");
    h.SetVa({0});                     assert(h.Fmt("%s") == "(null)");
    h.SetVa({0});                     assert(h.Fmt("%.3s") == "(nu");
    h.SetVa({kPfStr + 0x100});        assert(h.Fmt("%S") == "wide");
    h.SetVa({kPfStr + 0x100});        assert(h.Fmt("%ls") == "wide");
    h.SetVa({kPfStr + 0x100});        assert(h.Fmt("%ws") == "wide");
    h.SetVa({kPfStr});                assert(h.Fmt("%hs") == "abc");
    h.SetVa({2, kPfStr + 0x100});     assert(h.Fmt("%.*ls") == "wi");
    h.SetVa({'x', 'y', 'z'});         assert(h.Fmt("%c%c%c") == "xyz");
    h.SetVa({'q', 'r'});              assert(h.Fmt("%lc%C") == "qr");
    h.SetVa({0x100});                 assert(h.Fmt("%lc") == "<fail>");   // no byte for U+0100 in the C locale
    h.SetVa({'k', 'k'});              assert(h.Fmt("[%3c][%-3c]") == "[  k][k  ]");
    // %Z (ANSI_STRING / UNICODE_STRING), %p, %n.
    {
        struct { uint16_t len, max; uint32_t pad; uint64_t buf; } as = {3, 4, 0, kPfStr}, us = {8, 8, 0, kPfStr + 0x100};
        assert(h.ex.WriteMem(kPfStruct, &as, 16) && h.ex.WriteMem(kPfStruct + 0x20, &us, 16));
        h.SetVa({kPfStruct});         assert(h.Fmt("%Z") == "abc");
        h.SetVa({kPfStruct + 0x20});  assert(h.Fmt("%wZ") == "wide");
        h.SetVa({0});                 assert(h.Fmt("%Z") == "(null)");
    }
    h.SetVa({0x1410c45cfull});        assert(h.Fmt("%p") == "00000001410C45CF");
    h.SetVa({0});                     assert(h.Fmt("%p") == "0000000000000000");
    h.SetVa({0x1234, 0x1234});        assert(h.Fmt("[%20p][%-20p]") == "[    0000000000001234][0000000000001234    ]");
    h.SetVa({0});                     assert(h.Fmt("%n") == "<fail>");      // %n is rejected unless enabled
    assert(h.Errno() == 22);
    // Invalid formats.
    h.SetVa({1});                     assert(h.Fmt("%y") == "<fail>");
    h.SetVa({1});                     assert(h.Fmt("abc%") == "<fail>");
    h.SetVa({1});                     assert(h.Fmt("%1$d") == "<fail>");    // positional only in the _p forms
    // Floating point: doubles arrive as their bit pattern in one slot; compared with the host.
    const double dv[] = {0.0, -0.0, 1.0, -1.5, 3.14159265358979, 1e-5, 123456789.125, 1e300, 5e-324, 0.5, 100.0, 1e15, 2.5e-7};
    const char* fv[] = {"%f", "%.0f", "%.3f", "%10.2f", "%-10.2f|", "%+.1f", "% .2f", "%010.3f", "%#.0f", "%e", "%.0e", "%E",
                        "%.10e", "%g", "%G", "%.3g", "%#g", "%12g", "%.0g", "%15.4e"};
    for (double d : dv) {
        for (const char* f : fv) {
            char host[1024];
            std::snprintf(host, sizeof host, f, d);
            h.SetVa({PfHarness::Bits(d)});
            const std::string got = h.Fmt(f);
            if (got != host) { std::printf("[x64_hybrid] printf mismatch for %s of %g: got \"%s\" expected \"%s\"\n", f, d, got.c_str(), host); assert(false); }
        }
    }
    h.SetVa({PfHarness::Bits(1e300)});             assert(h.Fmt("%.0f").size() == 301);
    h.SetVa({PfHarness::Bits(1.5)});               assert(h.Fmt("%Lf") == "1.500000"); // long double == double on MSVC
    // inf / nan: "inf", "nan", "-nan(ind)", "nan(snan)", zero flag ignored.
    h.SetVa({0x7FF0000000000000ull});              assert(h.Fmt("%f") == "inf");
    h.SetVa({0xFFF0000000000000ull});              assert(h.Fmt("%e") == "-inf");
    h.SetVa({0x7FF0000000000000ull});              assert(h.Fmt("%+g") == "+inf");
    h.SetVa({0x7FF0000000000000ull});              assert(h.Fmt("%F") == "INF");
    h.SetVa({0x7FF8000000000000ull});              assert(h.Fmt("%f") == "nan");
    h.SetVa({0xFFF8000000000000ull});              assert(h.Fmt("%f") == "-nan(ind)");
    h.SetVa({0x7FF0000000000001ull});              assert(h.Fmt("%g") == "nan(snan)");
    h.SetVa({0xFFF8000000000000ull});              assert(h.Fmt("%G") == "-NAN(IND)");
    h.SetVa({0x7FF0000000000000ull, 0x7FF0000000000000ull}); assert(h.Fmt("[%08f][%-6f]") == "[     inf][inf   ]");
    // %a: default precision 13, normalized, denormals, rounding, flags.
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%a") == "0x1.0000000000000p+0");
    h.SetVa({PfHarness::Bits(-2.5)});              assert(h.Fmt("%a") == "-0x1.4000000000000p+1");
    h.SetVa({PfHarness::Bits(0.0)});               assert(h.Fmt("%a") == "0x0.0000000000000p+0");
    h.SetVa({PfHarness::Bits(5e-324)});            assert(h.Fmt("%a") == "0x0.0000000000001p-1022");
    h.SetVa({PfHarness::Bits(255.0)});             assert(h.Fmt("%A") == "0X1.FE00000000000P+7");
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%.0a") == "0x1p+0");
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%#.0a") == "0x1.p+0");
    h.SetVa({PfHarness::Bits(1.5)});               assert(h.Fmt("%.0a") == "0x2p+0");   // ties to even
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%.3a") == "0x1.000p+0");
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%.15a") == "0x1.000000000000000p+0");
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%+a") == "+0x1.0000000000000p+0");
    h.SetVa({PfHarness::Bits(1.0)});               assert(h.Fmt("%025a") == "0x000001.0000000000000p+0");
    // Wide function: legacy specifiers (header default): %s/%c wide, %S/%C narrow, %ls/%hs explicit.
    h.SetVa({kPfStr + 0x100});                     assert(h.FmtW(W16("%s")) == "wide");
    h.SetVa({kPfStr});                             assert(h.FmtW(W16("%S")) == "abc");
    h.SetVa({kPfStr + 0x100});                     assert(h.FmtW(W16("%ls")) == "wide");
    h.SetVa({kPfStr});                             assert(h.FmtW(W16("%hs")) == "abc");
    h.SetVa({2, kPfStr + 0x100});                  assert(h.FmtW(W16("%.*ls")) == "wi");
    h.SetVa({'a', 'b'});                           assert(h.FmtW(W16("%c%C")) == "ab");
    h.SetVa({42, 255});                            assert(h.FmtW(W16("%d|%x")) == "42|ff");
    h.SetVa({0});                                  assert(h.FmtW(W16("%s")) == "(null)");
    // Standard C (no LEGACY_WIDE bit): %s is narrow in the wide functions, %ls / %S wide.
    h.SetVa({kPfStr});                             assert(h.FmtW(W16("%s"), 0) == "abc");
    h.SetVa({kPfStr + 0x100});                     assert(h.FmtW(W16("%ls"), 0) == "wide");
    h.SetVa({kPfStr + 0x100});                     assert(h.FmtW(W16("%S"), 0) == "wide");
    // UTF-16 units above 0xFF survive in wide output and in wide arguments.
    h.PutW(kPfStr + 0x200, std::u16string(u"Ж€"));
    h.SetVa({kPfStr + 0x200, 0x20AC});
    h.PutW(kPfFmt, std::u16string(u"%ls|%lc"));
    h.FillBuf(0);
    assert(h.Call("__stdio_common_vswprintf_s", {macky::kCrtPrintfLegacyWide, kPfBuf, 0x100, kPfFmt, 0, kPfVa}) == 4);
    assert(h.BufW() == std::u16string(u"Ж€|€"));
    // The case AoMRT_s.exe hits: swprintf_s(buf, n, L"%.*ls", len, ptr).
    h.PutW(kPfStr + 0x300, W16("\\Device\\HarddiskVolume3\\Game\\AoMRT_s.exe"));
    h.SetVa({40, kPfStr + 0x300});
    assert(h.FmtW(W16("%.*ls")) == "\\Device\\HarddiskVolume3\\Game\\AoMRT_s.exe");
    std::cout << "[x64_hybrid] UCRT printf formatter (flags, width, precision, lengths, strings, floats, %a, wide) OK" << std::endl;
}

void TestPrintfFamily() {
    PfHarness h;
    h.PutA(kPfFmt, "n=%d");
    h.PutW(kPfFmt + 0x100, W16("n=%d"));
    h.SetVa({12345});
    constexpr uint64_t kStd = macky::kCrtPrintfStandardSnprintf, kTerm = macky::kCrtPrintfLegacyVsprintfNullTermination;
    constexpr uint64_t kTrunc = ~0ull;

    // ---- __stdio_common_vsprintf (narrow, plain) ----
    // Fits (count > len): text + NUL, returns len.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 100, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // vsprintf passes count = -1 (SIZE_MAX).
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, ~0ull, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // Legacy _vsnprintf (LEGACY_VSPRINTF_NULL_TERMINATION): exactly full -> returns len, NO terminator.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kTerm, kPfBuf, 7, kPfFmt, 0, kPfVa}) == 7);
    assert(h.BufByte(6) == '5' && h.BufByte(7) == 0xCD);
    // Legacy truncation: count chars stored, no NUL, returns -1.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kTerm, kPfBuf, 4, kPfFmt, 0, kPfVa}) == -1);
    assert(h.BufByte(0) == 'n' && h.BufByte(3) == '2' && h.BufByte(4) == 0xCD);
    // NULL buffer and count 0: the output is only counted (_vsnprintf(NULL, 0) returns the length).
    assert(h.Call("__stdio_common_vsprintf", {kTerm, 0, 0, kPfFmt, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vsprintf", {0, 0, 0, kPfFmt, 0, kPfVa}) == 7);
    // Buffer with count 0: nothing stored, -1.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kTerm, kPfBuf, 0, kPfFmt, 0, kPfVa}) == -1 && h.BufByte(0) == 0xCD);
    // _vscprintf / snprintf(NULL, 0): STANDARD_SNPRINTF_BEHAVIOR returns the needed length.
    assert(h.Call("__stdio_common_vsprintf", {kStd, 0, 0, kPfFmt, 0, kPfVa}) == 7);
    // C99 snprintf truncation: count-1 chars + NUL, returns the full length.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kStd, kPfBuf, 4, kPfFmt, 0, kPfVa}) == 7);
    assert(h.BufA() == "n=1" && h.BufByte(4) == 0xCD);
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kStd, kPfBuf, 1, kPfFmt, 0, kPfVa}) == 7 && h.BufByte(0) == 0 && h.BufByte(1) == 0xCD);
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {kStd, kPfBuf, 7, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=1234");
    // No flag (_vsnprintf_c, vsprintf): always terminated; a full buffer keeps count-1 characters, -2.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 4, kPfFmt, 0, kPfVa}) == -2 && h.BufA() == "n=1");
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 7, kPfFmt, 0, kPfVa}) == -2 && h.BufA() == "n=1234");
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 8, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // StringCchPrintfW pattern (PartyWin.dll's HTTP headers): _vsnwprintf(dest, cchDest - 1) with an
    // exact fit returns the length, and strsafe terminates at cchDest - 1 itself.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf", {kTerm | macky::kCrtPrintfLegacyWide, kPfBuf, 7, kPfFmt + 0x100, 0, kPfVa}) == 7);
    // Validation: NULL format / NULL buffer with count > 0 -> -1, errno EINVAL.
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 10, 0, 0, kPfVa}) == -1 && h.Errno() == 22);
    assert(h.Call("__stdio_common_vsprintf", {0, 0, 10, kPfFmt, 0, kPfVa}) == -1);
    // A format error returns -1.
    h.PutA(kPfFmt + 0x200, "%y");
    assert(h.Call("__stdio_common_vsprintf", {0, kPfBuf, 10, kPfFmt + 0x200, 0, kPfVa}) == -1);

    // ---- __stdio_common_vsprintf_s ----
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf_s", {0, kPfBuf, 8, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // Overflow (len >= count): buffer[0] = 0, ERANGE, -1.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf_s", {0, kPfBuf, 7, kPfFmt, 0, kPfVa}) == -1);
    assert(h.BufByte(0) == 0 && h.Errno() == 34);
    // count == 0 or NULL buffer -> -1 (EINVAL), nothing written.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf_s", {0, kPfBuf, 0, kPfFmt, 0, kPfVa}) == -1 && h.BufByte(0) == 0xCD && h.Errno() == 22);
    assert(h.Call("__stdio_common_vsprintf_s", {0, 0, 8, kPfFmt, 0, kPfVa}) == -1);
    // Format error: buffer[0] = 0, -1.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf_s", {0, kPfBuf, 10, kPfFmt + 0x200, 0, kPfVa}) == -1 && h.BufByte(0) == 0);

    // ---- __stdio_common_vsnprintf_s(options, buf, bufsize, count, fmt, locale, va) ----
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 20, 20, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // _TRUNCATE: truncated to bufsize-1 + NUL, returns -1 (errno STRUNCATE 80).
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 5, kTrunc, kPfFmt, 0, kPfVa}) == -1);
    assert(h.BufA() == "n=12" && h.Errno() == 80);
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 8, kTrunc, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // count < bufsize: at most `count` chars + NUL; cut -> -1.
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 20, 4, kPfFmt, 0, kPfVa}) == -1 && h.BufA() == "n=12");
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 20, 7, kPfFmt, 0, kPfVa}) == 7 && h.BufA() == "n=12345");
    // count >= bufsize and the text does not fit: like _s (buffer[0] = 0, ERANGE).
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 5, 50, kPfFmt, 0, kPfVa}) == -1 && h.BufByte(0) == 0 && h.Errno() == 34);
    assert(h.Call("__stdio_common_vsnprintf_s", {0, kPfBuf, 0, 0, kPfFmt, 0, kPfVa}) == -1);

    // ---- __stdio_common_vsprintf_p: positional parameters ----
    h.PutA(kPfFmt + 0x300, "%2$s %1$d %1$05d %2$.1s");
    h.PutA(kPfStr, "abc");
    h.SetVa({42, kPfStr});
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsprintf_p", {0, kPfBuf, 64, kPfFmt + 0x300, 0, kPfVa}) == 14 && h.BufA() == "abc 42 00042 a");
    h.PutA(kPfFmt + 0x400, "%*2$d|%1$d");   // width from slot 2
    h.SetVa({7, 4});
    assert(h.Call("__stdio_common_vsprintf_p", {0, kPfBuf, 64, kPfFmt + 0x400, 0, kPfVa}) == 6 && h.BufA() == "   7|7");
    h.PutA(kPfFmt + 0x500, "%0$d");
    assert(h.Call("__stdio_common_vsprintf_p", {0, kPfBuf, 64, kPfFmt + 0x500, 0, kPfVa}) == -1);
    assert(h.Call("__stdio_common_vsprintf_p", {0, kPfBuf, 3, kPfFmt, 0, kPfVa}) == -1 && h.Errno() == 34);

    // ---- wide family (counts in wchar_t units) ----
    h.SetVa({12345});
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf", {kStd, 0, 0, kPfFmt + 0x100, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vswprintf", {0, kPfBuf, 100, kPfFmt + 0x100, 0, kPfVa}) == 7 && h.BufW() == W16("n=12345"));
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf", {kTerm, kPfBuf, 7, kPfFmt + 0x100, 0, kPfVa}) == 7);
    assert(h.BufByte(12) == '5' && h.BufByte(14) == 0xCD);                      // 7 units = 14 bytes, no NUL
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf", {kTerm, kPfBuf, 3, kPfFmt + 0x100, 0, kPfVa}) == -1);
    assert(h.BufByte(4) == '1' && h.BufByte(6) == 0xCD);
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf", {kStd, kPfBuf, 4, kPfFmt + 0x100, 0, kPfVa}) == 7 && h.BufW() == W16("n=1"));
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf_s", {0, kPfBuf, 8, kPfFmt + 0x100, 0, kPfVa}) == 7 && h.BufW() == W16("n=12345"));
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vswprintf_s", {0, kPfBuf, 7, kPfFmt + 0x100, 0, kPfVa}) == -1 && h.BufByte(0) == 0 && h.BufByte(1) == 0 && h.BufByte(2) == 0xCD);
    assert(h.Errno() == 34);
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnwprintf_s", {0, kPfBuf, 5, kTrunc, kPfFmt + 0x100, 0, kPfVa}) == -1 && h.BufW() == W16("n=12"));
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnwprintf_s", {0, kPfBuf, 20, 4, kPfFmt + 0x100, 0, kPfVa}) == -1 && h.BufW() == W16("n=12"));
    h.FillBuf(0xCD);
    assert(h.Call("__stdio_common_vsnwprintf_s", {0, kPfBuf, 20, 20, kPfFmt + 0x100, 0, kPfVa}) == 7 && h.BufW() == W16("n=12345"));
    h.PutW(kPfFmt + 0x600, W16("%2$ls-%1$d"));
    h.PutW(kPfStr + 0x100, W16("wide"));
    h.SetVa({9, kPfStr + 0x100});
    assert(h.Call("__stdio_common_vswprintf_p", {macky::kCrtPrintfLegacyWide, kPfBuf, 64, kPfFmt + 0x600, 0, kPfVa}) == 6 && h.BufW() == W16("wide-9"));

    // ---- fprintf family: stream written to the host stderr, returns the length; NULL stream -> -1 ----
    h.SetVa({12345});
    assert(h.Call("__stdio_common_vfprintf", {0, 0x1000, kPfFmt, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vfprintf_s", {0, 0x1000, kPfFmt, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vfwprintf", {0, 0x1000, kPfFmt + 0x100, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vfwprintf_s", {0, 0x1000, kPfFmt + 0x100, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vfwprintf_p", {0, 0x1000, kPfFmt + 0x100, 0, kPfVa}) == 7);
    assert(h.Call("__stdio_common_vfprintf", {0, 0, kPfFmt, 0, kPfVa}) == -1 && h.Errno() == 22);
    assert(h.Call("__stdio_common_vfprintf", {0, 0x1000, kPfFmt + 0x200, 0, kPfVa}) == -1);
    std::cout << "[x64_hybrid] UCRT __stdio_common_v*printf* family (return values, truncation, errno, positional) OK" << std::endl;
}

// Export lookup through the guest-visible directory of a loader module.
uint64_t FindExport(X64HybridExecutor& ex, uint64_t base, const std::string& name) {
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
}

// Guest names -> host files (x64_paths: one translation for Win32 and NT names), the ntdll Rtl path
// helpers and the NT file syscalls over a temporary host folder mapped at C:\Game.
void TestNtFileIo() {
    using E = X64HybridExecutor;
    using L = macky::GuestFileLookup;
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("macky_ntfile_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "Game" / "data");
    std::string content;
    for (int i = 0; i < 100; ++i) content.push_back(static_cast<char>('A' + i % 26));
    {
        std::FILE* f = std::fopen((root / "Game" / "data" / "f.bin").string().c_str(), "wb");
        assert(f && std::fwrite(content.data(), 1, content.size(), f) == content.size());
        std::fclose(f);
    }
    const std::string host_file = (root / "Game" / "data" / "f.bin").string();

    // 1. RtlDosPathNameToNtPathName_U conversions (cwd C:\Game).
    {
        const std::string cwd = "C:\\Game";
        struct Row { const char* dos; const char* nt; size_t part; };
        const size_t npos = std::string::npos;
        const Row rows[] = {
            {"C:\\x\\y.txt", "\\??\\C:\\x\\y.txt", 9},
            {"C:/x/./z/../y.txt", "\\??\\C:\\x\\y.txt", 9},
            {"data\\f.bin", "\\??\\C:\\Game\\data\\f.bin", 17},
            {"\\root.txt", "\\??\\C:\\root.txt", 7},
            {"C:rel", "\\??\\C:\\Game\\rel", 12},
            {"D:rel", "\\??\\D:\\rel", 7},
            {"C:\\dir\\", "\\??\\C:\\dir\\", npos},
            {"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume3\\x", "\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\x", 38},
            {"\\\\.\\C:\\a\\..\\b", "\\??\\C:\\b", 7},
            {"\\\\?\\C:\\a\\..\\b", "\\??\\C:\\a\\..\\b", 12},
            {"\\??\\C:\\x", "\\??\\C:\\x", 7},
            {"\\\\srv\\share\\f", "\\??\\UNC\\srv\\share\\f", 18},
        };
        for (const Row& r : rows) {
            std::string nt;
            size_t part = 0;
            assert(macky::DosPathToNtPath(cwd, r.dos, nt, &part));
            if (nt != r.nt || part != r.part) std::printf("  %s -> %s (%zu)\n", r.dos, nt.c_str(), part);
            assert(nt == r.nt && part == r.part);
        }
        std::string nt;
        assert(!macky::DosPathToNtPath(cwd, "", nt));
        // UTF-16 <-> UTF-8 keep every code unit (non-ASCII names, surrogate pairs).
        const std::u16string w = u"C:\\caf\u00e9\\\U0001F600.txt";
        assert(macky::Utf8ToUtf16(macky::Utf16ToUtf8(w)) == w);
    }

    // 2. NT names -> host (every NT spelling of C: reaches the same file).
    {
        macky::GuestPathMap map;
        map.prefixes.emplace_back("C:\\Game", (root / "Game").string());
        struct Row { const char* nt; L::Status status; };
        const Row rows[] = {
            {"\\??\\C:\\Game\\data\\f.bin", L::Found},
            {"\\DosDevices\\C:\\Game\\data\\f.bin", L::Found},
            {"\\GLOBAL??\\c:\\game\\DATA\\f.bin", L::Found},
            {"\\Device\\HarddiskVolume3\\Game\\data\\f.bin", L::Found},
            {"\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin", L::Found},
            {"\\??\\C:\\Game\\data", L::Found},
            {"\\??\\C:\\Game\\data\\missing.bin", L::NameNotFound},
            {"\\??\\C:\\Game\\nodir\\f.bin", L::PathNotFound},
            {"\\??\\C:\\Game\\data\\f.bin\\x", L::PathNotFound},
            {"\\??\\Q:\\x", L::PathNotFound},
            {"\\??\\C:\\Game\\data\\..\\data\\f.bin", L::NameInvalid},
            {"\\??\\C:\\Game\\data/f.bin", L::NameInvalid},
            {"relative\\f.bin", L::PathSyntaxBad},
            {"\\??\\UNC\\srv\\share\\f", L::NotModelled},
            {"\\Device\\HarddiskVolume7\\x", L::NotModelled},
            // VM / hypervisor / sandbox devices a bare-metal Windows does not have: absent, not "not modelled".
            {"\\??\\GLOBALROOT\\device\\vmsmb", L::NameNotFound},
            {"\\Device\\VmSmb", L::NameNotFound},
            {"\\Device\\vmbus", L::NameNotFound},
            {"\\Device\\VBoxGuest", L::NameNotFound},
            {"\\Device\\VBoxMiniRdrDN", L::NameNotFound},
            {"\\Device\\VBoxMouse", L::NameNotFound},
            {"\\Device\\VBoxVideo", L::NameNotFound},
            {"\\Device\\HGFS", L::NameNotFound},
            {"\\Device\\vmci", L::NameNotFound},
            {"\\Device\\vmmouse", L::NameNotFound},
            {"\\Device\\VMware", L::NameNotFound},
            {"\\Device\\vmwareballoon", L::NameNotFound},
            {"\\Device\\SbieDrv", L::NameNotFound},
            {"\\Device\\QEMU0001", L::NameNotFound},
            {"\\??\\GLOBALROOT\\Device\\VBoxGuest", L::NameNotFound},
            {"\\GLOBAL??\\GLOBALROOT\\device\\vmsmb", L::NameNotFound},
            {"\\??\\VBoxMiniRdrDN", L::NameNotFound},
            {"\\??\\HGFS", L::NameNotFound},
            {"\\??\\vmci", L::NameNotFound},
            {"\\Device\\vmsmb\\pipe", L::PathNotFound},
            // Filter / debugger / cheat drivers absent on a clean Windows.
            {"\\??\\interception00", L::NameNotFound},
            {"\\??\\interception19", L::NameNotFound},
            {"\\??\\INTERCEPTION05", L::NameNotFound},
            {"\\Device\\interception00", L::NameNotFound},
            {"\\??\\GLOBALROOT\\Device\\interception01", L::NameNotFound},
            {"\\??\\interception00\\x", L::PathNotFound},
            {"\\??\\sice", L::NameNotFound},
            {"\\??\\ntice", L::NameNotFound},
            {"\\??\\siwvid", L::NameNotFound},
            {"\\??\\syser", L::NameNotFound},
            {"\\??\\SyserDbgMsg", L::NameNotFound},
            {"\\??\\trw", L::NameNotFound},
            {"\\??\\iceext", L::NameNotFound},
            {"\\??\\regmonex", L::NameNotFound},
            {"\\??\\filemon", L::NameNotFound},
            {"\\??\\ProcmonDebugLogger", L::NameNotFound},
            {"\\??\\dbgv", L::NameNotFound},
            {"\\??\\ExtremeInjector", L::NameNotFound},
            {"\\??\\dbk64", L::NameNotFound},
            {"\\??\\CEDRIVER73", L::NameNotFound},
            {"\\Device\\syser", L::NameNotFound},
            {"\\??\\interception_foo", L::NotModelled},
            {"\\??\\interception", L::NotModelled},
            {"\\??\\interception123", L::NameNotFound},
            {"\\??\\interception1x", L::NotModelled},
            // Real but unmodelled namespaces keep being detected (never silently "absent").
            {"\\Device\\vmsmbx", L::NotModelled},
            {"\\Device\\KsecDD", L::NotModelled},
            {"\\Device\\Harddisk0\\DR0", L::NotModelled},
            {"\\??\\PhysicalDrive0", L::NotModelled},
            {"\\??\\GLOBALROOT\\Device\\Null", L::NotModelled},
            {"\\Device", L::NotModelled},
            {"\\??\\C:", L::VolumeDevice},
            {"\\Device\\HarddiskVolume3", L::VolumeDevice},
            // NTFS alternate data streams: "::$DATA" is the file itself; a named stream never exists on the host.
            {"\\??\\C:\\Game\\data\\f.bin::$DATA", L::Found},
            {"\\??\\C:\\Game\\data\\f.bin::$data", L::Found},
            {"\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin::$DATA", L::Found},
            {"\\??\\C:\\Game\\data\\f.bin:1", L::NameNotFound},
            {"\\??\\C:\\Game\\data\\f.bin:Zone.Identifier", L::NameNotFound},
            {"\\??\\C:\\Game\\data\\f.bin:Zone.Identifier:$DATA", L::NameNotFound},
            {"\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin:1", L::NameNotFound},
            {"\\??\\C:\\Game\\data:1", L::NameNotFound},               // a stream of a directory
            {"\\??\\C:\\Game\\data\\missing.bin:1", L::NameNotFound},   // base missing, folder there
            {"\\??\\C:\\Game\\nodir\\f.bin:1", L::PathNotFound},
            {"\\??\\C:\\Game\\nodir\\f.bin::$DATA", L::PathNotFound},
            {"\\??\\C:\\Game\\data\\f.bin:a:$DATA:b", L::NameInvalid},    // too many colons
            {"\\??\\C:\\Game\\data\\:1", L::NameInvalid},               // no file name
            {"\\??\\C:\\Game\\data\\f.bin:1:$BOGUS", L::NotModelled},    // another attribute type
            {"\\??\\C:\\Game\\data\\f.bin:", L::NotModelled},
            {"\\??\\C:\\Game\\da:ta\\f.bin", L::NameInvalid},            // colon in a non-final component
            {"\\??\\C:\\Game\\data::$DATA", L::NotModelled},              // default stream of a directory
        };
        for (const Row& r : rows) {
            const L f = map.FromNt(r.nt);
            if (f.status != r.status) std::printf("  %s -> %d\n", r.nt, static_cast<int>(f.status));
            assert(f.status == r.status);
            if (r.status == L::Found && std::string(r.nt).find("data\\f.bin") != std::string::npos) {
                assert(fs::equivalent(f.host, host_file) && !f.IsDirectory() && (f.Attributes() & 0x20));
            }
        }
        const L a = map.FromWin32("C:\\", "\\\\.\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin");
        const L b = map.FromWin32("C:\\Game", "data\\f.bin");
        assert(a.status == L::Found && b.status == L::Found && a.host == b.host && a.dos == b.dos);
        assert(map.FromWin32("C:\\", "C:\\Game\\data\\").IsDirectory());
    }

    // 3. Through the guest: Rtl helpers (ntdll exports) and the file syscalls (stub and import).
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", (root / "Game").string());
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    // Flushes the loader's export tables; no step limit, so the CallGuest calls below have none either.
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    for (const char* f : {"RtlDosPathNameToNtPathName_U", "RtlDosPathNameToNtPathName_U_WithStatus", "RtlFreeUnicodeString",
                          "RtlInitUnicodeString", "NtReadFile", "ZwOpenFile"}) {
        assert(FindExport(ex, ntdll, f) != 0);
    }
    assert(E::SyscallNumber("NtOpenFile") == 0x34 && E::SyscallNumber("NtReadFile") == 0x35);
    assert(E::SyscallNumber("NtCreateFile") == 4 && E::SyscallNumber("NtQueryInformationFile") == 0x14);

    const uint64_t kUstr = kData, kOa = kData + 0x10, kIosb = kData + 0x40, kHandle = kData + 0x50, kOffset = kData + 0x58,
                   kInfo = kData + 0x60, kPart = kData + 0xA0, kWide = kData + 0x100, kBuf = kData + 0x400;
    auto put_w = [&](uint64_t va, const std::string& s) {
        std::u16string w = macky::Utf8ToUtf16(s);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), 2 * w.size()));
    };
    auto read_ustr = [&](uint64_t us) {
        uint16_t len = 0;
        uint64_t buf = 0;
        ex.ReadMem(us, &len, 2);
        ex.ReadU64(us + 8, buf);
        std::u16string w(len / 2, u'\0');
        if (len) ex.ReadMem(buf, &w[0], len);
        return macky::Utf16ToUtf8(w);
    };
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        return ex.CallGuest(ex.AddImportTrampoline("ntdll.dll", fn), args);
    };

    // RtlDosPathNameToNtPathName_U: heap Buffer (NUL-terminated), FilePart, RtlFreeUnicodeString.
    put_w(kWide, "C:\\Game\\data\\f.bin");
    assert(call("RtlDosPathNameToNtPathName_U", {kWide, kUstr, kPart, 0}) == 1);
    assert(read_ustr(kUstr) == "\\??\\C:\\Game\\data\\f.bin");
    uint64_t buf = 0, part = 0;
    uint16_t len = 0, max = 0, term = 1;
    assert(ex.ReadU64(kUstr + 8, buf) && ex.ReadMem(kUstr, &len, 2) && ex.ReadMem(kUstr + 2, &max, 2));
    assert(max == len + 2 && ex.ReadMem(buf + len, &term, 2) && term == 0 && ex.HeapSize(buf) != ~0ull);
    assert(ex.ReadU64(kPart, part) && part == buf + 2 * std::string("\\??\\C:\\Game\\data\\").size());
    call("RtlFreeUnicodeString", {kUstr});
    uint64_t zero = 1;
    assert(ex.ReadU64(kUstr, zero) && zero == 0 && ex.ReadU64(kUstr + 8, zero) && zero == 0 && ex.HeapSize(buf) == ~0ull);
    put_w(kWide, "\\\\.\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin");
    assert(call("RtlDosPathNameToNtPathName_U_WithStatus", {kWide, kUstr, 0, 0}) == 0);
    assert(read_ustr(kUstr) == "\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin");
    put_w(kWide, "");
    assert(call("RtlDosPathNameToNtPathName_U", {kWide, kInfo, 0, 0}) == 0);
    assert(static_cast<uint32_t>(call("RtlDosPathNameToNtPathName_U_WithStatus", {kWide, kInfo, 0, 0})) == 0xC0000033);
    put_w(kWide, "abc");
    call("RtlInitUnicodeString", {kInfo, kWide});
    assert(ex.ReadMem(kInfo, &len, 2) && ex.ReadMem(kInfo + 2, &max, 2) && len == 6 && max == 8);
    assert(ex.ReadU64(kInfo + 8, buf) && buf == kWide);

    // NtCreateFile / NtOpenFile on an NT name. via_stub: SYSCALL through ntdll's stub; otherwise the
    // ntdll import (ZwXxx).
    auto set_name = [&](const std::string& nt) {
        const std::u16string w = macky::Utf8ToUtf16(nt);
        assert(ex.WriteMem(kWide, w.data(), 2 * w.size()));
        const uint16_t l = static_cast<uint16_t>(2 * w.size()), m = l;
        ex.WriteMem(kUstr, &l, 2);
        ex.WriteMem(kUstr + 2, &m, 2);
        ex.WriteU64(kUstr + 8, kWide);
        uint8_t oa[0x30] = {};
        const uint32_t oa_len = 0x30, attrs = 0x40; // OBJ_CASE_INSENSITIVE
        std::memcpy(oa, &oa_len, 4);
        const uint64_t name = kUstr;
        std::memcpy(oa + 0x10, &name, 8);
        std::memcpy(oa + 0x18, &attrs, 4);
        ex.WriteMem(kOa, oa, sizeof(oa));
    };
    auto sys = [&](bool via_stub, const char* nt_name, std::initializer_list<uint64_t> args) {
        const std::string n = nt_name;
        const uint64_t target = via_stub ? ex.SyscallStub(n) : ex.AddImportTrampoline("ntdll.dll", "Zw" + n.substr(2));
        return static_cast<uint32_t>(ex.CallGuest(target, args));
    };
    constexpr uint64_t kRead = 0x80100080; // GENERIC_READ | SYNCHRONIZE | FILE_READ_ATTRIBUTES
    constexpr uint64_t kSyncFile = 0x60;   // FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE
    auto create = [&](bool via_stub, const std::string& nt, uint64_t access, uint64_t disposition, uint64_t options) {
        set_name(nt);
        ex.WriteU64(kHandle, 0);
        return sys(via_stub, "NtCreateFile", {kHandle, access, kOa, kIosb, 0, 0x80, 1, disposition, options, 0, 0});
    };
    auto handle = [&] { uint64_t h = 0; ex.ReadU64(kHandle, h); return h; };
    auto iosb = [&](uint32_t& st, uint64_t& info) { ex.ReadU32(kIosb, st); ex.ReadU64(kIosb + 8, info); };
    auto read = [&](bool via_stub, uint64_t h, uint32_t n, uint64_t off_p) {
        return sys(via_stub, "NtReadFile", {h, 0, 0, 0, kIosb, kBuf, n, off_p, 0});
    };
    auto buf_str = [&](size_t n) { std::string s(n, '\0'); ex.ReadMem(kBuf, &s[0], n); return s; };

    for (bool via_stub : {true, false}) {
        assert(create(via_stub, "\\??\\C:\\Game\\data\\f.bin", kRead, 1, kSyncFile) == 0);
        const uint64_t h = handle();
        uint32_t st = 1;
        uint64_t info = 0;
        iosb(st, info);
        assert(h != 0 && st == 0 && info == 1); // FILE_OPENED
        // Sequential reads from the file position.
        assert(read(via_stub, h, 10, 0) == 0 && buf_str(10) == content.substr(0, 10));
        iosb(st, info);
        assert(st == 0 && info == 10);
        assert(read(via_stub, h, 10, 0) == 0 && buf_str(10) == content.substr(10, 10));
        assert(sys(via_stub, "NtQueryInformationFile", {h, kIosb, kInfo, 8, 14}) == 0); // FilePositionInformation
        uint64_t pos = 0;
        assert(ex.ReadU64(kInfo, pos) && pos == 20);
        // FileStandardInformation.
        assert(sys(via_stub, "NtQueryInformationFile", {h, kIosb, kInfo, 24, 5}) == 0);
        uint64_t alloc = 0, eof = 0;
        uint8_t is_dir = 1;
        assert(ex.ReadU64(kInfo, alloc) && ex.ReadU64(kInfo + 8, eof) && ex.ReadMem(kInfo + 21, &is_dir, 1));
        assert(alloc == 4096 && eof == content.size() && is_dir == 0);
        iosb(st, info);
        assert(info == 24);
        assert(sys(via_stub, "NtQueryInformationFile", {h, kIosb, kInfo, 8, 5}) == 0xC0000004); // INFO_LENGTH_MISMATCH
        // FileBasicInformation: FILE_ATTRIBUTE_ARCHIVE, times after 2000.
        assert(sys(via_stub, "NtQueryInformationFile", {h, kIosb, kInfo, 40, 4}) == 0);
        uint32_t attr = 0;
        uint64_t write_time = 0;
        assert(ex.ReadU32(kInfo + 32, attr) && (attr & 0x30) == 0x20);
        assert(ex.ReadU64(kInfo + 16, write_time) && write_time > 125911584000000000ull);
        // ByteOffset: a partial read at the end, then STATUS_END_OF_FILE.
        assert(ex.WriteU64(kOffset, content.size() - 4));
        assert(read(via_stub, h, 10, kOffset) == 0 && buf_str(4) == content.substr(content.size() - 4));
        iosb(st, info);
        assert(info == 4);
        assert(read(via_stub, h, 10, 0) == 0xC0000011); // at the end: STATUS_END_OF_FILE
        iosb(st, info);
        assert(st == 0xC0000011 && info == 0);
        // NtSetInformationFile(FilePositionInformation), FILE_USE_FILE_POINTER_POSITION.
        assert(ex.WriteU64(kInfo, 5) && sys(via_stub, "NtSetInformationFile", {h, kIosb, kInfo, 8, 14}) == 0);
        assert(ex.WriteU64(kOffset, 0xFFFFFFFFFFFFFFFEull));
        assert(read(via_stub, h, 3, kOffset) == 0 && buf_str(3) == content.substr(5, 3));
        assert(sys(via_stub, "NtClose", {h}) == 0);
        assert(sys(via_stub, "NtClose", {h}) == 0xC0000008); // STATUS_INVALID_HANDLE
    }

    // The same file through GLOBALROOT and through C:\ (NtOpenFile), and CloseHandle on an NT handle.
    assert(create(false, "\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin", kRead, 1, kSyncFile) == 0);
    const uint64_t h_global = handle();
    assert(read(true, h_global, 100, 0) == 0 && buf_str(100) == content);
    set_name("\\??\\C:\\Game\\data\\f.bin");
    assert(sys(true, "NtOpenFile", {kHandle, kRead, kOa, kIosb, 1, kSyncFile}) == 0);
    const uint64_t h_dos = handle();
    assert(h_dos != h_global && read(false, h_dos, 100, 0) == 0 && buf_str(100) == content);
    assert(ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "CloseHandle"), {h_global}) == 1);
    assert(sys(true, "NtClose", {h_global}) == 0xC0000008);

    // A read-only file-backed section (CreateFileMapping + MapViewOfFile), as AoMRT maps athens.dat.
    {
        assert(sys(true, "NtCreateSection", {kHandle, 0xF001F, 0, 0, 0x04, 0x8000000, h_dos}) == 0xC0000022); // PAGE_READWRITE
        assert(sys(true, "NtCreateSection", {kHandle, 0xF001F, 0, 0, 0x02, 0x8000000, h_dos}) == 0);          // PAGE_READONLY
        const uint64_t sec = handle();
        assert(ex.WriteU64(kInfo, 0) && ex.WriteU64(kInfo + 8, 0));
        assert(sys(true, "NtMapViewOfSection", {sec, ~0ull, kInfo, 0, 0, 0, kInfo + 8, 2, 0, 0x02}) == 0);
        uint64_t view = 0;
        assert(ex.ReadU64(kInfo, view) && view != 0);
        std::string mapped(content.size(), '\0');
        assert(ex.ReadMem(view, &mapped[0], mapped.size()) && mapped == content);
        assert(sys(true, "NtUnmapViewOfSection", {~0ull, view}) == 0 && sys(true, "NtClose", {sec}) == 0);
    }
    assert(sys(true, "NtClose", {h_dos}) == 0);

    // NTSTATUS of the error cases.
    assert(create(true, "\\??\\C:\\Game\\data\\missing.bin", kRead, 1, kSyncFile) == 0xC0000034);  // OBJECT_NAME_NOT_FOUND
    assert(create(true, "\\??\\C:\\Game\\nodir\\f.bin", kRead, 1, kSyncFile) == 0xC000003A);       // OBJECT_PATH_NOT_FOUND
    assert(create(true, "\\??\\C:\\Game\\data\\..\\data\\f.bin", kRead, 1, kSyncFile) == 0xC0000033); // OBJECT_NAME_INVALID
    assert(create(true, "Game\\data\\f.bin", kRead, 1, kSyncFile) == 0xC000003B);                  // OBJECT_PATH_SYNTAX_BAD
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", 0x40100000, 1, kSyncFile) == 0xC0000022);   // GENERIC_WRITE: ACCESS_DENIED
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", kRead, 5, kSyncFile) == 0xC0000022);        // FILE_OVERWRITE_IF
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", kRead, 2, kSyncFile) == 0xC0000035);        // FILE_CREATE: NAME_COLLISION
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", kRead, 1, 0x21) == 0xC0000103);             // DIRECTORY_FILE: NOT_A_DIRECTORY
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin\\", kRead, 1, kSyncFile) == 0xC0000033);      // "file\" names no file
    assert(create(true, "\\??\\C:\\Game\\data", kRead, 1, kSyncFile) == 0xC00000BA);               // FILE_IS_A_DIRECTORY
    assert(create(true, "\\??\\C:\\Game\\data", kRead, 1, 0x21) == 0);                             // a directory handle
    const uint64_t h_dir = handle();
    assert(read(true, h_dir, 4, 0) == 0xC0000010); // INVALID_DEVICE_REQUEST
    assert(sys(true, "NtClose", {h_dir}) == 0);
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", 0x100080, 1, kSyncFile) == 0); // FILE_READ_ATTRIBUTES only
    const uint64_t h_attr = handle();
    assert(read(true, h_attr, 4, 0) == 0xC0000022 && sys(true, "NtClose", {h_attr}) == 0);
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", kRead, 1, 0x40) == 0); // asynchronous handle
    const uint64_t h_async = handle();
    assert(read(true, h_async, 4, 0) == 0xC000000D); // no ByteOffset: INVALID_PARAMETER
    assert(ex.WriteU64(kOffset, 2) && read(true, h_async, 4, kOffset) == 0 && buf_str(4) == content.substr(2, 4));
    assert(sys(true, "NtClose", {h_async}) == 0);
    const uint64_t event = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "CreateEventW"), {0, 1, 0, 0});
    assert(event != 0 && read(true, event, 4, 0) == 0xC0000024); // OBJECT_TYPE_MISMATCH
    assert(read(true, 0x7770, 4, 0) == 0xC0000008);               // INVALID_HANDLE

    // Win32 GetFileAttributesW resolves \\.\GLOBALROOT names like C:\ ones.
    put_w(kWide, "\\\\.\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\data\\f.bin");
    const uint64_t gfa = ex.AddImportTrampoline("kernel32.dll", "GetFileAttributesW");
    const uint64_t attr_global = ex.CallGuest(gfa, {kWide});
    put_w(kWide, "C:\\Game\\data\\f.bin");
    assert(attr_global == ex.CallGuest(gfa, {kWide}) && (attr_global & 0x20));
    put_w(kWide, "C:\\Game\\data\\nope.bin");
    assert(ex.CallGuest(gfa, {kWide}) == 0xFFFFFFFFull);
    assert(!ex.GuestCallFailed());

    // A class the emulation does not model stops instead of answering.
    assert(create(true, "\\??\\C:\\Game\\data\\f.bin", kRead, 1, kSyncFile) == 0);
    sys(true, "NtQueryInformationFile", {handle(), kIosb, kInfo, 64, 9}); // FileNameInformation
    assert(ex.GuestCallFailed());

    fs::remove_all(root);
    std::cout << "[x64_hybrid] NT file I/O (path table, Rtl*PathName, NtCreateFile/NtReadFile/NtQueryInformationFile, "
                 "GLOBALROOT, NTSTATUS) OK" << std::endl;
}


// ---- GetCurrentDirectory / SetCurrentDirectory (W and A) and the relative names resolved against them ----
void TestCurrentDirectory() {
    using E = X64HybridExecutor;
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("macky_curdir_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "Game" / "data" / "sub");
    fs::create_directories(root / "Game" / "other");
    for (const char* rel : {"data/f.bin", "other/g.bin"}) {
        std::FILE* f = std::fopen((root / "Game" / rel).string().c_str(), "wb");
        assert(f && std::fwrite("x", 1, 1, f) == 1);
        std::fclose(f);
    }
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", (root / "Game").string());
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    const uint64_t kWide = kData + 0x100, kOut = kData + 0x800;
    auto put_w = [&](const std::string& s) {
        std::u16string w = macky::Utf8ToUtf16(s);
        w.push_back(0);
        assert(ex.WriteMem(kWide, w.data(), 2 * w.size()));
    };
    auto put_a = [&](const std::string& s) { assert(ex.WriteMem(kWide, s.c_str(), s.size() + 1)); };
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) {
        return ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
    };
    auto last_error = [&]() { return static_cast<uint32_t>(k32("GetLastError", {})); };
    auto cwd_w = [&]() {
        const uint64_t n = k32("GetCurrentDirectoryW", {512, kOut});
        std::u16string w(n, u'\0');
        assert(n && ex.ReadMem(kOut, &w[0], 2 * n));
        return macky::Utf16ToUtf8(w);
    };
    auto cwd_a = [&]() {
        const uint64_t n = k32("GetCurrentDirectoryA", {512, kOut});
        std::string a(n, '\0');
        assert(n && ex.ReadMem(kOut, &a[0], n));
        return a;
    };
    auto set_w = [&](const std::string& p) { put_w(p); return static_cast<uint32_t>(k32("SetCurrentDirectoryW", {kWide})); };
    auto set_a = [&](const std::string& p) { put_a(p); return static_cast<uint32_t>(k32("SetCurrentDirectoryA", {kWide})); };
    auto attrs_w = [&](const std::string& p) { put_w(p); return static_cast<uint32_t>(k32("GetFileAttributesW", {kWide})); };
    auto open_w = [&](const std::string& p) {
        put_w(p);
        const uint64_t h = k32("CreateFileW", {kWide, 0x80000000ull, 1, 0, 3, 0x80, 0});
        if (h != ~0ull) k32("CloseHandle", {h});
        return h != ~0ull;
    };

    // Starts in the executable's folder.
    assert(cwd_w() == "C:\\Game" && cwd_a() == "C:\\Game");
    assert(attrs_w("data\\f.bin") != 0xFFFFFFFFu && attrs_w("g.bin") == 0xFFFFFFFFu);

    // Absolute, W: the new directory is what both Get variants report and what relative names resolve against.
    assert(set_w("C:\\Game\\data") == 1 && cwd_w() == "C:\\Game\\data" && cwd_a() == "C:\\Game\\data");
    assert(attrs_w("f.bin") != 0xFFFFFFFFu && open_w("f.bin") && !open_w("g.bin"));
    assert(attrs_w("data\\f.bin") == 0xFFFFFFFFu);

    // Relative with "." and "..", forward slashes, trailing separator and mixed case collapse to one name.
    assert(set_w("..\\other\\.\\") == 1 && cwd_w() == "C:\\Game\\other");
    assert(open_w("g.bin") && !open_w("f.bin"));
    assert(set_w("../data/sub/..") == 1 && cwd_w() == "C:\\Game\\data");
    assert(set_w("sub") == 1 && cwd_w() == "C:\\Game\\data\\sub" && cwd_a() == "C:\\Game\\data\\sub");
    assert(open_w("..\\f.bin") && open_w("C:\\Game\\data\\f.bin"));

    // A variant: absolute, then relative.
    assert(set_a("C:\\Game") == 1 && cwd_a() == "C:\\Game" && cwd_w() == "C:\\Game");
    assert(set_a("other") == 1 && cwd_w() == "C:\\Game\\other" && open_w("g.bin"));
    // Root: drive path without a trailing backslash is not added except for "C:\".
    assert(set_w("\\Game\\data") == 1 && cwd_w() == "C:\\Game\\data"); // rooted: current drive

    // GetCurrentDirectory sizing follows the new directory (length + NUL when too small).
    assert(k32("GetCurrentDirectoryW", {4, kOut}) == std::string("C:\\Game\\data").size() + 1);
    assert(k32("GetCurrentDirectoryA", {4, kOut}) == std::string("C:\\Game\\data").size() + 1);

    // Errors leave the directory untouched.
    const std::string keep = cwd_w();
    assert(k32("SetCurrentDirectoryW", {0}) == 0 && last_error() == 123);
    assert(k32("SetCurrentDirectoryA", {0}) == 0 && last_error() == 123);
    assert(set_w("") == 0 && last_error() == 3 && set_a("") == 0 && last_error() == 3);
    assert(set_w("missing") == 0 && last_error() == 2);                      // folder holding it exists
    assert(set_w("C:\\Game\\data\\missing") == 0 && last_error() == 2);
    assert(set_a("C:\\Game\\nodir\\deeper") == 0 && last_error() == 3);       // a folder on the way is missing
    assert(set_w("f.bin") == 0 && last_error() == 267);                      // a file: ERROR_DIRECTORY
    assert(set_a("C:\\Game\\data\\f.bin") == 0 && last_error() == 267);
    assert(set_w("C:\\Game\\data\\f.bin\\") == 0 && last_error() != 0);      // "file\" names no directory
    assert(set_w("Z:\\anything") == 0 && last_error() == 3);                 // no such drive
    assert(cwd_w() == keep && !ex.GuestCallFailed());

    fs::remove_all(root);
    std::cout << "[x64_hybrid] Get/SetCurrentDirectory (W and A): absolute, relative with .., relative files after the change, errors OK"
              << std::endl;
}

// ---- DeleteFile / RemoveDirectory / CreateDirectory / MoveFile[Ex] / CopyFile (x64_files.cpp) ----
// An isolated temp tree: C:\Game\ (the "install directory", read-only: never writable) and C:\Scratch\ (listed in
// writable_prefixes). Windows error codes, existence errors before access errors, and the install directory untouched.
void TestFileOps() {
    using E = X64HybridExecutor;
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("macky_fileops_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "Game" / "data");
    fs::create_directories(root / "Scratch");
    fs::create_directories(root / "Outside"); // mapped nowhere writable
    auto write = [](const fs::path& p, const std::string& c) {
        std::FILE* f = std::fopen(p.string().c_str(), "wb");
        assert(f && std::fwrite(c.data(), 1, c.size(), f) == c.size());
        std::fclose(f);
    };
    auto slurp = [](const fs::path& p) {
        std::string s;
        std::FILE* f = std::fopen(p.string().c_str(), "rb");
        if (!f) return std::string("<missing>");
        char b[256];
        size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
        std::fclose(f);
        return s;
    };
    write(root / "Game" / "data" / "f.bin", "install-data");
    write(root / "Outside" / "o.txt", "outside");
    macky::GuestPathMap map;
    map.prefixes.emplace_back("C:\\Game", (root / "Game").string());
    map.prefixes.emplace_back("C:\\Scratch", (root / "Scratch").string());
    map.prefixes.emplace_back("C:\\Outside", (root / "Outside").string());
    const std::vector<std::string> writable = {"C:\\Scratch"};
    const std::string cwd = "C:\\Game";
    using namespace macky;
    auto del = [&](const std::string& n) { return GuestDeleteFile(map, writable, cwd, n); };
    auto rmd = [&](const std::string& n) { return GuestRemoveDirectory(map, writable, cwd, n); };
    auto mkd = [&](const std::string& n) { return GuestCreateDirectory(map, writable, cwd, n); };
    auto mv = [&](const std::string& a, const std::string& b, uint32_t fl) { return GuestMoveFile(map, writable, cwd, a, b, true, fl); };
    auto cp = [&](const std::string& a, const std::string& b, bool fail) { return GuestCopyFile(map, writable, cwd, a, b, fail); };

    // CreateDirectory: writable only; existing -> 183; missing parent -> 3; install dir / unmapped-writable -> 5, nothing created.
    assert(mkd("C:\\Scratch\\d1") == 0 && fs::is_directory(root / "Scratch" / "d1"));
    assert(mkd("C:\\Scratch\\d1") == 183 && mkd("C:\\Scratch\\d1\\") == 183);
    assert(mkd("C:\\Scratch\\nope\\d2") == 3);
    assert(mkd("C:\\Game\\newdir") == 5 && !fs::exists(root / "Game" / "newdir"));
    assert(mkd("C:\\Outside\\newdir") == 5 && !fs::exists(root / "Outside" / "newdir"));
    assert(mkd("C:\\Game\\data") == 183);
    assert(mkd("C:\\Scratch\\a|b") == 123 && mkd("C:\\Scratch\\..\\Game\\esc") == 5 && !fs::exists(root / "Game" / "esc"));
    assert(mkd("C:\\Scratch") == 183); // the prefix itself exists

    // DeleteFile on a writable file; missing -> 2; missing folder -> 3; directory -> 5; "file\" -> 123.
    write(root / "Scratch" / "t.tmp", "temp");
    assert(del("C:\\Scratch\\t.tmp") == 0 && !fs::exists(root / "Scratch" / "t.tmp"));
    assert(del("C:\\Scratch\\t.tmp") == 2 && del("C:\\Scratch\\nodir\\t.tmp") == 3);
    assert(del("C:\\Scratch\\d1") == 5 && fs::is_directory(root / "Scratch" / "d1"));
    write(root / "Scratch" / "t2.tmp", "x");
    assert(del("C:\\Scratch\\t2.tmp\\") == 123 && fs::exists(root / "Scratch" / "t2.tmp"));
    assert(del("data\\missing.bin") == 2 && del("zzz\\f.bin") == 3); // relative to C:\Game
    // Read-only attribute: refused, the file stays.
    ::chmod((root / "Scratch" / "t2.tmp").c_str(), 0444);
    assert(del("C:\\Scratch\\t2.tmp") == 5 && fs::exists(root / "Scratch" / "t2.tmp"));
    ::chmod((root / "Scratch" / "t2.tmp").c_str(), 0644);
    assert(del("C:\\Scratch\\t2.tmp") == 0);
    // The install directory (and any non-writable mapping) is never touched.
    assert(del("C:\\Game\\data\\f.bin") == 5 && del("data\\f.bin") == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data");
    assert(del("C:\\Outside\\o.txt") == 5 && slurp(root / "Outside" / "o.txt") == "outside");
    assert(del("C:\\Scratch\\..\\Game\\data\\f.bin") == 5 && fs::exists(root / "Game" / "data" / "f.bin"));
    // A symlink inside Scratch pointing into the install directory cannot be used to escape (parent resolves outside).
    fs::create_directory_symlink(root / "Game" / "data", root / "Scratch" / "link");
    assert(del("C:\\Scratch\\link\\f.bin") == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data");
    assert(mkd("C:\\Scratch\\link\\x") == 5 && !fs::exists(root / "Game" / "data" / "x"));
    assert(cp("C:\\Outside\\o.txt", "C:\\Scratch\\link\\o.txt", false) == 5 && !fs::exists(root / "Game" / "data" / "o.txt"));
    fs::remove(root / "Scratch" / "link");

    // RemoveDirectory: file -> 267, missing -> 2/3, not empty -> 145, empty -> ok; install dir -> 5.
    write(root / "Scratch" / "d1" / "in.txt", "in");
    assert(rmd("C:\\Scratch\\d1\\in.txt") == 267 && fs::exists(root / "Scratch" / "d1" / "in.txt"));
    assert(rmd("C:\\Scratch\\d1") == 145 && fs::is_directory(root / "Scratch" / "d1"));
    assert(del("C:\\Scratch\\d1\\in.txt") == 0 && rmd("C:\\Scratch\\d1") == 0 && !fs::exists(root / "Scratch" / "d1"));
    assert(rmd("C:\\Scratch\\d1") == 2 && rmd("C:\\Scratch\\a\\b") == 3);
    assert(rmd("C:\\Game\\data") == 5 && fs::is_directory(root / "Game" / "data"));
    assert(rmd("C:\\Scratch") == 5 && fs::is_directory(root / "Scratch")); // the prefix itself is not removable
    assert(rmd("C:\\Game\\data\\f.bin") == 267);

    // CopyFile: from the install dir into Scratch; failIfExists -> 80; overwrite; same file -> 32; dir source -> 5.
    assert(cp("C:\\Game\\data\\f.bin", "C:\\Scratch\\c.bin", true) == 0 && slurp(root / "Scratch" / "c.bin") == "install-data");
    assert(cp("C:\\Game\\data\\f.bin", "C:\\Scratch\\c.bin", true) == 80);
    write(root / "Scratch" / "c.bin", "old");
    assert(cp("C:\\Game\\data\\f.bin", "C:\\Scratch\\c.bin", false) == 0 && slurp(root / "Scratch" / "c.bin") == "install-data");
    assert(cp("C:\\Scratch\\c.bin", "C:\\Scratch\\c.bin", false) == 32);
    assert(cp("C:\\Game\\data", "C:\\Scratch\\c2.bin", false) == 5);
    assert(cp("C:\\Scratch\\nope.bin", "C:\\Scratch\\c2.bin", false) == 2 && cp("C:\\Scratch\\nd\\a", "C:\\Scratch\\c2.bin", false) == 3);
    assert(cp("C:\\Scratch\\c.bin", "C:\\Scratch\\nd\\c2.bin", false) == 3);
    assert(cp("C:\\Scratch\\c.bin", "C:\\Scratch", false) == 5); // destination is a directory
    assert(cp("C:\\Scratch\\c.bin", "C:\\Game\\data\\new.bin", false) == 5 && !fs::exists(root / "Game" / "data" / "new.bin"));
    assert(cp("C:\\Scratch\\c.bin", "C:\\Game\\data\\f.bin", false) == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data");

    // MoveFile / MoveFileEx.
    write(root / "Scratch" / "m1.txt", "m1");
    write(root / "Scratch" / "m2.txt", "m2");
    assert(mv("C:\\Scratch\\m1.txt", "C:\\Scratch\\m1b.txt", 0) == 0 && !fs::exists(root / "Scratch" / "m1.txt") && slurp(root / "Scratch" / "m1b.txt") == "m1");
    assert(mv("C:\\Scratch\\m1b.txt", "C:\\Scratch\\m2.txt", 0) == 183 && slurp(root / "Scratch" / "m2.txt") == "m2"); // no replace
    assert(mv("C:\\Scratch\\m1b.txt", "C:\\Scratch\\m2.txt", kMoveReplaceExisting) == 0 && slurp(root / "Scratch" / "m2.txt") == "m1" &&
           !fs::exists(root / "Scratch" / "m1b.txt"));
    assert(mv("C:\\Scratch\\gone.txt", "C:\\Scratch\\x.txt", 0) == 2 && mv("C:\\Scratch\\nd\\gone.txt", "C:\\Scratch\\x.txt", 0) == 3);
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Scratch\\nd\\x.txt", 0) == 3 && fs::exists(root / "Scratch" / "m2.txt"));
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Scratch\\m2.txt", 0) == 0 && fs::exists(root / "Scratch" / "m2.txt")); // same name: no-op
    fs::create_directories(root / "Scratch" / "dd");
    assert(mv("C:\\Scratch\\dd", "C:\\Scratch\\dd2", 0) == 0 && fs::is_directory(root / "Scratch" / "dd2")); // directories move
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Scratch\\dd2", kMoveReplaceExisting) == 5); // never replaces a directory
    assert(mv("C:\\Scratch\\dd2", "C:\\Scratch\\dd3", kMoveDelayUntilReboot) == 5);  // needs elevation
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Scratch\\z.txt", 0x100) == 87);            // unknown flag
    assert(GuestMoveFile(map, writable, cwd, "C:\\Scratch\\m2.txt", "", false, 0) == 87);
    // Moving out of / into the install directory is refused and changes nothing.
    assert(mv("C:\\Game\\data\\f.bin", "C:\\Scratch\\stolen.bin", 0) == 5 && fs::exists(root / "Game" / "data" / "f.bin") && !fs::exists(root / "Scratch" / "stolen.bin"));
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Game\\data\\f.bin", kMoveReplaceExisting) == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data" && fs::exists(root / "Scratch" / "m2.txt"));
    assert(mv("C:\\Scratch\\m2.txt", "C:\\Game\\data\\n.bin", 0) == 5 && !fs::exists(root / "Game" / "data" / "n.bin"));
    assert(mv("C:\\Game\\data", "C:\\Scratch\\datax", 0) == 5 && fs::is_directory(root / "Game" / "data"));
    assert(mv("C:\\Outside\\o.txt", "C:\\Scratch\\o.txt", 0) == 5 && slurp(root / "Outside" / "o.txt") == "outside");

    // The same functions through the kernel32 / kernelbase shims (W and A), as a guest calls them.
    {
        E ex;
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        cfg.path_map = map.prefixes;
        cfg.writable_prefixes = writable;
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        const uint64_t p1 = kData + 0x100, p2 = kData + 0x800;
        auto put_w = [&](uint64_t va, const std::string& s) {
            const std::u16string w = macky::Utf8ToUtf16(s) + u'\0';
            assert(ex.WriteMem(va, w.data(), 2 * w.size()));
        };
        auto put_a = [&](uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); };
        auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
        auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
            const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args) & 0xFFFFFFFFull;
            assert(!ex.GuestCallFailed());
            return r;
        };
        for (const char* dll : {"kernel32.dll", "kernelbase.dll"}) {
            put_w(p1, "C:\\Scratch\\shim.txt");
            put_w(p2, "C:\\Scratch\\shim2.txt");
            write(root / "Scratch" / "shim.txt", "shim");
            assert(call(dll, "CopyFileW", {p1, p2, 1}) == 1 && slurp(root / "Scratch" / "shim2.txt") == "shim");
            assert(call(dll, "CopyFileW", {p1, p2, 1}) == 0 && last_error() == 80);
            assert(call(dll, "DeleteFileW", {p2}) == 1 && !fs::exists(root / "Scratch" / "shim2.txt"));
            assert(call(dll, "DeleteFileW", {p2}) == 0 && last_error() == 2);
            assert(call(dll, "MoveFileW", {p1, p2}) == 1 && fs::exists(root / "Scratch" / "shim2.txt"));
            assert(call(dll, "MoveFileExW", {p2, p1, kMoveReplaceExisting}) == 1 && fs::exists(root / "Scratch" / "shim.txt"));
            assert(call(dll, "MoveFileExW", {p2, p1, 0}) == 0 && last_error() == 2);
            put_w(p2, "C:\\Scratch\\shimdir");
            assert(call(dll, "CreateDirectoryW", {p2, 0}) == 1 && call(dll, "CreateDirectoryW", {p2, 0}) == 0 && last_error() == 183);
            assert(call(dll, "DeleteFileW", {p2}) == 0 && last_error() == 5);
            assert(call(dll, "RemoveDirectoryW", {p1}) == 0 && last_error() == 267);
            assert(call(dll, "RemoveDirectoryW", {p2}) == 1 && !fs::exists(root / "Scratch" / "shimdir"));
            // A variants.
            put_a(p2, "C:\\Scratch\\shima");
            assert(call(dll, "CreateDirectoryA", {p2, 0}) == 1 && call(dll, "RemoveDirectoryA", {p2}) == 1);
            put_a(p2, "C:\\Scratch\\shim.cpy");
            put_a(p1, "C:\\Scratch\\shim.txt");
            assert(call(dll, "CopyFileA", {p1, p2, 0}) == 1 && call(dll, "MoveFileA", {p2, p1}) == 0 && last_error() == 183);
            assert(call(dll, "MoveFileExA", {p2, p1, kMoveReplaceExisting}) == 1 && call(dll, "DeleteFileA", {p1}) == 1);
            // The install directory through the shim: 5, untouched.
            put_w(p1, "C:\\Game\\data\\f.bin");
            assert(call(dll, "DeleteFileW", {p1}) == 0 && last_error() == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data");
            put_a(p1, "data\\f.bin");
            assert(call(dll, "DeleteFileA", {p1}) == 0 && last_error() == 5 && slurp(root / "Game" / "data" / "f.bin") == "install-data");
            // NULL / empty names: ERROR_PATH_NOT_FOUND.
            put_w(p1, "");
            assert(call(dll, "DeleteFileW", {p1}) == 0 && last_error() == 3);
            assert(call(dll, "DeleteFileW", {0}) == 0 && last_error() == 3);
        }
        // CreateFileMapping over a file, as SQLite maps the WAL index (name.db-shm): grown by the mapping, a view at an
        // offset, the bytes in the file after UnmapViewOfFile. AoMRT_s.exe does it on a launch with an existing profile.
        auto call64 = [&](const char* fn, std::initializer_list<uint64_t> args) {
            const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
            assert(!ex.GuestCallFailed());
            return r;
        };
        put_w(p1, "C:\\Scratch\\map.db-shm");
        const uint64_t f = call64("CreateFileW", {p1, 0xC0000000u, 3, 0, 4 /* OPEN_ALWAYS */, 0, 0});
        assert(f != 0 && f != ~0ull);
        assert(call64("CreateFileMappingW", {f, 0, 0x04, 0, 0, 0}) == 0 && last_error() == 1006); // empty file, no size
        const uint64_t fm = call64("CreateFileMappingW", {f, 0, 0x04, 0, 0x20000, 0});
        assert(fm != 0 && last_error() == 0 && fs::file_size(root / "Scratch" / "map.db-shm") == 0x20000);
        assert(call64("MapViewOfFile", {fm, 6, 0, 0x8000, 0x8000}) == 0 && last_error() == 1132); // 64 KiB granularity
        const uint64_t v0 = call64("MapViewOfFile", {fm, 6, 0, 0, 0x10000}), v1 = call64("MapViewOfFile", {fm, 6, 0, 0x10000, 0});
        assert(v0 && v1 && v0 != v1);
        uint32_t word = 1;
        assert(ex.ReadU32(v1, word) && word == 0);
        assert(ex.WriteU32(v0 + 8, 0x11223344u) && ex.WriteU32(v1 + 0xFFFC, 0x55667788u));
        assert(call64("UnmapViewOfFile", {v0}) == 1 && call64("UnmapViewOfFile", {v1}) == 1);
        assert(call64("UnmapViewOfFile", {v0}) == 0 && last_error() == 487);
        const std::string bytes = slurp(root / "Scratch" / "map.db-shm");
        assert(bytes.size() == 0x20000 && bytes.substr(8, 4) == "\x44\x33\x22\x11" && bytes.substr(0x1FFFC, 4) == "\x88\x77\x66\x55");
        assert(call64("CloseHandle", {fm}) == 1 && call64("CloseHandle", {f}) == 1);
        // The install directory: readable through a mapping, never writable.
        put_w(p1, "C:\\Game\\data\\f.bin");
        const uint64_t g = call64("CreateFileW", {p1, 0x80000000u, 1, 0, 3 /* OPEN_EXISTING */, 0, 0});
        assert(g != ~0ull && call64("CreateFileMappingW", {g, 0, 0x04, 0, 0, 0}) == 0 && last_error() == 5);
        assert(call64("CreateFileMappingW", {g, 0, 0x02, 0, 4096, 0}) == 0 && last_error() == 8); // cannot grow it
        const uint64_t gm = call64("CreateFileMappingW", {g, 0, 0x02, 0, 0, 0});
        const uint64_t gv = call64("MapViewOfFile", {gm, 4, 0, 0, 0});
        assert(gm && gv && ex.ReadU32(gv, word) && word == 0x74736E69u); // "inst"
        assert(call64("UnmapViewOfFile", {gv}) == 1 && call64("CloseHandle", {gm}) == 1 && call64("CloseHandle", {g}) == 1);
    }
    assert(slurp(root / "Game" / "data" / "f.bin") == "install-data" && slurp(root / "Outside" / "o.txt") == "outside");
    fs::remove_all(root);
    std::cout << "[x64_hybrid] file operations (DeleteFile, RemoveDirectory, CreateDirectory, MoveFile[Ex], CopyFile; "
                 "install directory read-only) OK" << std::endl;
}

// ---- NT synchronization objects (x64_shims_crt.cpp, RegisterNtSync) ----
// Events (manual / auto), semaphores, mutants, waits (single, WaitAny, WaitAll, timeouts that move the
// guest clock, the infinite wait that stops the run), names shared with kernel32, DuplicateHandle and
// NtCreateThreadEx, called as a guest does: through the ntdll stub (SYSCALL) or the ntdll import.
void TestNtSync() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::RegisterX64CrtAndKernelBaseShims(ex);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flushes the loader's export tables
    assert(E::SyscallNumber("NtCreateEvent") == 3 && E::SyscallNumber("NtCreateThreadEx") == 7);
    assert(E::SyscallNumber("NtDelayExecution") == 0x38 && E::SyscallNumber("NtQueryMutant") == 0x42);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    for (const char* f : {"NtCreateEvent", "ZwOpenEvent", "NtWaitForMultipleObjects", "NtDelayExecution", "ZwReleaseMutant"})
        assert(FindExport(ex, ntdll, f) == ex.SyscallStub(f));

    const uint64_t kH = kData, kH2 = kData + 8, kPrev = kData + 0x10, kTimeout = kData + 0x18, kInfo = kData + 0x20,
                   kRet = kData + 0x28, kOa = kData + 0x80, kUstr = kData + 0xC0, kWide = kData + 0x100,
                   kHandles = kData + 0x300, kAttr = kData + 0x400, kCid = kData + 0x440;
    bool via_stub = true; // alternates: SYSCALL through the stub, or the ntdll import (ZwXxx)
    auto sys = [&](const char* nt_name, std::initializer_list<uint64_t> args) {
        const std::string n = nt_name;
        via_stub = !via_stub;
        const uint64_t target = via_stub ? ex.SyscallStub(n) : ex.AddImportTrampoline("ntdll.dll", "Zw" + n.substr(2));
        return static_cast<uint32_t>(ex.CallGuest(target, args));
    };
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) {
        return ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
    };
    auto u64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    auto i32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return static_cast<int32_t>(v); };
    auto last_error = [&] { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    auto put_wide = [&](uint64_t va, const std::string& s) {
        std::u16string w = macky::Utf8ToUtf16(s);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), 2 * w.size()));
    };
    // OBJECT_ATTRIBUTES at kOa; an empty name = unnamed (ObjectName NULL).
    auto set_oa = [&](const std::string& name, uint32_t attrs) {
        uint8_t oa[0x30] = {};
        const uint32_t len = 0x30;
        std::memcpy(oa, &len, 4);
        std::memcpy(oa + 0x18, &attrs, 4);
        if (!name.empty()) {
            const std::u16string w = macky::Utf8ToUtf16(name);
            assert(ex.WriteMem(kWide, w.data(), 2 * w.size()));
            const uint16_t l = static_cast<uint16_t>(2 * w.size());
            ex.WriteMem(kUstr, &l, 2);
            ex.WriteMem(kUstr + 2, &l, 2);
            ex.WriteU64(kUstr + 8, kWide);
            const uint64_t p = kUstr;
            std::memcpy(oa + 0x10, &p, 8);
        }
        assert(ex.WriteMem(kOa, oa, sizeof(oa)));
        return kOa;
    };
    constexpr uint64_t kAll = 0x1F0003; // EVENT_ALL_ACCESS
    constexpr uint32_t kTimeoutStatus = 0x102;
    auto new_event = [&](uint64_t type, bool initial) {
        assert(sys("NtCreateEvent", {kH, kAll, 0, type, initial ? 1u : 0u}) == 0);
        return u64(kH);
    };
    auto poll = [&](uint64_t h) { // NtWaitForSingleObject with a zero timeout
        ex.WriteU64(kTimeout, 0);
        return sys("NtWaitForSingleObject", {h, 0, kTimeout});
    };
    auto query_event = [&](uint64_t h, int32_t& type, int32_t& state) {
        assert(sys("NtQueryEvent", {h, 0, kInfo, 8, kRet}) == 0 && i32(kRet) == 8);
        type = i32(kInfo);
        state = i32(kInfo + 4);
    };

    // 1. Manual-reset (NotificationEvent): stays signaled through waits; Set/Reset/Pulse/Clear report
    //    the previous state; NtQueryEvent's EVENT_BASIC_INFORMATION.
    {
        const uint64_t h = new_event(0, false);
        assert(h != 0 && poll(h) == kTimeoutStatus);
        ex.WriteU32(kPrev, 7);
        assert(sys("NtSetEvent", {h, kPrev}) == 0 && i32(kPrev) == 0);
        assert(poll(h) == 0 && poll(h) == 0);
        int32_t type = -1, state = -1;
        query_event(h, type, state);
        assert(type == 0 && state == 1);
        assert(sys("NtQueryEvent", {h, 0, kInfo, 4, 0}) == 0xC0000004); // STATUS_INFO_LENGTH_MISMATCH
        assert(sys("NtQueryEvent", {h, 1, kInfo, 8, 0}) == 0xC0000003); // STATUS_INVALID_INFO_CLASS
        assert(sys("NtResetEvent", {h, kPrev}) == 0 && i32(kPrev) == 1 && poll(h) == kTimeoutStatus);
        assert(sys("NtSetEvent", {h, 0}) == 0 && sys("NtClearEvent", {h}) == 0 && poll(h) == kTimeoutStatus);
        assert(sys("NtSetEvent", {h, 0}) == 0 && sys("NtPulseEvent", {h, kPrev}) == 0 && i32(kPrev) == 1);
        query_event(h, type, state);
        assert(state == 0); // a pulse with no waiter leaves the event reset
        assert(sys("NtClose", {h}) == 0 && sys("NtSetEvent", {h, 0}) == 0xC0000008); // STATUS_INVALID_HANDLE
        assert(sys("NtCreateEvent", {kH, kAll, 0, 2, 0}) == 0xC000000D); // no such EVENT_TYPE
    }
    // 2. Auto-reset (SynchronizationEvent): one wait consumes the signal.
    {
        const uint64_t h = new_event(1, true);
        int32_t type = -1, state = -1;
        query_event(h, type, state);
        assert(type == 1 && state == 1);
        assert(poll(h) == 0 && poll(h) == kTimeoutStatus);
        assert(sys("NtSetEvent", {h, 0}) == 0 && poll(h) == 0 && poll(h) == kTimeoutStatus);
        // A semaphore handle where an event is expected: STATUS_OBJECT_TYPE_MISMATCH.
        assert(sys("NtCreateSemaphore", {kH2, 0x1F0003, 0, 0, 1}) == 0);
        assert(sys("NtSetEvent", {u64(kH2), 0}) == 0xC0000024);
        assert(sys("NtClose", {u64(kH2)}) == 0 && sys("NtClose", {h}) == 0);
    }
    // 3. Timeouts move the guest clock: relative (negative, 100 ns units), absolute (a FILETIME), and
    //    NtDelayExecution; NtYieldExecution has no other thread to run.
    {
        const uint64_t h = new_event(0, false);
        const uint64_t t0 = k32("GetTickCount64", {});
        ex.WriteU64(kTimeout, static_cast<uint64_t>(-10000000ll)); // 1 s
        assert(sys("NtWaitForSingleObject", {h, 1 /* alertable: no APC is ever queued */, kTimeout}) == kTimeoutStatus);
        const uint64_t t1 = k32("GetTickCount64", {});
        assert(t1 - t0 >= 1000 && t1 - t0 < 1100);
        k32("GetSystemTimeAsFileTime", {kRet});
        ex.WriteU64(kTimeout, u64(kRet) + 50000000ull); // now + 5 s, absolute
        assert(sys("NtWaitForSingleObject", {h, 0, kTimeout}) == kTimeoutStatus);
        const uint64_t t2 = k32("GetTickCount64", {});
        assert(t2 - t1 >= 5000 && t2 - t1 < 5100);
        ex.WriteU64(kTimeout, u64(kRet)); // a deadline already past: an immediate timeout
        assert(sys("NtWaitForSingleObject", {h, 0, kTimeout}) == kTimeoutStatus);
        ex.WriteU64(kTimeout, static_cast<uint64_t>(-20000000ll)); // 2 s
        assert(sys("NtDelayExecution", {0, kTimeout}) == 0);
        const uint64_t t3 = k32("GetTickCount64", {});
        assert(t3 - t2 >= 2000 && t3 - t2 < 2100);
        assert(sys("NtYieldExecution", {}) == 0x40000024); // STATUS_NO_YIELD_PERFORMED
        // The pseudo handles: the running process and thread are never signaled.
        assert(poll(~0ull) == kTimeoutStatus && poll(~0ull - 1) == kTimeoutStatus);
        assert(poll(0x7777770) == 0xC0000008);
        sys("NtClose", {h});
    }
    // 4. WaitAny (first signaled in array order, STATUS_WAIT_0 + index) and WaitAll (all at once, or
    //    nothing changes).
    {
        const uint64_t manual = new_event(0, false), autoe = new_event(1, true);
        assert(sys("NtCreateSemaphore", {kH, 0x1F0003, 0, 1, 2}) == 0);
        const uint64_t sem = u64(kH);
        auto set_handles = [&](std::initializer_list<uint64_t> hs) {
            uint64_t at = kHandles;
            for (uint64_t h : hs) { ex.WriteU64(at, h); at += 8; }
        };
        auto wait_n = [&](uint64_t n, uint64_t type) {
            ex.WriteU64(kTimeout, 0);
            return sys("NtWaitForMultipleObjects", {n, kHandles, type, 0, kTimeout});
        };
        auto sem_count = [&] {
            assert(sys("NtQuerySemaphore", {sem, 0, kInfo, 8, 0}) == 0);
            return i32(kInfo);
        };
        set_handles({manual, sem, autoe});
        assert(wait_n(3, 1) == 1 && sem_count() == 0); // the semaphore (index 1) counts down
        assert(wait_n(3, 1) == 2);                     // then the auto-reset event, which resets
        assert(wait_n(3, 1) == kTimeoutStatus);
        assert(sys("NtReleaseSemaphore", {sem, 1, kPrev}) == 0 && i32(kPrev) == 0 && sem_count() == 1);
        assert(wait_n(3, 0) == kTimeoutStatus && sem_count() == 1); // WaitAll: manual not set, nothing taken
        assert(sys("NtSetEvent", {manual, 0}) == 0);
        assert(wait_n(2, 0) == 0 && sem_count() == 0); // manual + semaphore together
        assert(sys("NtSetEvent", {autoe, 0}) == 0);
        assert(sys("NtReleaseSemaphore", {sem, 1, 0}) == 0);
        assert(wait_n(3, 0) == 0 && sem_count() == 0 && poll(autoe) == kTimeoutStatus && poll(manual) == 0);
        set_handles({manual, manual});
        assert(wait_n(2, 0) == 0xC0000030); // STATUS_INVALID_PARAMETER_MIX: one object twice in WaitAll
        assert(wait_n(2, 1) == 0);           // WaitAny accepts it
        assert(wait_n(0, 1) == 0xC00000EF && wait_n(65, 1) == 0xC00000EF); // STATUS_INVALID_PARAMETER_1
        assert(wait_n(1, 2) == 0xC00000F1);                                // STATUS_INVALID_PARAMETER_3
        set_handles({manual, 0x7777770});
        assert(wait_n(2, 1) == 0xC0000008);
        // Semaphore limits.
        assert(sys("NtReleaseSemaphore", {sem, 3, 0}) == 0xC0000047); // STATUS_SEMAPHORE_LIMIT_EXCEEDED
        assert(sys("NtReleaseSemaphore", {sem, 0, 0}) == 0xC000000D);
        assert(sys("NtCreateSemaphore", {kH, 0x1F0003, 0, 3, 2}) == 0xC000000D);
        for (uint64_t h : {manual, autoe, sem}) assert(sys("NtClose", {h}) == 0);
    }
    // 5. Mutants: recursive ownership, MUTANT_BASIC_INFORMATION, release by a non-owner.
    {
        assert(sys("NtCreateMutant", {kH, 0x1F0001, 0, 1}) == 0);
        const uint64_t m = u64(kH);
        auto info = [&](int32_t& count, int owned) {
            assert(sys("NtQueryMutant", {m, 0, kInfo, 8, 0}) == 0);
            count = i32(kInfo);
            uint8_t o = 9;
            ex.ReadMem(kInfo + 4, &o, 1);
            assert(o == owned);
        };
        int32_t count = 0;
        info(count, 1);
        assert(count == 0);
        assert(poll(m) == 0); // the owner waits again: recursion 2
        info(count, 1);
        assert(count == -1);
        assert(sys("NtReleaseMutant", {m, kPrev}) == 0 && i32(kPrev) == -1);
        assert(sys("NtReleaseMutant", {m, kPrev}) == 0 && i32(kPrev) == 0);
        info(count, 0);
        assert(count == 1);
        assert(sys("NtReleaseMutant", {m, 0}) == 0xC0000046); // STATUS_MUTANT_NOT_OWNED
        // kernel32's ReleaseMutex / WaitForSingleObject on the same object.
        assert(k32("WaitForSingleObject", {m, 0}) == 0 && k32("ReleaseMutex", {m}) == 1);
        assert(sys("NtClose", {m}) == 0);
    }
    // 6. NT <-> Win32 on one object table: handles, waits and names.
    {
        // An NT event signaled and waited on by kernel32, and the other way round.
        const uint64_t nt_ev = new_event(1, false);
        assert(k32("SetEvent", {nt_ev}) == 1 && poll(nt_ev) == 0);
        assert(sys("NtSetEvent", {nt_ev, 0}) == 0 && k32("WaitForSingleObject", {nt_ev, 0}) == 0);
        assert(k32("WaitForSingleObject", {nt_ev, 0}) == kTimeoutStatus); // WAIT_TIMEOUT
        const uint64_t w32_ev = k32("CreateEventW", {0, 1, 0, 0});
        assert(w32_ev != 0 && sys("NtSetEvent", {w32_ev, 0}) == 0 && poll(w32_ev) == 0);
        int32_t type = -1, state = -1;
        query_event(w32_ev, type, state);
        assert(type == 0 && state == 1);
        assert(sys("NtClose", {w32_ev}) == 0 && k32("CloseHandle", {nt_ev}) == 1);
        assert(k32("CloseHandle", {nt_ev}) == 0 && last_error() == 6);

        // A kernel32 name ("Local" = the session's BaseNamedObjects) opened by its NT name.
        put_wide(kWide + 0x100, "MackyEvent");
        const uint64_t named = k32("CreateEventW", {0, 1, 0, kWide + 0x100});
        assert(named != 0 && last_error() == 0);
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\Sessions\\1\\BaseNamedObjects\\MackyEvent", 0)}) == 0);
        const uint64_t opened = u64(kH);
        assert(opened != named && sys("NtSetEvent", {opened, 0}) == 0 && k32("WaitForSingleObject", {named, 0}) == 0);
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\Sessions\\1\\BaseNamedObjects\\Local\\MackyEvent", 0)}) == 0);
        sys("NtClose", {u64(kH)});
        // Names are case-sensitive unless OBJ_CASE_INSENSITIVE.
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\Sessions\\1\\BaseNamedObjects\\mackyevent", 0)}) == 0xC0000034);
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\Sessions\\1\\BaseNamedObjects\\mackyevent", 0x40)}) == 0);
        sys("NtClose", {u64(kH)});
        // Creating an existing name: STATUS_OBJECT_NAME_COLLISION, or with OBJ_OPENIF the same object and
        // STATUS_OBJECT_NAME_EXISTS; another type: STATUS_OBJECT_TYPE_MISMATCH.
        const uint64_t name_oa = set_oa("\\Sessions\\1\\BaseNamedObjects\\MackyEvent", 0);
        assert(sys("NtCreateEvent", {kH, kAll, name_oa, 0, 0}) == 0xC0000035);
        assert(sys("NtCreateEvent", {kH, kAll, set_oa("\\Sessions\\1\\BaseNamedObjects\\MackyEvent", 0x80), 0, 0}) == 0x40000000);
        const uint64_t same = u64(kH);
        assert(sys("NtSetEvent", {same, 0}) == 0 && poll(named) == 0);
        assert(sys("NtCreateSemaphore", {kH, 0x1F0003, set_oa("\\Sessions\\1\\BaseNamedObjects\\MackyEvent", 0x80), 0, 1}) == 0xC0000024);
        assert(sys("NtOpenSemaphore", {kH, 0x1F0003, set_oa("\\Sessions\\1\\BaseNamedObjects\\MackyEvent", 0)}) == 0xC0000024);
        // An NT name in \BaseNamedObjects is kernel32's "Global\" name.
        assert(sys("NtCreateEvent", {kH, kAll, set_oa("\\BaseNamedObjects\\MackyGlobal", 0), 0, 1}) == 0);
        const uint64_t global_nt = u64(kH);
        put_wide(kWide + 0x100, "Global\\MackyGlobal");
        const uint64_t global_w32 = k32("CreateEventW", {0, 1, 0, kWide + 0x100});
        assert(global_w32 != 0 && last_error() == 183); // ERROR_ALREADY_EXISTS
        assert(k32("WaitForSingleObject", {global_w32, 0}) == 0);
        put_wide(kWide + 0x100, "MackyGlobal"); // the session's namespace: another object
        const uint64_t local_w32 = k32("CreateEventW", {0, 1, 0, kWide + 0x100});
        assert(local_w32 != 0 && last_error() == 0);
        // kernel32 on a name held by another type of object: ERROR_INVALID_HANDLE.
        put_wide(kWide + 0x100, "Global\\MackyGlobal");
        assert(k32("CreateMutexW", {0, 0, kWide + 0x100}) == 0 && last_error() == 6);
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\BaseNamedObjects\\Nobody", 0)}) == 0xC0000034); // NAME_NOT_FOUND
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("relative", 0)}) == 0xC000003B);              // PATH_SYNTAX_BAD
        // The name goes with the last handle.
        for (uint64_t h : {global_nt, global_w32}) assert(sys("NtClose", {h}) == 0);
        assert(sys("NtOpenEvent", {kH, kAll, set_oa("\\BaseNamedObjects\\MackyGlobal", 0)}) == 0xC0000034);
        for (uint64_t h : {named, opened, same, local_w32}) assert(sys("NtClose", {h}) == 0);
    }
    // 7. DuplicateHandle / NtDuplicateObject on an NT event: both handles name one object.
    {
        const uint64_t h = new_event(1, false);
        assert(k32("DuplicateHandle", {~0ull, h, ~0ull, kH2, 0, 0, 2 /* DUPLICATE_SAME_ACCESS */}) == 1);
        const uint64_t dup = u64(kH2);
        assert(dup != h && sys("NtSetEvent", {dup, 0}) == 0 && poll(h) == 0 && poll(dup) == kTimeoutStatus);
        assert(sys("NtDuplicateObject", {~0ull, h, ~0ull, kH2, 0, 0, 2}) == 0);
        const uint64_t dup2 = u64(kH2);
        assert(sys("NtClose", {h}) == 0); // the duplicates keep the object
        assert(sys("NtSetEvent", {dup2, 0}) == 0 && k32("WaitForSingleObject", {dup, 0}) == 0);
        assert(sys("NtClose", {dup}) == 0 && sys("NtClose", {dup2}) == 0);
    }
    // 8. NtCreateThreadEx: the same guest thread as CreateThread, CLIENT_ID through the
    //    attribute list, CREATE_SUSPENDED + NtResumeThread / NtSuspendThread counts.
    {
        // PS_ATTRIBUTE_LIST { TotalLength; PS_ATTRIBUTE { Attribute, Size, ValuePtr, ReturnLength } }
        ex.WriteU64(kAttr, 8 + 0x20);
        ex.WriteU64(kAttr + 8, 0x10003); // PsAttributeClientId
        ex.WriteU64(kAttr + 0x10, 16);
        ex.WriteU64(kAttr + 0x18, kCid);
        ex.WriteU64(kAttr + 0x20, 0);
        assert(sys("NtCreateThreadEx", {kH, 0x1FFFFF, 0, ~0ull, kCode, 0x2710, 0x45, 0, 0, 0, kAttr}) == 0);
        const uint64_t t = u64(kH);
        assert(u64(kCid) == E::kGuestProcessId && u64(kCid + 8) == k32("GetThreadId", {t}));
        assert(sys("NtQueryInformationThread", {t, 0x11, kInfo, 1, 0}) == 0);
        uint8_t hidden = 0;
        ex.ReadMem(kInfo, &hidden, 1);
        assert(hidden == 1); // THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER (4)
        assert(sys("NtResumeThread", {t, kPrev}) == 0 && i32(kPrev) == 1); // created suspended (1)
        assert(sys("NtResumeThread", {t, kPrev}) == 0 && i32(kPrev) == 0);
        assert(sys("NtSuspendThread", {t, kPrev}) == 0 && i32(kPrev) == 0);
        assert(sys("NtResumeThread", {t, kPrev}) == 0 && i32(kPrev) == 1);
        assert(poll(t) == kTimeoutStatus); // not run yet: CallGuest outside Run never hands the token over
        // Suspended again: the later Run() calls here must not schedule it (threads run: TestGuestThreads).
        assert(sys("NtSuspendThread", {t, kPrev}) == 0 && i32(kPrev) == 0);
        assert(sys("NtCreateThreadEx", {kH, 0x1FFFFF, 0, 0x7777770, kCode, 0, 0, 0, 0, 0, 0}) == 0xC0000008);
        assert(sys("NtCreateThreadEx", {kH, 0x1FFFFF, 0, ~0ull, 0, 0, 0, 0, 0, 0, 0}) == 0xC000000D);
        assert(k32("CloseHandle", {t}) == 1);
    }
    // 8b. NtQueryInformationThread / NtSetInformationThread: ThreadBasicInformation (0, AoMRT_s.exe's timer callback) and its
    //     sibling classes, on the current thread (-2), a created thread and an NtOpenThread handle.
    {
        const uint64_t kBuf = kData + 0x500, kSelf = ~0ull - 1;
        auto buf32 = [&](uint64_t off) { uint32_t v = 0; assert(ex.ReadU32(kBuf + off, v)); return v; };
        auto q = [&](uint64_t h, uint32_t cls, uint32_t len, uint64_t out = kData + 0x500, uint64_t ret = kRet) {
            return sys("NtQueryInformationThread", {h, cls, out, len, ret});
        };
        // Current thread: ExitStatus STILL_ACTIVE, its own TEB, CLIENT_ID {pid, tid}, process affinity, priority 8 / 8.
        ex.WriteU32(kRet, 0);
        assert(q(kSelf, 0, 48) == 0 && buf32(kRet - kBuf) == 48);
        assert(buf32(0) == 0x103 && buf32(4) == 0);
        assert(u64(kBuf + 8) == ex.CurrentThread().teb);
        assert(u64(kBuf + 0x10) == E::kGuestProcessId && u64(kBuf + 0x18) == ex.CurrentThreadId());
        assert(u64(kBuf + 0x20) != 0 && buf32(0x28) == 8 && buf32(0x2C) == 8);
        // Length / pointer / handle errors.
        ex.WriteU32(kRet, 0);
        assert(q(kSelf, 0, 40) == 0xC0000004 && buf32(kRet - kBuf) == 48);
        assert(q(kSelf, 0, 56) == 0xC0000004);
        assert(q(kSelf, 17, 4) == 0xC0000004 && buf32(kRet - kBuf) == 1);
        assert(q(kSelf, 0, 48, 0x10) == 0xC0000005);                     // unmapped buffer
        assert(q(kSelf, 0, 48, kBuf, 0x10) == 0xC0000005);               // unmapped ReturnLength
        assert(q(0x7777770, 0, 48) == 0xC0000008);
        assert(q(kH + 0x7000, 0, 48) == 0xC0000008);
        assert(sys("NtSetInformationThread", {0x7777770, 0x11, 0, 0}) == 0xC0000008);
        // Another thread: created suspended, then opened by its CLIENT_ID.
        assert(sys("NtCreateThreadEx", {kH, 0x1FFFFF, 0, ~0ull, kCode, 0, 1, 0, 0, 0, 0}) == 0);
        const uint64_t t = u64(kH);
        const uint32_t tid = static_cast<uint32_t>(k32("GetThreadId", {t}));
        macky::X64Thread* th = ex.FindThread(tid);
        assert(th && th->teb != 0 && th->teb != ex.CurrentThread().teb);
        assert(q(t, 0, 48) == 0 && buf32(0) == 0x103 && u64(kBuf + 8) == th->teb);
        assert(u64(kBuf + 0x10) == E::kGuestProcessId && u64(kBuf + 0x18) == tid);
        ex.WriteU64(kCid, E::kGuestProcessId);
        ex.WriteU64(kCid + 8, tid);
        assert(sys("NtOpenThread", {kH2, 0x1FFFFF, 0, kCid}) == 0);
        const uint64_t t2 = u64(kH2);
        assert(q(t2, 0, 48) == 0 && u64(kBuf + 8) == th->teb && u64(kBuf + 0x18) == tid);
        // ThreadTimes: CreationTime set, ExitTime 0 while it runs.
        assert(q(t, 1, 32) == 0 && u64(kBuf) != 0 && u64(kBuf + 8) == 0);
        assert(q(t, 1, 24) == 0xC0000004);
        // Win32 start address: the start routine, then the value NtSetInformationThread stores.
        assert(q(t, 9, 8) == 0 && u64(kBuf) == kCode);
        ex.WriteU64(kInfo, 0x123456780ull);
        assert(sys("NtSetInformationThread", {t, 9, kInfo, 8}) == 0);
        assert(q(t, 9, 8) == 0 && u64(kBuf) == 0x123456780ull);
        assert(q(t2, 9, 8) == 0 && u64(kBuf) == 0x123456780ull);          // same thread, other handle
        assert(sys("NtSetInformationThread", {t, 9, kInfo, 4}) == 0xC0000004);
        // IsIoPending / BreakOnTermination: ULONG 0.
        ex.WriteU32(kBuf, 0xFFFFFFFF);
        assert(q(t, 16, 4) == 0 && buf32(0) == 0);
        ex.WriteU32(kBuf, 0xFFFFFFFF);
        assert(q(t, 18, 4) == 0 && buf32(0) == 0);
        assert(q(t, 16, 1) == 0xC0000004 && q(t, 18, 8) == 0xC0000004);
        // HideFromDebugger: false until NtSetInformationThread(17, no buffer), then true (any handle of the thread).
        assert(q(t, 17, 1) == 0 && (buf32(0) & 0xFF) == 0);
        assert(sys("NtSetInformationThread", {t, 0x11, 0, 0}) == 0);
        assert(q(t2, 17, 1) == 0 && (buf32(0) & 0xFF) == 1);
        assert(sys("NtSetInformationThread", {t, 0x11, 0, 1}) == 0xC0000004);
        // IdealProcessorEx: {Group 0, Number 0, Reserved 0}, and what was set.
        ex.WriteU32(kBuf, 0xFFFFFFFF);
        assert(q(t, 33, 4) == 0 && buf32(0) == 0);
        ex.WriteU32(kInfo, 0x00000100); // Group 0, Number 1
        assert(sys("NtSetInformationThread", {t, 33, kInfo, 4}) == 0);
        assert(q(t, 33, 4) == 0 && buf32(0) == 0x100);
        assert(q(t, 33, 2) == 0xC0000004);
        // A closed handle is invalid.
        assert(k32("CloseHandle", {t2}) == 1);
        assert(q(t2, 0, 48) == 0xC0000008);
        assert(k32("CloseHandle", {t}) == 1);
        assert(q(t, 0, 48) == 0xC0000008);
    }
    // 9. An infinite wait nothing can satisfy stops the run (one guest thread: it would block forever).
    {
        const uint64_t h = new_event(0, false);
        Code d;
        d.Emit({0x48, 0xB9}); d.Imm64(h);                                                   // mov rcx, h
        d.Emit({0x31, 0xD2, 0x45, 0x31, 0xC0});                                             // xor edx, edx; xor r8d, r8d
        d.Emit({0x4C, 0x8B, 0xD1});                                                         // mov r10, rcx
        d.Emit({0xB8}); d.Imm32(static_cast<uint32_t>(E::SyscallNumber("NtWaitForSingleObject"))); // mov eax, n
        d.Emit({0x0F, 0x05, 0xC3});                                                         // syscall; ret
        assert(ex.WriteMem(kCode, d.b.data(), d.b.size()));
        X64RunResult r = ex.Run(kCode, 100);
        assert(r.reason == X64StopReason::Syscall && r.error.find("NtWaitForSingleObject") != std::string::npos);
        assert(r.error.find("block forever") != std::string::npos && r.error.find("event") != std::string::npos);
        // Once set, the same SYSCALL returns STATUS_WAIT_0.
        assert(sys("NtSetEvent", {h, 0}) == 0);
        r = ex.Run(kCode, 100);
        assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0);
    }
    // 10. Object directories: BaseGetNamedObjectDirectory (kernelbase's cached handle, resolved by name by AoMRT_s.exe's
    //     anti-tamper) gives the RootDirectory of Create/Open Event / Mutant names.
    //     (No NtOpenDirectoryObject yet: a new ntdll syscall export would move the AomClockFlag budget.)
    {
        ex.WriteU64(kH2, 0);
        assert(static_cast<uint32_t>(k32("BaseGetNamedObjectDirectory", {kH2})) == 0);
        const uint64_t dir = u64(kH2);
        assert(dir != 0);
        ex.WriteU64(kH2, 0);
        assert(static_cast<uint32_t>(k32("BaseGetNamedObjectDirectory", {kH2})) == 0 && u64(kH2) == dir); // one cached handle
        assert(static_cast<uint32_t>(k32("BaseGetNamedObjectDirectory", {0})) == 0xC000000D);
        // A Mutant created relative to it lives in \Sessions\1\BaseNamedObjects: kernel32 and absolute NT names see it.
        set_oa("DirMutex", 0);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtCreateMutant", {kH, 0x1F0001, kOa, 0}) == 0);
        const uint64_t mtx = u64(kH);
        set_oa("\\Sessions\\1\\BaseNamedObjects\\DirMutex", 0);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0);
        put_wide(kWide + 0x200, "DirMutex");
        assert(k32("OpenMutexW", {0x1F0001, 0, kWide + 0x200}) != 0);
        // The same name again, relative: collision (OBJ_OPENIF would open it).
        set_oa("DirMutex", 0);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtCreateMutant", {kH2, 0x1F0001, kOa, 0}) == 0xC0000035);
        set_oa("dirmutex", 0x40);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0); // OBJ_CASE_INSENSITIVE
        set_oa("dirmutex", 0);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0xC0000034); // case-sensitive: not found
        // Errors: a leading backslash, no name, a bad handle, a handle that is not a directory.
        set_oa("\\DirMutex", 0);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0xC000003B);
        set_oa("", 0);
        ex.WriteU64(kOa + 8, dir);
        assert(sys("NtCreateMutant", {kH2, 0x1F0001, kOa, 0}) == 0xC0000033);
        set_oa("DirMutex", 0);
        ex.WriteU64(kOa + 8, 0x7777770);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0xC0000008);
        ex.WriteU64(kOa + 8, mtx);
        assert(sys("NtOpenMutant", {kH2, 0x1F0001, kOa}) == 0xC0000024);
        // Closing the cached handle is allowed; the next BaseGetNamedObjectDirectory makes a new one.
        assert(sys("NtClose", {dir}) == 0 && sys("NtClose", {dir}) == 0xC0000008);
        ex.WriteU64(kH2, 0);
        assert(static_cast<uint32_t>(k32("BaseGetNamedObjectDirectory", {kH2})) == 0 && u64(kH2) != 0);
    }
    // 11. ntdll!LdrRegisterDllNotification / LdrUnregisterDllNotification (AoMRT_s.exe's anti-tamper, by name hash from the
    //     EnumDisplayMonitors callback). Registrations are stored; nothing fires them on later loads yet.
    {
        auto ldr = [&](const char* fn, std::initializer_list<uint64_t> args) {
            return static_cast<uint32_t>(ex.CallGuest(ex.AddImportTrampoline("ntdll.dll", fn), args));
        };
        constexpr uint32_t kInvalid = 0xC000000D;
        const uint64_t cb = kCode + 0x400, c1 = kData + 0x500, c2 = kData + 0x508;
        ex.WriteU64(c1, 0); ex.WriteU64(c2, 0);
        assert(ldr("LdrRegisterDllNotification", {1, cb, 7, c1}) == kInvalid && u64(c1) == 0); // Flags != 0
        assert(ldr("LdrRegisterDllNotification", {0, 0, 7, c1}) == kInvalid && u64(c1) == 0);  // no callback
        assert(ldr("LdrRegisterDllNotification", {0, cb, 7, 0}) == kInvalid);                  // no cookie out
        assert(ldr("LdrRegisterDllNotification", {0, cb, 7, c1}) == 0);
        assert(ldr("LdrRegisterDllNotification", {0, cb, 7, c2}) == 0);                        // same callback again: its own cookie
        const uint64_t k1 = u64(c1), k2 = u64(c2);
        assert(k1 != 0 && k2 != 0 && k1 != k2);
        assert(ldr("LdrUnregisterDllNotification", {0}) == kInvalid);
        assert(ldr("LdrUnregisterDllNotification", {k1 ^ 0x1234}) == kInvalid);
        assert(ldr("LdrUnregisterDllNotification", {k1}) == 0);
        assert(ldr("LdrUnregisterDllNotification", {k1}) == kInvalid);                         // double unregister
        assert(ldr("LdrUnregisterDllNotification", {k2}) == 0);
        assert(ldr("LdrUnregisterDllNotification", {k2}) == kInvalid);
    }
    std::cout << "[x64_hybrid] NT sync objects (events, semaphores, mutants, waits, names, Win32 interop, threads) OK" << std::endl;
}

// ---- NT registry syscalls (x64_nt_registry.cpp) over the one emulated registry ----
// NtOpenKey / NtOpenKeyEx / NtCreateKey, NtQueryValueKey (every class, short buffers), NtEnumerateKey,
// NtEnumerateValueKey, NtQueryKey, NtClose; relative opens under RootDirectory; and the round trip with
// the Win32 RegXxx shims (the same handles, the same store).
void TestNtRegistry() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::RegisterX64CrtAndKernelBaseShims(ex);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    assert(E::SyscallNumber("NtOpenKey") == 0x10 && E::SyscallNumber("NtEnumerateKey") == 0x0A &&
           E::SyscallNumber("NtQueryValueKey") == 0x1B && E::SyscallNumber("NtQueryKey") == 0x17);
    assert(E::SyscallNumber("NtOpenKeyEx") == 0x43 && E::SyscallNumber("NtCreateKey") == 0x44 &&
           E::SyscallNumber("NtEnumerateValueKey") == 0x45);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    for (const char* f : {"NtOpenKey", "ZwQueryValueKey", "NtEnumerateValueKey", "NtCreateKey"})
        assert(FindExport(ex, ntdll, f) == ex.SyscallStub(f));

    constexpr uint32_t kNotFound = 0xC0000034, kBadHandle = 0xC0000008, kBadParam = 0xC000000D, kTooSmall = 0xC0000023,
                       kOverflow = 0x80000005, kNoMore = 0x8000001A, kSyntax = 0xC000003B, kPathNotFound = 0xC000003A;
    const uint64_t kH = kData, kH2 = kData + 8, kRet = kData + 0x10, kDisp = kData + 0x18, kOa = kData + 0x40,
                   kUstr = kData + 0x80, kWide = kData + 0xA0, kVal = kData + 0x2A0, kVal2 = kData + 0x2C0,
                   kBuf = kData + 0x300;
    constexpr uint64_t kHklm = 0xFFFFFFFF80000002ull, kHkcu = 0xFFFFFFFF80000001ull; // as an x64 guest passes them
    bool via_stub = true;
    auto sys = [&](const char* nt_name, std::initializer_list<uint64_t> args) {
        const std::string n = nt_name;
        via_stub = !via_stub;
        const uint64_t target = via_stub ? ex.SyscallStub(n) : ex.AddImportTrampoline("ntdll.dll", "Zw" + n.substr(2));
        return static_cast<uint32_t>(ex.CallGuest(target, args));
    };
    auto adv = [&](const char* fn, std::initializer_list<uint64_t> args) {
        return static_cast<uint32_t>(ex.CallGuest(ex.AddImportTrampoline("advapi32.dll", fn), args));
    };
    auto u64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    auto u32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto put_wide = [&](uint64_t va, const std::string& s) {
        std::u16string w = macky::Utf8ToUtf16(s);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), 2 * w.size()));
    };
    auto wide_at = [&](uint64_t va, size_t chars) {
        std::u16string w(chars, u'\0');
        assert(ex.ReadMem(va, w.data(), 2 * chars));
        return macky::Utf16ToUtf8(w);
    };
    // UNICODE_STRING at `us` over a wide copy at `buf`.
    auto put_us = [&](uint64_t us, uint64_t buf, const std::string& s) {
        const std::u16string w = macky::Utf8ToUtf16(s);
        assert(w.empty() || ex.WriteMem(buf, w.data(), 2 * w.size()));
        const uint16_t l = static_cast<uint16_t>(2 * w.size());
        ex.WriteMem(us, &l, 2);
        ex.WriteMem(us + 2, &l, 2);
        ex.WriteU64(us + 8, buf);
        return us;
    };
    // OBJECT_ATTRIBUTES at kOa: RootDirectory `root`, ObjectName `name` (NULL when null_name).
    auto set_oa = [&](const std::string& name, uint64_t root = 0, bool null_name = false) {
        uint8_t oa[0x30] = {};
        const uint32_t len = 0x30, attrs = 0x40; // OBJ_CASE_INSENSITIVE
        std::memcpy(oa, &len, 4);
        std::memcpy(oa + 8, &root, 8);
        std::memcpy(oa + 0x18, &attrs, 4);
        if (!null_name) {
            const uint64_t p = put_us(kUstr, kWide, name);
            std::memcpy(oa + 0x10, &p, 8);
        }
        assert(ex.WriteMem(kOa, oa, sizeof(oa)));
        return kOa;
    };
    auto open_key = [&](const std::string& name, uint64_t root = 0) -> uint64_t {
        ex.WriteU64(kH, 0);
        const uint32_t s = sys("NtOpenKey", {kH, 0x20019, set_oa(name, root)});
        return s == 0 ? u64(kH) : 0;
    };
    auto query_value = [&](uint64_t h, const std::string& name, uint32_t cls, uint32_t len) {
        put_us(kVal, kVal2, name);
        ex.WriteU32(kRet, 0xDEAD);
        return sys("NtQueryValueKey", {h, kVal, cls, kBuf, len, kRet});
    };
    const std::string kCv = "\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";

    // 1. Open: the seeded keys, by absolute NT path, case-insensitively; the handle is the registry's own
    //    (2 mod 4, apart from the kernel-object handles, which are multiples of 4).
    const uint64_t cv = open_key(kCv);
    assert(cv != 0 && cv % 4 == 2);
    assert(open_key("\\REGISTRY\\machine\\software\\MICROSOFT\\windows nt\\currentversion") != 0);
    assert(sys("NtOpenKeyEx", {kH, 0x20019, set_oa(kCv), 0}) == 0 && u64(kH) % 4 == 2);
    assert(sys("NtClose", {u64(kH)}) == 0);
    assert(sys("NtOpenKey", {kH, 0x20019, set_oa("\\Registry\\Machine\\SOFTWARE\\NoSuchVendor")}) == kNotFound);
    assert(sys("NtOpenKey", {kH, 0x20019, set_oa("\\Registry\\Foo\\X")}) == kNotFound);
    assert(sys("NtOpenKey", {kH, 0x20019, set_oa("\\Device\\HarddiskVolume3")}) == kPathNotFound);
    assert(sys("NtOpenKey", {kH, 0x20019, set_oa("Registry\\Machine")}) == kSyntax);
    assert(sys("NtOpenKey", {kH, 0x20019, set_oa("", 0, true)}) == kSyntax);
    assert(sys("NtOpenKey", {kH, 0x20019, 0}) == 0xC0000005);
    {
        uint8_t bad[0x30] = {};
        ex.WriteMem(kOa, bad, sizeof(bad)); // OBJECT_ATTRIBUTES.Length 0
        assert(sys("NtOpenKey", {kH, 0x20019, kOa}) == kBadParam);
    }
    // The hives: \Registry\Machine is HKLM, the local user's SID is HKCU, .Default is under HKU.
    assert(open_key("\\Registry\\Machine") != 0 && open_key("\\Registry\\User") != 0);
    assert(open_key("\\Registry\\User\\.Default") != 0);

    // 2. NtQueryValueKey, the five classes, on REG_SZ "19045" (UTF-16 with its NUL: 12 bytes).
    {
        assert(query_value(cv, "CurrentBuildNumber", 2, 64) == 0 && u32(kRet) == 24);
        assert(u32(kBuf + 0) == 0 && u32(kBuf + 4) == 1 && u32(kBuf + 8) == 12 && wide_at(kBuf + 12, 5) == "19045");
        // Basic: the name as stored, whatever case was asked.
        assert(query_value(cv, "currentbuildnumber", 0, 64) == 0 && u32(kRet) == 12 + 36);
        assert(u32(kBuf + 4) == 1 && u32(kBuf + 8) == 36 && wide_at(kBuf + 12, 18) == "CurrentBuildNumber");
        // Full: Type, DataOffset (4-aligned past the name), DataLength, NameLength, Name, Data.
        assert(query_value(cv, "CurrentBuildNumber", 1, 128) == 0 && u32(kRet) == 56 + 12);
        assert(u32(kBuf + 4) == 1 && u32(kBuf + 8) == 56 && u32(kBuf + 12) == 12 && u32(kBuf + 16) == 36);
        assert(wide_at(kBuf + 20, 18) == "CurrentBuildNumber" && wide_at(kBuf + 56, 5) == "19045");
        // The Align64 forms: no TitleIndex; Full's data is 8-aligned (16 + 36 = 52 -> 56).
        assert(query_value(cv, "CurrentBuildNumber", 4, 64) == 0 && u32(kRet) == 8 + 12);
        assert(u32(kBuf + 0) == 1 && u32(kBuf + 4) == 12 && wide_at(kBuf + 8, 5) == "19045");
        assert(query_value(cv, "CurrentBuildNumber", 3, 128) == 0 && u32(kRet) == 56 + 12);
        assert(u32(kBuf + 0) == 1 && u32(kBuf + 4) == 56 && u32(kBuf + 8) == 12 && u32(kBuf + 12) == 36);
        assert(wide_at(kBuf + 56, 5) == "19045");
        // REG_DWORD CurrentMajorVersionNumber = 10.
        assert(query_value(cv, "CurrentMajorVersionNumber", 2, 16) == 0 && u32(kRet) == 16);
        assert(u32(kBuf + 4) == 4 && u32(kBuf + 8) == 4 && u32(kBuf + 12) == 10);
        // Short buffers: under the fixed part, TOO_SMALL; room for it but not the rest, OVERFLOW with the
        // prefix written; the ResultLength is the whole size either way.
        ex.WriteU32(kBuf + 4, 0);
        assert(query_value(cv, "CurrentBuildNumber", 2, 8) == kTooSmall && u32(kRet) == 24 && u32(kBuf + 4) == 0);
        assert(query_value(cv, "CurrentBuildNumber", 2, 11) == kTooSmall && u32(kRet) == 24);
        assert(query_value(cv, "CurrentBuildNumber", 2, 12) == kOverflow && u32(kRet) == 24 && u32(kBuf + 4) == 1 &&
               u32(kBuf + 8) == 12);
        assert(query_value(cv, "CurrentBuildNumber", 2, 23) == kOverflow && u32(kRet) == 24);
        assert(query_value(cv, "CurrentBuildNumber", 2, 24) == 0);
        assert(query_value(cv, "CurrentBuildNumber", 0, 12 + 10) == kOverflow && u32(kRet) == 48);
        assert(query_value(cv, "CurrentBuildNumber", 1, 19) == kTooSmall && u32(kRet) == 68);
        assert(query_value(cv, "CurrentBuildNumber", 4, 7) == kTooSmall && u32(kRet) == 20);
        // Errors.
        assert(query_value(cv, "NoSuchValue", 2, 64) == kNotFound);
        assert(query_value(cv, "CurrentBuildNumber", 5, 64) == kBadParam && query_value(cv, "CurrentBuildNumber", 99, 64) == kBadParam);
        assert(query_value(0x7777770, "CurrentBuildNumber", 2, 64) == kBadHandle);
        assert(query_value(0x80000002, "CurrentBuildNumber", 2, 64) == kBadHandle); // a pseudo root is not an NT handle
        assert(query_value(0x1004, "CurrentBuildNumber", 2, 64) == kBadHandle);    // 0 mod 4: no key lives there
    }

    // 3. NtEnumerateValueKey: every value once, in name order, ended by STATUS_NO_MORE_ENTRIES; the count
    //    is NtQueryKey's.
    {
        assert(sys("NtQueryKey", {cv, 2, kBuf, 0x2C, kRet}) == 0 && u32(kRet) == 0x2C);
        const uint32_t nvalues = u32(kBuf + 32), nsub = u32(kBuf + 20);
        assert(nvalues >= 10 && nsub == 0);
        std::vector<std::string> names;
        for (uint32_t i = 0;; ++i) {
            const uint32_t s = sys("NtEnumerateValueKey", {cv, i, 0, kBuf, 0x400, kRet});
            if (s == kNoMore) break;
            assert(s == 0);
            names.push_back(wide_at(kBuf + 12, u32(kBuf + 8) / 2));
            assert(u32(kRet) == 12 + u32(kBuf + 8));
        }
        assert(names.size() == nvalues);
        assert(std::is_sorted(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
            auto lo = [](std::string s) { for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); return s; };
            return lo(a) < lo(b);
        }));
        assert(std::find(names.begin(), names.end(), "CurrentBuildNumber") != names.end());
        // Partial class, short and exact buffers, on the first value.
        assert(sys("NtEnumerateValueKey", {cv, 0, 2, kBuf, 4, kRet}) == kTooSmall && u32(kRet) >= 12);
        assert(sys("NtEnumerateValueKey", {cv, 0, 2, kBuf, u32(kRet), kRet}) == 0);
        assert(sys("NtEnumerateValueKey", {cv, 0, 7, kBuf, 64, kRet}) == kBadParam);
        assert(sys("NtEnumerateValueKey", {0x7777770, 0, 0, kBuf, 64, kRet}) == kBadHandle);
        assert(sys("NtEnumerateValueKey", {cv, 0x7FFFFFFF, 0, kBuf, 64, kRet}) == kNoMore);
    }

    // 4. NtEnumerateKey and NtQueryKey on \Registry\Machine\SOFTWARE\Khronos (subkeys OpenCL, Vulkan).
    {
        const uint64_t kh = open_key("\\Registry\\Machine\\SOFTWARE\\Khronos");
        assert(kh != 0);
        // Basic: LastWriteTime, TitleIndex, NameLength, Name.
        assert(sys("NtEnumerateKey", {kh, 0, 0, kBuf, 0x100, kRet}) == 0 && u32(kRet) == 16 + 12);
        assert(u32(kBuf + 12) == 12 && wide_at(kBuf + 16, 6) == "OpenCL" && u64(kBuf) != 0);
        assert(sys("NtEnumerateKey", {kh, 1, 0, kBuf, 0x100, kRet}) == 0 && wide_at(kBuf + 16, 6) == "Vulkan");
        assert(sys("NtEnumerateKey", {kh, 2, 0, kBuf, 0x100, kRet}) == kNoMore);
        assert(sys("NtEnumerateKey", {kh, 0, 0, kBuf, 15, kRet}) == kTooSmall && u32(kRet) == 28);
        assert(sys("NtEnumerateKey", {kh, 0, 0, kBuf, 20, kRet}) == kOverflow && u32(kRet) == 28);
        // Node: ... ClassOffset (-1: no class), ClassLength, NameLength, Name at 24.
        assert(sys("NtEnumerateKey", {kh, 1, 1, kBuf, 0x100, kRet}) == 0 && u32(kRet) == 24 + 12);
        assert(u32(kBuf + 12) == 0xFFFFFFFFu && u32(kBuf + 16) == 0 && u32(kBuf + 20) == 12 &&
               wide_at(kBuf + 24, 6) == "Vulkan");
        // Full on the subkey: OpenCL has one subkey (Vendors) and no values.
        assert(sys("NtEnumerateKey", {kh, 0, 2, kBuf, 0x2C, kRet}) == 0 && u32(kBuf + 20) == 1 && u32(kBuf + 32) == 0);
        assert(u32(kBuf + 24) == 14); // MaxNameLen: "Vendors", in bytes
        assert(sys("NtEnumerateKey", {kh, 0, 3, kBuf, 0x100, kRet}) == kBadParam);
        // NtQueryKey: Basic (own name), Full (counts), Name (full path), Cached (fixed 0x24).
        assert(sys("NtQueryKey", {kh, 0, kBuf, 0x100, kRet}) == 0 && u32(kRet) == 16 + 14);
        assert(u32(kBuf + 12) == 14 && wide_at(kBuf + 16, 7) == "Khronos");
        assert(sys("NtQueryKey", {kh, 2, kBuf, 0x100, kRet}) == 0 && u32(kRet) == 0x2C);
        assert(u32(kBuf + 12) == 0x2C && u32(kBuf + 16) == 0 && u32(kBuf + 20) == 2 && u32(kBuf + 24) == 12 &&
               u32(kBuf + 32) == 0);
        const std::string path = "\\REGISTRY\\MACHINE\\SOFTWARE\\Khronos";
        assert(sys("NtQueryKey", {kh, 3, kBuf, 0x100, kRet}) == 0 && u32(kRet) == 4 + 2 * path.size());
        assert(u32(kBuf) == 2 * path.size() && wide_at(kBuf + 4, path.size()) == path);
        assert(sys("NtQueryKey", {kh, 3, kBuf, 3, kRet}) == kTooSmall && u32(kRet) == 4 + 2 * path.size());
        assert(sys("NtQueryKey", {kh, 3, kBuf, 10, kRet}) == kOverflow && u32(kRet) == 4 + 2 * path.size());
        assert(sys("NtQueryKey", {kh, 4, kBuf, 0x24, kRet}) == 0 && u32(kRet) == 0x24 && u32(kBuf + 12) == 2 &&
               u32(kBuf + 16) == 12 && u32(kBuf + 20) == 0);
        assert(sys("NtQueryKey", {kh, 4, kBuf, 0x23, kRet}) == kTooSmall);
        assert(sys("NtQueryKey", {kh, 9, kBuf, 0x100, kRet}) == kBadParam);
        assert(sys("NtQueryKey", {0x7777770, 0, kBuf, 0x100, kRet}) == kBadHandle);
        assert(sys("NtClose", {kh}) == 0);
    }

    // 5. RootDirectory: a name relative to an open key; a leading backslash is a syntax error; the empty
    //    name reopens the key itself; NULL name too.
    {
        const uint64_t soft = open_key("\\Registry\\Machine\\SOFTWARE");
        assert(soft != 0);
        const uint64_t rel = open_key("Khronos\\OpenCL", soft);
        assert(rel != 0);
        assert(sys("NtQueryKey", {rel, 3, kBuf, 0x100, kRet}) == 0 &&
               wide_at(kBuf + 4, u32(kBuf) / 2) == "\\REGISTRY\\MACHINE\\SOFTWARE\\Khronos\\OpenCL");
        assert(open_key("Vendors", rel) != 0);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("\\Khronos", soft)}) == kSyntax);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("Nothing", soft)}) == kNotFound);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("Khronos", 0x7777770)}) == kBadHandle);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("Khronos", 0x80000002)}) == kBadHandle);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("", soft)}) == 0 && u64(kH) != soft);
        assert(sys("NtClose", {u64(kH)}) == 0);
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("", soft, true)}) == 0);
        assert(sys("NtClose", {u64(kH)}) == 0 && sys("NtClose", {rel}) == 0 && sys("NtClose", {soft}) == 0);
    }

    // 6. Round trip with the Win32 shims: a key and value made with RegCreateKeyExW / RegSetValueExW are
    //    read by NtQueryValueKey; a key made by NtCreateKey is opened by RegOpenKeyExW; one handle works
    //    with both families.
    {
        put_wide(kBuf + 0x400, "SOFTWARE\\MackyNtReg\\Win32Made");
        assert(adv("RegCreateKeyExW", {kHklm, kBuf + 0x400, 0, 0, 0, 0x20006, 0, kH, kDisp}) == 0);
        const uint64_t w32 = u64(kH);
        assert(w32 % 4 == 2 && u32(kDisp) == 1);
        put_wide(kBuf + 0x500, "Answer");
        ex.WriteU32(kBuf + 0x540, 42);
        assert(adv("RegSetValueExW", {w32, kBuf + 0x500, 0, 4, kBuf + 0x540, 4}) == 0);
        put_wide(kBuf + 0x560, "Greeting");
        put_wide(kBuf + 0x580, "hola");
        assert(adv("RegSetValueExW", {w32, kBuf + 0x560, 0, 1, kBuf + 0x580, 10}) == 0);
        const uint64_t nt = open_key("\\Registry\\Machine\\SOFTWARE\\MackyNtReg\\Win32Made");
        assert(nt != 0 && nt != w32);
        assert(query_value(nt, "Answer", 2, 16) == 0 && u32(kBuf + 4) == 4 && u32(kBuf + 12) == 42);
        assert(query_value(nt, "greeting", 2, 64) == 0 && u32(kBuf + 8) == 10 && wide_at(kBuf + 12, 4) == "hola");
        assert(query_value(w32, "Answer", 2, 16) == 0 && u32(kBuf + 12) == 42); // the Win32 handle in an NT call
        // NT -> Win32: NtCreateKey creates (disposition 1), then opens (2); RegOpenKeyExW finds it, and the NT
        // handle itself is a valid HKEY.
        const std::string made = "\\Registry\\Machine\\SOFTWARE\\MackyNtReg\\NtMade\\Deeper";
        assert(sys("NtCreateKey", {kH, 0xF003F, set_oa(made), 0, 0, 0, kDisp}) == 0 && u32(kDisp) == 1);
        const uint64_t created = u64(kH);
        assert(created % 4 == 2);
        assert(sys("NtCreateKey", {kH2, 0xF003F, set_oa(made), 0, 0, 0, kDisp}) == 0 && u32(kDisp) == 2 && u64(kH2) != created);
        assert(sys("NtClose", {u64(kH2)}) == 0);
        put_wide(kBuf + 0x400, "SOFTWARE\\MackyNtReg\\NtMade\\Deeper");
        assert(adv("RegOpenKeyExW", {kHklm, kBuf + 0x400, 0, 0x20019, kH2}) == 0);
        assert(adv("RegCloseKey", {u64(kH2)}) == 0);
        ex.WriteU32(kBuf + 0x540, 7);
        assert(adv("RegSetValueExW", {created, kBuf + 0x500, 0, 4, kBuf + 0x540, 4}) == 0); // an NT handle in a Win32 call
        assert(query_value(created, "Answer", 2, 16) == 0 && u32(kBuf + 12) == 7);
        // Enumerating the parent shows both keys.
        const uint64_t parent = open_key("\\Registry\\Machine\\SOFTWARE\\MackyNtReg");
        assert(sys("NtEnumerateKey", {parent, 0, 0, kBuf, 0x100, kRet}) == 0 && wide_at(kBuf + 16, 6) == "NtMade");
        assert(sys("NtEnumerateKey", {parent, 1, 0, kBuf, 0x100, kRet}) == 0 && wide_at(kBuf + 16, 9) == "Win32Made");
        // HKCU is the local user's SID; .Default is HKU.
        put_wide(kBuf + 0x400, "Software\\MackyNtReg");
        assert(adv("RegCreateKeyExW", {kHkcu, kBuf + 0x400, 0, 0, 0, 0x20006, 0, kH, 0}) == 0);
        assert(adv("RegSetValueExW", {u64(kH), kBuf + 0x500, 0, 4, kBuf + 0x540, 4}) == 0);
        assert(adv("RegCloseKey", {u64(kH)}) == 0);
        const uint64_t user = open_key("\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\MackyNtReg");
        assert(user != 0 && query_value(user, "Answer", 2, 16) == 0 && u32(kBuf + 12) == 7);
        assert(sys("NtQueryKey", {user, 3, kBuf, 0x100, kRet}) == 0 &&
               wide_at(kBuf + 4, u32(kBuf) / 2) == "\\REGISTRY\\USER\\S-1-5-21-0-0-0-1000\\Software\\MackyNtReg");
        assert(sys("NtOpenKey", {kH, 0x20019, set_oa("\\Registry\\User\\S-1-5-21-9-9-9-9\\Software")}) == kNotFound);
        for (uint64_t h : {nt, created, parent, user}) assert(sys("NtClose", {h}) == 0);
        assert(adv("RegCloseKey", {w32}) == 0);
    }

    // 7. Closing: NtClose, kernel32 CloseHandle and RegCloseKey all close a key handle, once; kernel-object
    //    handles are untouched by any of it.
    {
        const uint64_t a = open_key(kCv), b = open_key(kCv), d = open_key(kCv);
        assert(sys("NtClose", {a}) == 0 && sys("NtClose", {a}) == kBadHandle);
        assert(query_value(a, "CurrentBuildNumber", 2, 64) == kBadHandle && query_value(b, "CurrentBuildNumber", 2, 64) == 0);
        assert(adv("RegCloseKey", {b}) == 0 && sys("NtClose", {b}) == kBadHandle);
        assert(ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "CloseHandle"), {d}) == 1);
        assert(query_value(d, "CurrentBuildNumber", 2, 64) == kBadHandle);
        assert(sys("NtClose", {0x1002 + 4 * 100000}) == kBadHandle);
        assert(sys("NtCreateEvent", {kH, 0x1F0003, 0, 0, 0}) == 0 && u64(kH) % 4 == 0);
        assert(sys("NtClose", {u64(kH)}) == 0 && sys("NtClose", {cv}) == 0);
    }
    std::cout << "[x64_hybrid] NT registry (open/create, query value, enumerate, query key, RootDirectory, Win32 round trip) OK"
              << std::endl;
}

// ---- SYSTEMTIME / FILETIME family and time zones (x64_time.cpp) ----
// Calls the functions the way a guest that resolves them by hash does: through the export tables of
// the synthetic kernel32 / kernelbase / ntdll (FindExport) with CallGuest, so the Windows x64 ABI,
// the exports and the shims are exercised together.
namespace tt {

constexpr uint64_t kBufBase = 0x30000; // scratch (0x4000 bytes)
constexpr uint64_t kIn = kBufBase, kIn2 = kBufBase + 0x40, kOut = kBufBase + 0x80, kOut2 = kBufBase + 0xC0;
constexpr uint64_t kTzi = kBufBase + 0x200, kDyn = kBufBase + 0x400;
constexpr uint32_t kErrInvalid = 87, kErrPrivilege = 1314;

struct ST { uint16_t y, mo, dow, d, h, mi, s, ms; };
struct Rule { uint16_t mo, dow, nth, h; }; // yearly rule at hour:00:00

// Independent of x64_time.cpp: host timegm (1970-based) shifted to the 1601 epoch.
uint64_t Ft(int y, int mo, int d, int h = 0, int mi = 0, int s = 0, int ms = 0) {
    struct tm t {};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = h; t.tm_min = mi; t.tm_sec = s;
    const int64_t secs = static_cast<int64_t>(timegm(&t)) + 11644473600ll;
    return static_cast<uint64_t>(secs) * 10000000ull + static_cast<uint64_t>(ms) * 10000ull;
}

struct Env {
    X64HybridExecutor ex;
    uint64_t kernel32 = 0, kernelbase = 0, ntdll = 0;
    explicit Env(std::optional<macky::X64TimeZone> zone = std::nullopt, uint64_t origin = 0) {
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        assert(ex.MapRegion(kBufBase, 0x4000, "time scratch"));
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        if (origin) ex.SetFileTimeOrigin(origin);
        if (zone) macky::RegisterX64TimeShims(ex, zone);
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flush the loader tables
        kernel32 = ex.LoaderModuleBase("kernel32.dll");
        kernelbase = ex.LoaderModuleBase("kernelbase.dll");
        ntdll = ex.LoaderModuleBase("ntdll.dll");
    }
    uint64_t Fn(const char* dll, const char* name) {
        const std::string d = dll;
        const uint64_t f = FindExport(ex, d == "ntdll.dll" ? ntdll : (d == "kernelbase.dll" ? kernelbase : kernel32), name);
        assert(f != 0);
        return f;
    }
    uint64_t K(const char* name, std::initializer_list<uint64_t> a) { return ex.CallGuest(Fn("kernelbase.dll", name), a); }
    uint64_t K32(const char* name, std::initializer_list<uint64_t> a) { return ex.CallGuest(Fn("kernel32.dll", name), a); }
    uint64_t N(const char* name, std::initializer_list<uint64_t> a) { return ex.CallGuest(Fn("ntdll.dll", name), a); }
    uint32_t Err() { uint32_t v = 0; assert(ex.ReadU32(X64HybridExecutor::kTebVa + 0x68, v)); return v; }
    void ClearErr() { assert(ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0)); }
    void Put(uint64_t va, ST s) { assert(ex.WriteMem(va, &s, 16)); }
    ST Get(uint64_t va) { ST s{}; assert(ex.ReadMem(va, &s, 16)); return s; }
    void PutU64(uint64_t va, uint64_t v) { assert(ex.WriteU64(va, v)); }
    uint64_t GetU64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    // SystemTimeToFileTime: TRUE -> *ft set; FALSE -> ERROR_INVALID_PARAMETER.
    bool ToFt(ST s, uint64_t* ft) {
        Put(kIn, s);
        ClearErr();
        const uint64_t r = K("SystemTimeToFileTime", {kIn, kOut});
        if (r) { *ft = GetU64(kOut); assert(r == 1 && Err() == 0); return true; }
        assert(Err() == kErrInvalid);
        return false;
    }
    bool FromFt(uint64_t ft, ST* s) {
        PutU64(kIn, ft);
        ClearErr();
        const uint64_t r = K("FileTimeToSystemTime", {kIn, kOut});
        if (r) { *s = Get(kOut); assert(r == 1 && Err() == 0); return true; }
        assert(Err() == kErrInvalid);
        return false;
    }
};

bool Eq(const ST& a, const ST& b) { return std::memcmp(&a, &b, sizeof(ST)) == 0; }
bool Eq(const ST& a, int y, int mo, int dow, int d, int h, int mi, int s, int ms) {
    return a.y == y && a.mo == mo && a.dow == dow && a.d == d && a.h == h && a.mi == mi && a.s == s && a.ms == ms;
}

// A zone written by hand (not from the host), TIME_ZONE_INFORMATION style.
macky::X64TimeZone MakeZone(int bias, int dbias, Rule dst_start, Rule std_start, const char16_t* sname, const char16_t* dname) {
    macky::X64TimeZone z;
    z.bias = bias; z.standard_bias = 0; z.daylight_bias = dbias;
    z.standard_name = sname; z.daylight_name = dname; z.key_name = u"Test/Zone";
    z.daylight_date.month = dst_start.mo; z.daylight_date.day_of_week = dst_start.dow;
    z.daylight_date.day = dst_start.nth; z.daylight_date.hour = dst_start.h;
    z.standard_date.month = std_start.mo; z.standard_date.day_of_week = std_start.dow;
    z.standard_date.day = std_start.nth; z.standard_date.hour = std_start.h;
    return z;
}
macky::X64TimeZone NewYork() { return MakeZone(300, -60, {3, 0, 2, 2}, {11, 0, 1, 2}, u"EST", u"EDT"); }
macky::X64TimeZone Sydney() { return MakeZone(-600, -60, {10, 0, 1, 2}, {4, 0, 1, 3}, u"AEST", u"AEDT"); }

void PutTzi(Env& e, uint64_t va, const macky::X64TimeZone& z) {
    auto date = [](uint8_t* b, const macky::X64SystemTime& d) {
        const uint16_t v[8] = {d.year, d.month, d.day_of_week, d.day, d.hour, d.minute, d.second, d.milliseconds};
        std::memcpy(b, v, 16);
    };
    uint8_t b[172] = {};
    std::memcpy(b, &z.bias, 4);
    std::memcpy(b + 4, z.standard_name.data(), 2 * z.standard_name.size());
    date(b + 68, z.standard_date);
    std::memcpy(b + 84, &z.standard_bias, 4);
    std::memcpy(b + 88, z.daylight_name.data(), 2 * z.daylight_name.size());
    date(b + 152, z.daylight_date);
    std::memcpy(b + 168, &z.daylight_bias, 4);
    assert(e.ex.WriteMem(va, b, 172));
}

} // namespace tt

void TestTimeConversions() {
    using namespace tt;
    Env e;
    uint64_t ft = 0;
    ST s{};

    // SystemTimeToFileTime: known values (1970..2100 rows are also checked against host timegm).
    struct Row { ST in; uint64_t ft; };
    const Row rows[] = {
        {{1601, 1, 0, 1, 0, 0, 0, 0}, 0ull},                                   // the FILETIME epoch
        {{1601, 1, 0, 1, 0, 0, 0, 1}, 10000ull},                               // 1 ms
        {{1970, 1, 0, 1, 0, 0, 0, 0}, 116444736000000000ull},                  // Unix epoch
        {{2000, 1, 0, 1, 0, 0, 0, 0}, 125911584000000000ull},
        {{2000, 2, 0, 29, 0, 0, 0, 0}, 125962560000000000ull},                 // leap day (divisible by 400)
        {{2000, 2, 0, 29, 12, 34, 56, 789}, 125963012967890000ull},
        {{2000, 3, 0, 1, 0, 0, 0, 0}, 125962560000000000ull + 864000000000ull},
        {{2024, 2, 0, 29, 0, 0, 0, 0}, 133536384000000000ull},                 // leap day (divisible by 4)
        {{2026, 7, 0, 1, 0, 0, 0, 0}, 134273376000000000ull},
        {{2026, 11, 0, 30, 12, 0, 0, 0}, 134405136000000000ull},
        {{9999, 12, 0, 31, 23, 59, 59, 999}, 2650467743999990000ull},
        {{30828, 9, 0, 14, 2, 48, 5, 477}, 0x7FFFFFFFFFFFFFFFull / 10000 * 10000}, // last valid millisecond
    };
    for (const Row& r : rows) {
        assert(e.ToFt(r.in, &ft) && ft == r.ft);
        if (r.in.y >= 1970 && r.in.y <= 2100) assert(Ft(r.in.y, r.in.mo, r.in.d, r.in.h, r.in.mi, r.in.s, r.in.ms) == r.ft);
    }
    // wDayOfWeek is ignored on input (any value), whatever the real weekday is.
    assert(e.ToFt({2000, 2, 7, 29, 0, 0, 0, 0}, &ft) && ft == 125962560000000000ull);
    assert(e.ToFt({2000, 2, 65535, 29, 0, 0, 0, 0}, &ft) && ft == 125962560000000000ull);
    // Leap years: 1900 and 2100 are not leap, 2000 and 2024 are; 1601 is not.
    assert(!e.ToFt({1900, 2, 0, 29, 0, 0, 0, 0}, &ft));
    assert(e.ToFt({1900, 2, 0, 28, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({2100, 2, 0, 29, 0, 0, 0, 0}, &ft) && !e.ToFt({2023, 2, 0, 29, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({1601, 2, 0, 29, 0, 0, 0, 0}, &ft) && e.ToFt({1604, 2, 0, 29, 0, 0, 0, 0}, &ft));
    // Every other field, one past its limit.
    assert(!e.ToFt({1600, 12, 0, 31, 23, 59, 59, 999}, &ft));
    assert(!e.ToFt({2026, 0, 0, 1, 0, 0, 0, 0}, &ft) && !e.ToFt({2026, 13, 0, 1, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({2026, 1, 0, 0, 0, 0, 0, 0}, &ft) && !e.ToFt({2026, 1, 0, 32, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({2026, 4, 0, 31, 0, 0, 0, 0}, &ft) && e.ToFt({2026, 4, 0, 30, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({2026, 1, 0, 1, 24, 0, 0, 0}, &ft) && e.ToFt({2026, 1, 0, 1, 23, 0, 0, 0}, &ft));
    assert(!e.ToFt({2026, 1, 0, 1, 0, 60, 0, 0}, &ft) && !e.ToFt({2026, 1, 0, 1, 0, 0, 60, 0}, &ft));
    assert(!e.ToFt({2026, 1, 0, 1, 0, 0, 0, 1000}, &ft));
    // One millisecond past the largest FILETIME, and years that would overflow it.
    assert(!e.ToFt({30828, 9, 0, 14, 2, 48, 5, 478}, &ft) && !e.ToFt({30829, 1, 0, 1, 0, 0, 0, 0}, &ft));
    assert(!e.ToFt({65535, 12, 0, 31, 23, 59, 59, 999}, &ft));
    // A failed conversion does not touch the output.
    e.PutU64(kOut, 0xDEADBEEFull);
    e.Put(kIn, {2026, 13, 0, 1, 0, 0, 0, 0});
    assert(e.K("SystemTimeToFileTime", {kIn, kOut}) == 0 && e.GetU64(kOut) == 0xDEADBEEFull);

    // FileTimeToSystemTime: values and weekday (computed on output).
    struct Back { uint64_t ft; ST out; };
    const Back back[] = {
        {0ull, {1601, 1, 1, 1, 0, 0, 0, 0}},                                    // Monday
        {116444736000000000ull, {1970, 1, 4, 1, 0, 0, 0, 0}},                   // Thursday
        {125911584000000000ull, {2000, 1, 6, 1, 0, 0, 0, 0}},                   // Saturday
        {125962560000000000ull, {2000, 2, 2, 29, 0, 0, 0, 0}},                  // Tuesday
        {133536384000000000ull, {2024, 2, 4, 29, 0, 0, 0, 0}},                  // Thursday
        {134405136000000000ull, {2026, 11, 1, 30, 12, 0, 0, 0}},                // Monday
        {134405136000009999ull, {2026, 11, 1, 30, 12, 0, 0, 0}},                // sub-millisecond ticks truncate
        {134405136000010000ull, {2026, 11, 1, 30, 12, 0, 0, 1}},
        {2650467743999990000ull, {9999, 12, 5, 31, 23, 59, 59, 999}},           // Friday
        {0x7FFFFFFFFFFFFFFFull, {30828, 9, 4, 14, 2, 48, 5, 477}},              // largest valid, Thursday
    };
    for (const Back& b : back) { const bool ok = e.FromFt(b.ft, &s); if (!ok || !Eq(s, b.out)) std::printf("FT %llu -> %d %u-%u-%u dow %u %u:%u:%u.%u\n", (unsigned long long)b.ft, ok, s.y, s.mo, s.d, s.dow, s.h, s.mi, s.s, s.ms); assert(ok && Eq(s, b.out)); }
    // Day of week and date over a century (weekly steps), against host gmtime.
    for (int days = 0; days < 36600; days += 7) {
        const uint64_t t = Ft(1970, 1, 1) + static_cast<uint64_t>(days) * 864000000000ull + 3600ull * 10000000ull * 5;
        assert(e.FromFt(t, &s));
        const time_t unix_secs = static_cast<time_t>(t / 10000000ull) - 11644473600ll;
        struct tm g {};
        gmtime_r(&unix_secs, &g);
        assert(s.y == g.tm_year + 1900 && s.mo == g.tm_mon + 1 && s.d == g.tm_mday && s.dow == g.tm_wday && s.h == 5);
    }
    // >= 0x8000000000000000 fails with ERROR_INVALID_PARAMETER and leaves the output alone.
    for (uint64_t bad : {0x8000000000000000ull, 0x8000000000000001ull, 0xFFFFFFFFFFFFFFFFull}) {
        e.PutU64(kOut, 0);
        e.PutU64(kOut + 8, 0);
        assert(!e.FromFt(bad, &s) && e.GetU64(kOut) == 0 && e.GetU64(kOut + 8) == 0);
    }

    // Round trips: FILETIME -> SYSTEMTIME -> FILETIME for millisecond-aligned values (random, then
    // around leap days and year ends).
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 400; ++i) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const uint64_t t = (seed >> 1) % 0x7FFFFFFFFFFFFFFFull / 10000 * 10000;
        ST again{};
        assert(e.FromFt(t, &s) && e.ToFt(s, &ft) && ft == t);
        assert(e.FromFt(ft, &again) && Eq(again, s));
    }
    for (uint64_t t : {Ft(2000, 2, 28, 23, 59, 59, 999), Ft(2000, 2, 29), Ft(2000, 12, 31, 23, 59, 59, 999), Ft(2001, 1, 1),
                       Ft(2024, 2, 29, 23, 59, 59, 999), Ft(2100, 2, 28, 23, 59, 59, 999), Ft(2100, 3, 1)}) {
        assert(e.FromFt(t, &s) && e.ToFt(s, &ft) && ft == t);
    }

    // CompareFileTime: unsigned order, returns -1 / 0 / 1.
    auto cmp = [&](uint64_t a, uint64_t b) {
        e.PutU64(kIn, a);
        e.PutU64(kIn2, b);
        return static_cast<int32_t>(e.K("CompareFileTime", {kIn, kIn2}));
    };
    assert(cmp(5, 7) == -1 && cmp(7, 5) == 1 && cmp(5, 5) == 0);
    assert(cmp(0x100000000ull, 0xFFFFFFFFull) == 1);                         // the high part decides
    assert(cmp(0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull) == 1);          // unsigned, not signed

    // SetSystemTime / SetLocalTime: validated, then refused (no SeSystemtimePrivilege).
    for (const char* f : {"SetSystemTime", "SetLocalTime"}) {
        e.Put(kIn, {2026, 11, 0, 30, 12, 0, 0, 0});
        e.ClearErr();
        assert(e.K(f, {kIn}) == 0 && e.Err() == kErrPrivilege);
        e.Put(kIn, {2026, 2, 0, 30, 12, 0, 0, 0}); // Feb 30
        e.ClearErr();
        assert(e.K(f, {kIn}) == 0 && e.Err() == kErrInvalid);
    }
    // The family is exported by kernel32 and kernelbase alike, the Rtl* ones by ntdll.
    for (const char* f : {"GetSystemTime", "GetLocalTime", "SystemTimeToFileTime", "FileTimeToSystemTime", "FileTimeToLocalFileTime",
                          "LocalFileTimeToFileTime", "CompareFileTime", "GetTimeZoneInformation", "GetDynamicTimeZoneInformation",
                          "SystemTimeToTzSpecificLocalTime", "TzSpecificLocalTimeToSystemTime", "GetSystemTimePreciseAsFileTime"}) {
        assert(e.Fn("kernel32.dll", f) != 0 && e.Fn("kernelbase.dll", f) != 0);
    }
    for (const char* f : {"RtlTimeToTimeFields", "RtlTimeFieldsToTime", "RtlLocalTimeToSystemTime", "RtlSystemTimeToLocalTime",
                          "NtQuerySystemTime", "ZwQuerySystemTime"}) {
        assert(e.Fn("ntdll.dll", f) != 0);
    }
    std::cout << "[x64_hybrid] SYSTEMTIME/FILETIME conversions (epochs, leap years, weekday, validation, errors, round trips) OK" << std::endl;
}

void TestTimeClockAndZones() {
    using namespace tt;
    // The origin of a fresh executor is the host's wall clock (a plausible present).
    {
        X64HybridExecutor probe;
        const uint64_t host = X64HybridExecutor::HostFileTimeNow();
        assert(probe.FileTimeOrigin() <= host && host - probe.FileTimeOrigin() < 60ull * 10000000ull);
        assert(probe.FileTimeOrigin() > Ft(2025, 1, 1));
    }
    // Clock pinned at an exact second, so every call below lands in the same millisecond.
    const uint64_t kOrigin = Ft(2026, 7, 1, 12, 30, 15);
    Env e(NewYork(), kOrigin);

    // One clock: GetSystemTime == FileTimeToSystemTime(GetSystemTimeAsFileTime()) == Precise ==
    // NtQuerySystemTime == KUSER_SHARED_DATA.SystemTime (up to its refresh interval).
    ST s{}, s2{};
    e.K("GetSystemTimeAsFileTime", {kIn});
    const uint64_t ft_a = e.GetU64(kIn);
    e.K("GetSystemTime", {kOut});
    s = e.Get(kOut);
    e.K("GetSystemTimePreciseAsFileTime", {kIn2});
    const uint64_t ft_b = e.GetU64(kIn2);
    assert(ft_a >= kOrigin && ft_a < ft_b && ft_b - ft_a < 10000); // within one millisecond
    assert(e.FromFt(ft_a, &s2) && Eq(s, s2) && Eq(s, 2026, 7, 3, 1, 12, 30, 15, 0));
    assert(e.N("NtQuerySystemTime", {kIn}) == 0); // the real syscall stub
    const uint64_t ft_nt = e.GetU64(kIn);
    assert(ft_nt > ft_b && ft_nt - ft_b < 10000);
    // NtQueryPerformanceCounter (syscall 0x18) reads the same 10 MHz virtual counter as QueryPerformanceCounter
    // (VirtualMicros() * 10) and returns the same frequency as QueryPerformanceFrequency.
    {
        const uint64_t qpc = e.ex.VirtualMicros() * 10; // what QueryPerformanceCounter returns at this point
        e.PutU64(kOut, 0);
        assert(e.N("NtQueryPerformanceCounter", {kIn2, kOut}) == 0);
        const uint64_t nt = e.GetU64(kIn2);
        assert(e.GetU64(kOut) == 10000000ull && nt > qpc && nt - qpc < 10000);
        assert(e.N("NtQueryPerformanceCounter", {kIn2, 0}) == 0 && e.GetU64(kIn2) > nt); // Frequency is optional
        assert(e.N("NtQueryPerformanceCounter", {0, kOut}) == 0xC0000005u);              // Counter is not
        assert(e.Fn("ntdll.dll", "NtQueryPerformanceCounter") != 0);
    }
    {
        e.PutU64(kIn, ft_nt);
        e.N("RtlTimeToTimeFields", {kIn, kOut});
        uint16_t tf[8];
        assert(e.ex.ReadMem(kOut, tf, 16));
        // TIME_FIELDS: Year Month Day Hour Minute Second Milliseconds Weekday
        assert(tf[0] == 2026 && tf[1] == 7 && tf[2] == 1 && tf[3] == 12 && tf[4] == 30 && tf[5] == 15 && tf[6] == 0 && tf[7] == 3);
        e.PutU64(kIn2, 0);
        assert(e.N("RtlTimeFieldsToTime", {kOut, kIn2}) == 1 && e.GetU64(kIn2) == ft_nt / 10000 * 10000);
        tf[1] = 13; // invalid month: FALSE, output untouched
        assert(e.ex.WriteMem(kOut, tf, 16));
        e.PutU64(kIn2, 77);
        assert(e.N("RtlTimeFieldsToTime", {kOut, kIn2}) == 0 && e.GetU64(kIn2) == 77);
        tf[1] = 7;
        tf[0] = 1600;
        assert(e.ex.WriteMem(kOut, tf, 16) && e.N("RtlTimeFieldsToTime", {kOut, kIn2}) == 0);
    }
    // KUSER_SHARED_DATA.SystemTime (KSYSTEM_TIME at 0x14) trails the clock by at most its refresh.
    uint64_t kuser = 0;
    assert(e.ex.ReadU64(X64HybridExecutor::kUserSharedData + 0x14, kuser));
    assert(kuser >= kOrigin && kuser <= ft_nt && ft_nt - kuser < 10000);
    uint32_t hi1 = 0, hi2 = 0;
    assert(e.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x18, hi1) && e.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x1C, hi2));
    assert(hi1 == hi2 && hi1 == static_cast<uint32_t>(kuser >> 32));
    // Strictly increasing across reads.
    uint64_t prev = 0;
    for (int i = 0; i < 20; ++i) {
        e.K("GetSystemTimeAsFileTime", {kIn});
        assert(e.GetU64(kIn) > prev);
        prev = e.GetU64(kIn);
    }

    // New York in July is EDT; KUSER publishes TimeZoneBias (100 ns) and TimeZoneId.
    {
        uint64_t bias = 0;
        uint32_t id = 0;
        assert(e.ex.ReadU64(X64HybridExecutor::kUserSharedData + 0x20, bias) && e.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x240, id));
        assert(static_cast<int64_t>(bias) == 240ll * 600000000ll && id == 2);
    }
    // GetLocalTime = GetSystemTime - 4 h; the file-time conversions use the bias in force now.
    e.K("GetLocalTime", {kOut});
    assert(Eq(e.Get(kOut), 2026, 7, 3, 1, 8, 30, 15, 0));
    const uint64_t t0 = Ft(2026, 1, 15, 12);
    e.PutU64(kIn, t0);
    assert(e.K("FileTimeToLocalFileTime", {kIn, kOut}) == 1 && e.GetU64(kOut) == t0 - 240ull * 600000000ull); // now is EDT
    assert(e.K("LocalFileTimeToFileTime", {kOut, kOut2}) == 1 && e.GetU64(kOut2) == t0);
    e.PutU64(kIn, 0x7000000000000000ull);
    assert(e.N("RtlSystemTimeToLocalTime", {kIn, kOut}) == 0 && e.GetU64(kOut) == 0x7000000000000000ull - 240ull * 600000000ull);
    assert(e.N("RtlLocalTimeToSystemTime", {kOut, kOut2}) == 0 && e.GetU64(kOut2) == 0x7000000000000000ull);

    // GetTimeZoneInformation / GetDynamicTimeZoneInformation.
    {
        assert(e.K("GetTimeZoneInformation", {kTzi}) == 2); // TIME_ZONE_ID_DAYLIGHT
        uint8_t b[172];
        assert(e.ex.ReadMem(kTzi, b, 172));
        int32_t bias, sb, db;
        std::memcpy(&bias, b, 4);
        std::memcpy(&sb, b + 84, 4);
        std::memcpy(&db, b + 168, 4);
        assert(bias == 300 && sb == 0 && db == -60);
        assert(std::memcmp(b + 4, u"EST\0", 8) == 0 && std::memcmp(b + 88, u"EDT\0", 8) == 0);
        uint16_t sd[8], dd[8];
        std::memcpy(sd, b + 68, 16);
        std::memcpy(dd, b + 152, 16);
        assert(sd[0] == 0 && sd[1] == 11 && sd[2] == 0 && sd[3] == 1 && sd[4] == 2); // 1st Sunday Nov 02:00
        assert(dd[0] == 0 && dd[1] == 3 && dd[2] == 0 && dd[3] == 2 && dd[4] == 2);  // 2nd Sunday Mar 02:00
        assert(e.K("GetDynamicTimeZoneInformation", {kDyn}) == 2);
        uint8_t d[432];
        assert(e.ex.ReadMem(kDyn, d, 432));
        assert(std::memcmp(d, b, 172) == 0 && std::memcmp(d + 172, u"Test/Zone\0", 20) == 0 && d[428] == 0);
    }

    // SystemTimeToTzSpecificLocalTime / TzSpecificLocalTimeToSystemTime around the transitions.
    PutTzi(e, kTzi, NewYork());
    auto to_local = [&](uint64_t tzi, ST utc, ST* local) {
        e.Put(kIn, utc);
        e.ClearErr();
        const uint64_t r = e.K("SystemTimeToTzSpecificLocalTime", {tzi, kIn, kOut});
        if (r) *local = e.Get(kOut); else assert(e.Err() == kErrInvalid);
        return r != 0;
    };
    auto to_utc = [&](uint64_t tzi, ST local, ST* utc) {
        e.Put(kIn, local);
        e.ClearErr();
        const uint64_t r = e.K("TzSpecificLocalTimeToSystemTime", {tzi, kIn, kOut});
        if (r) *utc = e.Get(kOut); else assert(e.Err() == kErrInvalid);
        return r != 0;
    };
    ST l{};
    assert(to_local(kTzi, {2026, 3, 0, 8, 6, 59, 59, 0}, &l) && Eq(l, 2026, 3, 0, 8, 1, 59, 59, 0));    // last EST second
    assert(to_local(kTzi, {2026, 3, 0, 8, 7, 0, 0, 0}, &l) && Eq(l, 2026, 3, 0, 8, 3, 0, 0, 0));       // EDT begins
    assert(to_local(kTzi, {2026, 11, 0, 1, 5, 59, 59, 0}, &l) && Eq(l, 2026, 11, 0, 1, 1, 59, 59, 0));  // last EDT second
    assert(to_local(kTzi, {2026, 11, 0, 1, 6, 0, 0, 0}, &l) && Eq(l, 2026, 11, 0, 1, 1, 0, 0, 0));     // EST begins
    assert(to_local(kTzi, {2026, 1, 0, 1, 0, 0, 0, 0}, &l) && Eq(l, 2025, 12, 3, 31, 19, 0, 0, 0));    // across the year; weekday recomputed
    assert(to_local(kTzi, {2026, 7, 0, 4, 20, 0, 0, 0}, &l) && Eq(l, 2026, 7, 6, 4, 16, 0, 0, 0));
    assert(to_local(0, {2026, 7, 0, 4, 20, 0, 0, 0}, &l) && Eq(l, 2026, 7, 6, 4, 16, 0, 0, 0));        // NULL zone = the current one
    assert(!to_local(kTzi, {2026, 2, 0, 29, 0, 0, 0, 0}, &l) && !to_local(kTzi, {1600, 1, 0, 1, 0, 0, 0, 0}, &l));
    assert(to_utc(kTzi, {2026, 7, 0, 4, 12, 0, 0, 0}, &l) && Eq(l, 2026, 7, 6, 4, 16, 0, 0, 0));
    assert(to_utc(kTzi, {2026, 1, 0, 15, 12, 0, 0, 0}, &l) && Eq(l, 2026, 1, 4, 15, 17, 0, 0, 0));
    assert(to_utc(kTzi, {2026, 11, 0, 1, 1, 30, 0, 0}, &l) && Eq(l, 2026, 11, 0, 1, 5, 30, 0, 0));     // repeated hour: first (EDT)
    assert(to_utc(kTzi, {2026, 3, 0, 8, 2, 30, 0, 0}, &l) && Eq(l, 2026, 3, 0, 8, 6, 30, 0, 0));       // skipped hour: EDT bias
    assert(to_utc(0, {2026, 7, 0, 4, 12, 0, 0, 0}, &l) && Eq(l, 2026, 7, 6, 4, 16, 0, 0, 0));
    assert(!to_utc(kTzi, {2026, 13, 0, 1, 0, 0, 0, 0}, &l));
    // Round trip over a whole year in 3-hour steps (starting at :00, none lands in the repeated hour).
    for (uint64_t t = Ft(2026, 1, 1, 7); t < Ft(2027, 1, 1); t += 3ull * 3600 * 10000000ull) {
        ST u{}, loc{}, again{};
        assert(e.FromFt(t, &u) && to_local(kTzi, u, &loc) && to_utc(kTzi, loc, &again) && Eq(again, u));
    }
    // Southern hemisphere (DST spans the new year): Sydney, DST from first Sunday Oct to first Sunday Apr.
    PutTzi(e, kTzi, Sydney());
    assert(to_local(kTzi, {2026, 1, 0, 1, 0, 0, 0, 0}, &l) && Eq(l, 2026, 1, 4, 1, 11, 0, 0, 0));       // AEDT
    assert(to_local(kTzi, {2026, 7, 0, 1, 0, 0, 0, 0}, &l) && Eq(l, 2026, 7, 3, 1, 10, 0, 0, 0));       // AEST
    assert(to_local(kTzi, {2026, 4, 0, 4, 15, 59, 59, 0}, &l) && Eq(l, 2026, 4, 0, 5, 2, 59, 59, 0));   // last AEDT second
    assert(to_local(kTzi, {2026, 4, 0, 4, 16, 0, 0, 0}, &l) && Eq(l, 2026, 4, 0, 5, 2, 0, 0, 0));       // AEST begins
    assert(to_local(kTzi, {2026, 10, 0, 3, 15, 59, 59, 0}, &l) && Eq(l, 2026, 10, 0, 4, 1, 59, 59, 0)); // last AEST second
    assert(to_local(kTzi, {2026, 10, 0, 3, 16, 0, 0, 0}, &l) && Eq(l, 2026, 10, 0, 4, 3, 0, 0, 0));     // AEDT begins
    assert(to_utc(kTzi, {2026, 1, 0, 1, 11, 0, 0, 0}, &l) && Eq(l, 2026, 1, 4, 1, 0, 0, 0, 0));
    assert(to_utc(kTzi, {2026, 7, 0, 1, 10, 0, 0, 0}, &l) && Eq(l, 2026, 7, 3, 1, 0, 0, 0, 0));

    // Outside DST the clock-driven answers change with the pinned clock: January in New York.
    {
        Env w(NewYork(), Ft(2026, 1, 15, 17));
        assert(w.K("GetTimeZoneInformation", {kTzi}) == 1); // TIME_ZONE_ID_STANDARD
        w.K("GetLocalTime", {kOut});
        assert(Eq(w.Get(kOut), 2026, 1, 4, 15, 12, 0, 0, 0));
        uint64_t bias = 0;
        assert(w.ex.ReadU64(X64HybridExecutor::kUserSharedData + 0x20, bias) && static_cast<int64_t>(bias) == 300ll * 600000000ll);
    }
    // A zone without DST answers TIME_ZONE_ID_UNKNOWN (0), as Windows does.
    {
        macky::X64TimeZone bogota = tt::MakeZone(300, 0, {0, 0, 0, 0}, {0, 0, 0, 0}, u"COT", u"COT");
        Env w(bogota, kOrigin);
        assert(w.K("GetTimeZoneInformation", {kTzi}) == 0);
        w.K("GetLocalTime", {kOut});
        assert(Eq(w.Get(kOut), 2026, 7, 3, 1, 7, 30, 15, 0));
    }
    std::cout << "[x64_hybrid] clock + KUSER_SHARED_DATA + time zones (GetTimeZoneInformation, Tz-specific conversions, DST rules) OK" << std::endl;
}

// X64TimeZoneFromHost: bias, names and DST rules from whatever zone the host is set to (TZ).
void TestHostTimeZone() {
    using namespace tt;
    const char* old = std::getenv("TZ");
    const std::string saved = old ? old : "";
    auto with_tz = [](const char* name) {
        setenv("TZ", name, 1);
        tzset();
        return macky::X64TimeZoneFromHost(2026);
    };
    auto rule = [](const macky::X64SystemTime& r, int mo, int dow, int nth, int h) {
        return r.year == 0 && r.month == mo && r.day_of_week == dow && r.day == nth && r.hour == h && r.minute == 0 && r.second == 0 &&
               r.milliseconds == 0;
    };
    {
        const macky::X64TimeZone z = with_tz("America/New_York");
        assert(z.bias == 300 && z.standard_bias == 0 && z.daylight_bias == -60);
        assert(z.standard_name == u"EST" && z.daylight_name == u"EDT" && z.key_name == u"America/New_York");
        assert(rule(z.daylight_date, 3, 0, 2, 2) && rule(z.standard_date, 11, 0, 1, 2));
        assert(macky::X64TimeZoneIdAt(z, Ft(2026, 7, 1)) == 2 && macky::X64TimeZoneIdAt(z, Ft(2026, 1, 1)) == 1);
        int32_t tb = 0;
        macky::X64TimeZoneIdAt(z, Ft(2026, 3, 8, 7), &tb);
        assert(tb == 240);
        macky::X64TimeZoneIdAt(z, Ft(2026, 3, 8, 6, 59, 59), &tb);
        assert(tb == 300);
    }
    {
        const macky::X64TimeZone z = with_tz("Europe/London"); // last Sunday: wDay 5
        assert(z.bias == 0 && z.daylight_bias == -60 && z.standard_name == u"GMT" && z.daylight_name == u"BST");
        assert(rule(z.daylight_date, 3, 0, 5, 1) && rule(z.standard_date, 10, 0, 5, 2));
    }
    {
        const macky::X64TimeZone z = with_tz("Australia/Sydney"); // southern hemisphere
        assert(z.bias == -600 && z.daylight_bias == -60 && z.standard_name == u"AEST" && z.daylight_name == u"AEDT");
        assert(rule(z.daylight_date, 10, 0, 1, 2) && rule(z.standard_date, 4, 0, 1, 3));
        assert(macky::X64TimeZoneIdAt(z, Ft(2026, 1, 1)) == 2 && macky::X64TimeZoneIdAt(z, Ft(2026, 7, 1)) == 1);
    }
    {
        const macky::X64TimeZone z = with_tz("Asia/Kolkata"); // half-hour offset, no DST
        assert(z.bias == -330 && z.daylight_bias == 0 && z.daylight_date.month == 0 && z.standard_date.month == 0);
        assert(macky::X64TimeZoneIdAt(z, Ft(2026, 7, 1)) == 0);
    }
    {
        const macky::X64TimeZone z = with_tz("America/Bogota");
        assert(z.bias == 300 && z.daylight_date.month == 0 && z.daylight_bias == 0);
    }
    {
        const macky::X64TimeZone z = with_tz("UTC");
        assert(z.bias == 0 && z.daylight_date.month == 0 && z.key_name == u"UTC");
    }
    if (old) setenv("TZ", saved.c_str(), 1); else unsetenv("TZ");
    tzset();
    std::cout << "[x64_hybrid] host time zone (bias, abbreviations, nth-weekday DST rules, southern hemisphere) OK" << std::endl;
}

// Synthetic x64 test for AoMRT_s.exe's athens.dat clock contract: opens a temporary file through the
// GLOBALROOT NT path, reads its LastWriteTime via NtQueryInformationFile(FileBasicInformation), and
// compares it against the executor's unified clock (SetFileTimeOrigin + GetSystemTime /
// SystemTimeToFileTime / GetSystemTimeAsFileTime / FileTimeToSystemTime). Immune to Steam buildids
// and synthetic export-table changes. `origin` 0 keeps the executor's host-clock origin.
uint8_t AomClockFlag(const std::filesystem::path& dir, uint64_t origin) {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", dir.string());
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    if (origin) ex.SetFileTimeOrigin(origin);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    constexpr uint64_t kWide = kData + 0x000;
    constexpr uint64_t kUstr = kData + 0x100;
    constexpr uint64_t kOa = kData + 0x120;
    constexpr uint64_t kIosb = kData + 0x160;
    constexpr uint64_t kHandle = kData + 0x180;
    constexpr uint64_t kInfo = kData + 0x1A0;
    constexpr uint64_t kStNow = kData + 0x200;
    constexpr uint64_t kStFile = kData + 0x210;
    constexpr uint64_t kStRaw = kData + 0x220;
    constexpr uint64_t kFtNowSt = kData + 0x230;
    constexpr uint64_t kFtNowRaw = kData + 0x238;
    constexpr uint64_t kFtFile = kData + 0x240;

    const std::u16string w = macky::Utf8ToUtf16("\\??\\GLOBALROOT\\Device\\HarddiskVolume3\\Game\\athens.dat");
    assert(ex.WriteMem(kWide, w.data(), 2 * w.size()));
    const uint16_t ulen = static_cast<uint16_t>(2 * w.size());
    assert(ex.WriteMem(kUstr, &ulen, 2) && ex.WriteMem(kUstr + 2, &ulen, 2) && ex.WriteU64(kUstr + 8, kWide));
    uint8_t oa[0x30] = {};
    const uint32_t oa_len = 0x30, oa_attrs = 0x40; // OBJ_CASE_INSENSITIVE
    std::memcpy(oa, &oa_len, 4);
    std::memcpy(oa + 0x10, &kUstr, 8);
    std::memcpy(oa + 0x18, &oa_attrs, 4);
    assert(ex.WriteMem(kOa, oa, sizeof(oa)));

    constexpr uint64_t kRead = 0x80100080;   // GENERIC_READ | SYNCHRONIZE | FILE_READ_ATTRIBUTES
    constexpr uint64_t kSyncFile = 0x60;     // FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE
    assert(ex.WriteU64(kHandle, 0));
    const uint32_t st_open = static_cast<uint32_t>(ex.CallGuest(
        ex.SyscallStub("NtCreateFile"), {kHandle, kRead, kOa, kIosb, 0, 0x80, 1, 1, kSyncFile, 0, 0}));
    assert(!ex.GuestCallFailed() && st_open == 0);
    uint64_t h = 0;
    assert(ex.ReadU64(kHandle, h) && h != 0);

    // FileBasicInformation (class 4, 40 bytes): LastWriteTime is at +16.
    const uint32_t st_info = static_cast<uint32_t>(ex.CallGuest(
        ex.SyscallStub("NtQueryInformationFile"), {h, kIosb, kInfo, 40, 4}));
    assert(!ex.GuestCallFailed() && st_info == 0);
    uint64_t file_mtime = 0;
    assert(ex.ReadU64(kInfo + 16, file_mtime) && file_mtime != 0);
    assert(static_cast<uint32_t>(ex.CallGuest(ex.SyscallStub("NtClose"), {h})) == 0);
    assert(!ex.GuestCallFailed());

    const uint64_t kb = ex.LoaderModuleBase("kernelbase.dll");
    assert(kb != 0);
    auto call_kb = [&](const char* name, std::initializer_list<uint64_t> args) {
        const uint64_t fn = FindExport(ex, kb, name);
        assert(fn != 0);
        const uint64_t res = ex.CallGuest(fn, args);
        assert(!ex.GuestCallFailed());
        return res;
    };

    call_kb("GetSystemTime", {kStNow});
    assert(call_kb("SystemTimeToFileTime", {kStNow, kFtNowSt}) == 1);
    call_kb("GetSystemTimeAsFileTime", {kFtNowRaw});
    assert(ex.WriteU64(kFtFile, file_mtime));
    assert(call_kb("FileTimeToSystemTime", {kFtFile, kStFile}) == 1);
    assert(call_kb("FileTimeToSystemTime", {kFtNowRaw, kStRaw}) == 1);

    uint64_t ft_now_st = 0, ft_now_raw = 0;
    tt::ST st_now{}, st_file{}, st_raw{};
    assert(ex.ReadU64(kFtNowSt, ft_now_st) && ex.ReadU64(kFtNowRaw, ft_now_raw));
    assert(ex.ReadMem(kStNow, &st_now, 16) && ex.ReadMem(kStFile, &st_file, 16) && ex.ReadMem(kStRaw, &st_raw, 16));
    // GetSystemTime and GetSystemTimeAsFileTime read the same executor clock (GetSystemTime truncates sub-ms ticks).
    assert(ft_now_raw >= ft_now_st && ft_now_raw - ft_now_st < 10000);
    assert(st_raw.y == st_now.y && st_raw.mo == st_now.mo && st_raw.d == st_now.d);
    assert(st_file.y >= 2005);

    uint8_t flag = 1;
    if (file_mtime > ft_now_st || file_mtime > ft_now_raw || st_now.y < 2005 || st_raw.y < 2005) flag = 0;
    return flag;
}

void TestAomClockFlag() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("macky_clock_flag_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{root};

    const fs::path file = root / "athens.dat";
    {
        std::FILE* f = std::fopen(file.string().c_str(), "wb");
        assert(f && std::fwrite("athens", 1, 6, f) == 6);
        std::fclose(f);
    }
    // Pin mtime 60 s in the past so sub-millisecond truncation in GetSystemTime cannot race the host clock.
    fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::seconds(60));
    struct stat sb {};
    assert(::stat(file.c_str(), &sb) == 0);
    const uint64_t file_mtime_ft = (static_cast<uint64_t>(sb.st_mtime) + 11644473600ull) * 10000000ull;

    // Host clock: "now" is after the file's mtime and past 2005, so the flag stays set (as on a real PC).
    assert(AomClockFlag(root, 0) == 1);
    // Explicit valid origin after the file's mtime: flag stays set.
    assert(AomClockFlag(root, file_mtime_ft + 86400ull * 10000000ull) == 1);
    // Origin before the file's mtime (file appears to be in the future): the check clears the flag.
    assert(AomClockFlag(root, file_mtime_ft - 86400ull * 10000000ull) == 0);
    // Clock before 2005: the check clears the flag.
    assert(AomClockFlag(root, tt::Ft(2004, 6, 1)) == 0);
    std::cout << "[x64_hybrid] synthetic athens.dat clock check (host clock, valid origin, future file, pre-2005) OK" << std::endl;
}

// ---- guest threads (steps 1-3 of the guest threads study): real guest threads under the serial token ----
namespace thr {

constexpr uint64_t kSlots = kData;          // handles and results, 8 bytes each (kData .. kData + 0x7F0)
constexpr uint64_t kLogLen = kData + 0x7F8; // dword: bytes in the log
constexpr uint64_t kLog = kData + 0x800;    // byte log of what each thread did, in order
constexpr uint64_t kInf = 0xFFFFFFFFull;

// An argument: immediate, a qword at an absolute address, or a qword at [rsp + offset].
struct Arg {
    enum Kind { Imm, Mem, Stack } kind;
    uint64_t v;
};
Arg I(uint64_t v) { return {Arg::Imm, v}; }
Arg M(uint64_t va) { return {Arg::Mem, va}; }
Arg S(uint8_t off) { return {Arg::Stack, off}; }

// Tiny assembler for guest functions with the Win64 ABI: frame of 0x48 bytes (shadow space, stack arguments
// 5 and 6 at rsp+0x20 / rsp+0x28, the incoming RCX saved at rsp+0x40); loops count down in EBX.
struct Asm : Code {
    void Load(int i, Arg a) {
        static const uint8_t imm[4][2] = {{0x48, 0xB9}, {0x48, 0xBA}, {0x49, 0xB8}, {0x49, 0xB9}};
        static const uint8_t mem[5][3] = {{0x48, 0x8B, 0x0C}, {0x48, 0x8B, 0x14}, {0x4C, 0x8B, 0x04}, {0x4C, 0x8B, 0x0C}, {0x48, 0x8B, 0x04}};
        static const uint8_t stk[5][3] = {{0x48, 0x8B, 0x4C}, {0x48, 0x8B, 0x54}, {0x4C, 0x8B, 0x44}, {0x4C, 0x8B, 0x4C}, {0x48, 0x8B, 0x44}};
        const int r = i < 4 ? i : 4; // 4 = rax, then stored to [rsp + 8*i]
        if (a.kind == Arg::Imm) {
            if (r < 4) Emit({imm[r][0], imm[r][1]}); else Emit({0x48, 0xB8});
            Imm64(a.v);
        } else if (a.kind == Arg::Mem) {
            Emit({mem[r][0], mem[r][1], mem[r][2], 0x25});
            Imm32(static_cast<uint32_t>(a.v));
        } else {
            Emit({stk[r][0], stk[r][1], stk[r][2], 0x24, static_cast<uint8_t>(a.v)});
        }
        if (i >= 4) Emit({0x48, 0x89, 0x44, 0x24, static_cast<uint8_t>(8 * i)}); // mov [rsp+8i], rax
    }
    void Call(uint64_t fn, std::initializer_list<Arg> args) {
        int i = 0;
        for (const Arg& a : args) Load(i++, a);
        Emit({0x48, 0xB8});
        Imm64(fn);
        Emit({0xFF, 0xD0}); // call rax
    }
    uint64_t Function() { // returns its address; saves RCX at [rsp+0x40]
        const uint64_t at = Here();
        Emit({0x48, 0x83, 0xEC, 0x48, 0x48, 0x89, 0x4C, 0x24, 0x40});
        return at;
    }
    void Return(uint32_t eax) {
        Emit({0xB8});
        Imm32(eax);
        Emit({0x48, 0x83, 0xC4, 0x48, 0xC3});
    }
    void StoreRax(uint64_t va) { Emit({0x48, 0x89, 0x04, 0x25}); Imm32(static_cast<uint32_t>(va)); }
    void Log(uint8_t ch) { // log[len++] = ch
        Emit({0x8B, 0x04, 0x25}); Imm32(static_cast<uint32_t>(kLogLen));
        Emit({0xC6, 0x80}); Imm32(static_cast<uint32_t>(kLog)); b.push_back(ch);
        Emit({0xFF, 0x04, 0x25}); Imm32(static_cast<uint32_t>(kLogLen));
    }
    size_t Loop(uint32_t n) { Emit({0xBB}); Imm32(n); return b.size(); }
    void EndLoop(size_t top) { Emit({0xFF, 0xCB, 0x0F, 0x85}); Imm32(static_cast<uint32_t>(top - (b.size() + 4))); }
    void Jmp(size_t to) { Emit({0xE9}); Imm32(static_cast<uint32_t>(to - (b.size() + 4))); }
    size_t Jnz() { Emit({0x0F, 0x85}); Imm32(0); return b.size() - 4; }
    void Patch(size_t at) { const uint32_t d = static_cast<uint32_t>(b.size() - (at + 4)); std::memcpy(&b[at], &d, 4); }
    void CmpDword0(uint64_t va) { Emit({0x83, 0x3C, 0x25}); Imm32(static_cast<uint32_t>(va)); Emit({0x00}); }
    void SetDword(uint64_t va, uint32_t v) { Emit({0xC7, 0x04, 0x25}); Imm32(static_cast<uint32_t>(va)); Imm32(v); }
    void IncDword(uint64_t va) { Emit({0xFF, 0x04, 0x25}); Imm32(static_cast<uint32_t>(va)); }
    // [param + off] = rax (param = the thread's RCX, saved at rsp+0x40)
    void StoreRaxAtParam(uint8_t off) { Emit({0x48, 0x8B, 0x4C, 0x24, 0x40, 0x48, 0x89, 0x41, off}); }
};

struct Run {
    X64HybridExecutor ex;
    X64RunResult r;
    std::string log;
    std::vector<uint64_t> steps; // per thread, creation order
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; }
};

// Builds guest code with `build` (it returns the entry of the main function) and runs it on the main thread.
template <typename F>
void RunGuest(Run& run, F build) {
    X64HybridExecutor& ex = run.ex;
    Code ret;
    ret.Emit({0xC3});
    Setup(ex, ret);
    macky::RegisterX64CrtAndKernelBaseShims(ex);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto k32 = [&](const char* f) { return ex.AddImportTrampoline("kernel32.dll", f); };
    auto cpp = [&](const char* f) { return ex.AddImportTrampoline("msvcp140.dll", f); };
    Asm a;
    const uint64_t entry = build(a, k32, cpp);
    assert(a.b.size() <= 0x1000);
    assert(ex.WriteMem(kCode, a.b.data(), a.b.size()));
    run.r = ex.Run(entry, 50000000);
    uint32_t n = 0;
    ex.ReadU32(kLogLen, n);
    run.log.resize(n);
    if (n) ex.ReadMem(kLog, run.log.data(), n);
    for (const macky::X64Thread* t : ex.Threads()) run.steps.push_back(t->steps);
}

// Two threads wait on each other through auto-reset events (ping-pong), then a producer / consumer pair over a
// semaphore (the producer sleeps 1 ms after each item).
void PingPongAndSemaphore(Run& run) {
    RunGuest(run, [](Asm& a, auto k32, auto) {
        const uint64_t hA = kSlots, hB = kSlots + 8, hT = kSlots + 0x10, hS = kSlots + 0x18, hP = kSlots + 0x20;
        const uint64_t ping = a.Function();
        size_t top = a.Loop(5);
        a.Call(k32("WaitForSingleObject"), {M(hA), I(kInf)});
        a.Log('T');
        a.Call(k32("SetEvent"), {M(hB)});
        a.EndLoop(top);
        a.Return(0x55);
        const uint64_t producer = a.Function();
        top = a.Loop(6);
        a.Log('P');
        a.Call(k32("ReleaseSemaphore"), {M(hS), I(1), I(0)});
        a.Call(k32("Sleep"), {I(1)});
        a.EndLoop(top);
        a.Return(0x66);
        const uint64_t main = a.Function();
        a.Call(k32("CreateEventW"), {I(0), I(0), I(0), I(0)});
        a.StoreRax(hA);
        a.Call(k32("CreateEventW"), {I(0), I(0), I(0), I(0)});
        a.StoreRax(hB);
        a.Call(k32("CreateThread"), {I(0), I(0), I(ping), I(0), I(0), I(kSlots + 0x100)});
        a.StoreRax(hT);
        top = a.Loop(5);
        a.Call(k32("SetEvent"), {M(hA)});
        a.Call(k32("WaitForSingleObject"), {M(hB), I(kInf)});
        a.Log('M');
        a.EndLoop(top);
        a.Call(k32("WaitForSingleObject"), {M(hT), I(kInf)});
        a.StoreRax(kSlots + 0x28);
        a.Log('|');
        a.Call(k32("CreateSemaphoreW"), {I(0), I(0), I(100), I(0)});
        a.StoreRax(hS);
        a.Call(k32("CreateThread"), {I(0), I(0), I(producer), I(0), I(0), I(kSlots + 0x108)});
        a.StoreRax(hP);
        top = a.Loop(6);
        a.Call(k32("WaitForSingleObject"), {M(hS), I(kInf)});
        a.Log('C');
        a.EndLoop(top);
        a.Call(k32("WaitForSingleObject"), {M(hP), I(kInf)});
        a.StoreRax(kSlots + 0x30);
        a.Call(k32("GetExitCodeThread"), {M(hT), I(kSlots + 0x38)});
        a.Call(k32("GetExitCodeThread"), {M(hP), I(kSlots + 0x40)});
        a.Return(0);
        return main;
    });
}

// THREAD_PRIORITY_TIME_CRITICAL: the thread runs to the end of its work (4M steps, 40 quanta) while a normal one spins,
// and one that never waits still leaves turns for the rest.
void TestTimeCriticalPriority() {
    constexpr uint64_t kSpin = 0x500000, kSnap = 0x500008;
    auto run = [&](uint64_t priority, bool endless) {
        X64HybridExecutor ex;
        Code c;
        c.Emit({0x48, 0x81, 0x39}); c.Imm32(300000);                  // main: cmp qword [rcx], 300000
        c.Emit({0x72, 0xF7, 0xC3});                                   // jb main; ret
        Setup(ex, c);
        assert(ex.MapRegion(kSpin, 0x1000, "slots"));
        const uint8_t spin[] = {0x48, 0xFF, 0x01, 0xEB, 0xFB};        // inc qword [rcx]; jmp $-3
        const uint8_t work[] = {0xB8, 0x80, 0x84, 0x1E, 0x00,         // mov eax, 2000000
                                0xFF, 0xC8, 0x75, 0xFC,               // dec eax; jnz $-2
                                0x48, 0x8B, 0x01, 0x48, 0xFF, 0xC0,       // mov rax, [rcx]; inc rax (0 = never got here)
                                0x48, 0x89, 0x41, 0x08, 0xC3};            // mov [rcx+8], rax; ret
        const uint8_t forever[] = {0xEB, 0xFE};
        ex.WriteMem(kCode + 0x100, spin, sizeof spin);
        ex.WriteMem(kCode + 0x200, work, sizeof work);
        ex.WriteMem(kCode + 0x300, forever, sizeof forever);
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        assert(ex.CreateGuestThread(kCode + 0x100, kSpin, {}));
        assert(ex.CreateGuestThread(endless ? kCode + 0x300 : kCode + 0x200, kSpin, {}));
        const uint64_t h = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "GetCurrentThread"), {});
        const uint64_t set = ex.AddImportTrampoline("kernel32.dll", "SetThreadPriority"), get = ex.AddImportTrampoline("kernel32.dll", "GetThreadPriority");
        assert(ex.CallGuest(set, {h, 7}) == 0 && ex.CallGuest(get, {h}) == 0);           // not a level of a normal process
        assert(ex.CallGuest(set, {h, 15}) == 1 && ex.CallGuest(get, {h}) == 15 && ex.CallGuest(set, {h, 0}) == 1);
        assert(ex.CallGuest(set, {0x7770, 15}) == 0 && ex.CallGuest(get, {0x7770}) == 0x7FFFFFFF);
        ex.Threads()[2]->priority = static_cast<int>(priority);
        ex.Cpu().gpr[X64CpuState::RCX] = kSpin;
        const X64RunResult r = ex.Run(kCode, 200000000);
        assert(r.reason == X64StopReason::Returned);
        uint64_t snap = 0;
        ex.ReadU64(kSnap, snap);
        return snap;
    };
    assert(run(0, false) == 0);                           // normal: main sees the spinner finish long before the worker does
    const uint64_t critical = run(15, false);
    assert(critical > 0 && critical <= 60000);            // critical: at most the quantum the spinner had already begun
    run(15, true);                                        // returns: main and the spinner still get turns
    std::cout << "[x64_hybrid] time-critical thread priority OK" << std::endl;
}

// Ending the run with threads blocked in shims: they unwind one at a time. The executor and the shims keep state only the token
// holder may touch, and unwinding all of them together crashed AoM at every exit (rethrow of another thread's exception).
void TestShutdownUnwindsOneAtATime() {
    constexpr int kWaiters = 24;
    static std::atomic<int> inside, unwound, overlaps;
    inside = unwound = overlaps = 0;
    {
        X64HybridExecutor ex;
        Code c;
        c.Emit({0x31, 0xC0, 0xC3}); // xor eax, eax; ret
        Setup(ex, c);
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        ex.RegisterImport("WaitForGood", [](X64CpuState&, X64HybridExecutor& e) {
            struct Unwinding {
                ~Unwinding() {
                    if (inside.fetch_add(1) != 0) ++overlaps;
                    usleep(1000);
                    --inside;
                    ++unwound;
                }
            } guard;
            e.BlockCurrentThread([] { return false; }, true, 0, "test");
            return true;
        });
        const uint64_t wait = ex.AddImportTrampoline("test.dll", "WaitForGood");
        for (int i = 0; i < kWaiters; ++i) assert(ex.CreateGuestThread(wait, 0, {}));
        const uint64_t sleep = ex.AddImportTrampoline("kernel32.dll", "Sleep");
        ex.Cpu().gpr[X64CpuState::RCX] = 5;
        assert(ex.Run(sleep, 10000000).reason == X64StopReason::Returned); // every thread gets to its wait
        assert(unwound == 0);
    }
    assert(unwound == kWaiters && overlaps == 0);
    std::cout << "[x64_hybrid] shutdown unwinds the guest threads one at a time OK" << std::endl;
}

// The close of AoM (libHttpClient's XTaskQueue): two workers run items, yield and look at `running`; the last item wakes the
// main thread, which clears `running`, posts the end of the queue and waits for a worker to take it. The worker that woke it
// must get back to its wait first, as it does on Windows. A thread that spins on yields still gives way at once.
void TestYieldAfterWaking() {
    struct Queue { int items = 0, done = 0; bool running = true, end = false, drained = false; };
    const auto q = std::make_shared<Queue>();
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xB8, 0xF4, 0x01, 0x00, 0x00, 0xFF, 0xC8, 0x75, 0xFC, 0xC3}); // mov eax, 500; dec eax; jnz $-2; ret
    Setup(ex, c);
    macky::RegisterX64CrtAndKernelBaseShims(ex);
    ex.RegisterImport("Worker", [q](X64CpuState&, X64HybridExecutor& e) {
        while (q->running) {
            e.BlockCurrentThread([&] { return q->items > 0 || q->end; }, true, 0, "worker");
            if (q->items == 0) { q->drained = true; break; }
            --q->items;
            e.CallGuest(kCode, {});
            ++q->done;
            e.YieldCurrentThread();
        }
        return true;
    });
    auto result = X64HybridExecutor::WaitResult::Timeout;
    ex.RegisterImport("Main", [q, &result](X64CpuState&, X64HybridExecutor& e) {
        e.BlockCurrentThread([] { return false; }, false, 1000, "both workers get to their wait");
        q->items = 2;
        e.BlockCurrentThread([&] { return q->done == 2; }, true, 0, "items");
        q->running = false;
        q->end = true;
        result = e.BlockCurrentThread([&] { return q->drained; }, false, 1000000, "end of the queue");
        return true;
    });
    int turns = 0;
    bool go = false;
    ex.RegisterImport("Waiter", [&](X64CpuState&, X64HybridExecutor& e) {
        e.BlockCurrentThread([&] { return go; }, true, 0, "go");
        ++turns;
        return true;
    });
    int yields = 0;
    ex.RegisterImport("Spinner", [&](X64CpuState&, X64HybridExecutor& e) {
        e.BlockCurrentThread([] { return false; }, false, 1000, "the waiter gets to its wait");
        go = true;
        while (turns == 0 && yields < 100) { e.YieldCurrentThread(); ++yields; }
        return true;
    });
    const uint64_t worker = ex.AddImportTrampoline("test.dll", "Worker");
    assert(ex.CreateGuestThread(worker, 0, {}) && ex.CreateGuestThread(worker, 0, {}));
    assert(ex.Run(ex.AddImportTrampoline("test.dll", "Main"), 10000000).reason == X64StopReason::Returned);
    assert(result == X64HybridExecutor::WaitResult::Ready);
    assert(ex.CreateGuestThread(ex.AddImportTrampoline("test.dll", "Waiter"), 0, {}));
    assert(ex.Run(ex.AddImportTrampoline("test.dll", "Spinner"), 10000000).reason == X64StopReason::Returned);
    assert(turns == 1 && yields <= 2);
    std::cout << "[x64_hybrid] a yield lets the caller go on before the thread it woke OK" << std::endl;
}

// RunMaybeSlow: a disk that stalls stops only its caller; quick work never gives the token away.
void TestSlowHostWork() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::RegisterX64CrtAndKernelBaseShims(ex);
    bool working = true;
    int turns = 0;
    ex.RegisterImport("Mixer", [&](X64CpuState&, X64HybridExecutor& e) {
        assert(qos_class_self() == QOS_CLASS_USER_INTERACTIVE); // the token holder never waits for a core behind other programs
        while (working) {
            e.BlockCurrentThread([] { return false; }, false, 1000, "period");
            usleep(1000);
            ++turns;
        }
        return true;
    });
    int quick = -1, slow = -1, alone = 0;
    ex.RegisterImport("Reader", [&](X64CpuState&, X64HybridExecutor& e) {
        for (int i = 0; i < 1000; ++i) e.RunMaybeSlow([] {}, "quick");
        quick = turns;
        e.RunMaybeSlow([] { usleep(200000); }, "slow");
        slow = turns;
        working = false;
        e.BlockCurrentThread([] { return false; }, false, 10000, "the mixer ends");
        e.RunMaybeSlow([&] { usleep(20000); ++alone; }, "slow, nobody else can run");
        ++alone;
        return true;
    });
    assert(ex.CreateGuestThread(ex.AddImportTrampoline("test.dll", "Mixer"), 0, {}));
    assert(ex.Run(ex.AddImportTrampoline("test.dll", "Reader"), 10000000).reason == X64StopReason::Returned);
    assert(quick == 0 && slow >= 50 && alone == 2);
    std::cout << "[x64_hybrid] slow host work gives the token away OK (" << slow << " turns meanwhile)" << std::endl;
}

// BoostCurrentThread: against eight busy threads, 4M steps of work end after about as many turns of the others together,
// not eight times as many; the budget is finite and the others keep running.
void TestIoBoost() {
    constexpr uint64_t kSlots = 0x500000;
    constexpr int kSpinners = 8;
    auto run = [&](uint64_t budget) {
        X64HybridExecutor ex;
        Code c;
        c.Emit({0x48, 0x83, 0x39, 0x00, 0x74, 0xFA, 0xC3});              // main: cmp qword [rcx], 0; je $-4; ret
        Setup(ex, c);
        assert(ex.MapRegion(kSlots, 0x1000, "slots"));
        const uint8_t spin[] = {0x48, 0xFF, 0x01, 0xEB, 0xFB};           // inc qword [rcx]; jmp $-3
        const uint8_t work[] = {0xB8, 0x80, 0x84, 0x1E, 0x00,            // mov eax, 2000000
                                0xFF, 0xC8, 0x75, 0xFC,                  // dec eax; jnz $-2
                                0x48, 0xFF, 0x01, 0xC3};                 // inc qword [rcx]; ret
        ex.WriteMem(kCode + 0x100, spin, sizeof spin);
        ex.WriteMem(kCode + 0x200, work, sizeof work);
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        for (int i = 1; i <= kSpinners; ++i) assert(ex.CreateGuestThread(kCode + 0x100, kSlots + 8 * i, {}));
        assert(ex.CreateGuestThread(kCode + 0x200, kSlots, {}));
        ex.Threads().back()->boost_end = budget;
        ex.Cpu().gpr[X64CpuState::RCX] = kSlots;
        assert(ex.Run(kCode, 500000000).reason == X64StopReason::Returned);
        uint64_t total = 0;
        for (int i = 1; i <= kSpinners; ++i) {
            uint64_t v = 0;
            ex.ReadU64(kSlots + 8 * i, v);
            assert(v > 0); // nobody starves
            total += v;
        }
        return total;
    };
    const uint64_t fair = run(0), boosted = run(X64HybridExecutor::kIoBoostSteps), spent = run(1000000);
    assert(boosted * 5 < fair);              // every second turn instead of one in ten
    assert(spent > boosted * 2 && spent < fair); // the boost ends with its budget
    std::cout << "[x64_hybrid] I/O boost OK (others ran " << fair << " / " << boosted << " / " << spent << ")" << std::endl;
}

void TestGuestThreads() {
    // 1. Ping-pong + producer/consumer, run twice: same order, same steps (deterministic in serial mode).
    Run p1, p2;
    PingPongAndSemaphore(p1);
    PingPongAndSemaphore(p2);
    assert(p1.r.reason == X64StopReason::Returned);
    assert(p1.log == "TMTMTMTMTM|PCPCPCPCPCPC");
    assert(p1.U32(kSlots + 0x28) == 0 && p1.U32(kSlots + 0x30) == 0);        // WAIT_OBJECT_0 on each thread
    assert(p1.U32(kSlots + 0x38) == 0x55 && p1.U32(kSlots + 0x40) == 0x66);  // exit codes = return values
    assert(p1.steps.size() == 3 && p1.steps[1] > 0 && p1.steps[2] > 0);
    assert(p2.log == p1.log && p2.r.steps == p1.r.steps && p2.steps == p1.steps);
    // Per-thread counters add up to the global one (which also counts the setup Run's single `ret`).
    const auto probe = p1.ex.ProbeLive();
    assert(probe.total_steps == p1.steps[0] + p1.steps[1] + p1.steps[2] && probe.total_steps == p1.r.steps + 1);
    assert(probe.live_threads == 1 && probe.last_thread_id == p1.ex.Threads()[0]->id);

    // 2. WaitForMultipleObjects on threads (WaitAny = the one that ends first, then WaitAll), exit codes,
    //    ExitThread from inside the thread, and the virtual clock jumping while every thread sleeps.
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t sleeper = a.Function(); // Sleep(param ms); return param
            a.Call(k32("Sleep"), {S(0x40)});
            a.Emit({0x8B, 0x44, 0x24, 0x40}); // mov eax, [rsp+0x40]
            a.Emit({0x48, 0x83, 0xC4, 0x48, 0xC3});
            const uint64_t exiter = a.Function();
            a.Call(k32("ExitThread"), {I(7)});
            a.Return(0xBAD);
            const uint64_t main = a.Function();
            const uint64_t arr = kSlots + 0x40;
            const uint32_t ms[3] = {30, 10, 20};
            for (int i = 0; i < 3; ++i) {
                a.Call(k32("CreateThread"), {I(0), I(0), I(sleeper), I(ms[i]), I(0), I(kSlots + 0x100 + 8 * i)});
                a.StoreRax(arr + 8 * i);
            }
            a.Call(k32("WaitForMultipleObjects"), {I(3), I(arr), I(0), I(kInf)});
            a.StoreRax(kSlots);
            a.Call(k32("WaitForMultipleObjects"), {I(3), I(arr), I(1), I(kInf)});
            a.StoreRax(kSlots + 8);
            for (int i = 0; i < 3; ++i) a.Call(k32("GetExitCodeThread"), {M(arr + 8 * i), I(kSlots + 0x10 + 8 * i)});
            a.Call(k32("CreateThread"), {I(0), I(0), I(exiter), I(0), I(0), I(0)});
            a.StoreRax(kSlots + 0x60);
            a.Call(k32("WaitForSingleObject"), {M(kSlots + 0x60), I(kInf)});
            a.StoreRax(kSlots + 0x68);
            a.Call(k32("WaitForSingleObject"), {M(kSlots + 0x60), I(0)}); // still signaled
            a.StoreRax(kSlots + 0x70);
            a.Call(k32("GetExitCodeThread"), {M(kSlots + 0x60), I(kSlots + 0x78)});
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        assert(run.U32(kSlots) == 1 && run.U32(kSlots + 8) == 0);
        assert(run.U32(kSlots + 0x10) == 30 && run.U32(kSlots + 0x18) == 10 && run.U32(kSlots + 0x20) == 20);
        assert(run.U32(kSlots + 0x68) == 0 && run.U32(kSlots + 0x70) == 0 && run.U32(kSlots + 0x78) == 7);
        assert(run.ex.VirtualMicros() >= 30000); // the clock jumped to each deadline
        for (const macky::X64Thread* t : run.ex.Threads())
            if (t->index) assert(t->state == macky::X64Thread::State::Finished);
    }

    // 3. CREATE_SUSPENDED: the thread does not run until ResumeThread (which returns the previous count, 1).
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t counter = kSlots + 0x80;
            const uint64_t bump = a.Function();
            a.IncDword(counter);
            a.Return(0);
            const uint64_t main = a.Function();
            a.Call(k32("CreateThread"), {I(0), I(0), I(bump), I(0), I(4), I(0)});
            a.StoreRax(kSlots);
            a.Call(k32("Sleep"), {I(5)});
            a.Emit({0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(counter)); // mov eax, [counter]
            a.StoreRax(kSlots + 8);
            a.Call(k32("ResumeThread"), {M(kSlots)});
            a.StoreRax(kSlots + 0x10);
            a.Call(k32("WaitForSingleObject"), {M(kSlots), I(kInf)});
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        assert(run.U32(kSlots + 8) == 0 && run.U32(kSlots + 0x10) == 1 && run.U32(kSlots + 0x80) == 1);
    }

    // 4. Per-thread TEB: TlsAlloc slots hold one value per thread; GetCurrentThreadId == gs:[0x48] == the id
    //    CreateThread returned; distinct TEBs (gs:[0x30]) and static TLS arrays (gs:[0x58]).
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t idx = kSlots;
            const uint64_t worker = a.Function(); // param = its result block
            a.Call(k32("TlsSetValue"), {M(idx), S(0x40)});
            a.Call(k32("Sleep"), {I(1)}); // let the other thread set its own value
            a.Call(k32("TlsGetValue"), {M(idx)});
            a.StoreRaxAtParam(0);
            a.Call(k32("GetCurrentThreadId"), {});
            a.StoreRaxAtParam(8);
            a.Emit({0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00}); // mov eax, gs:[0x48]
            a.StoreRaxAtParam(0x10);
            a.Emit({0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00}); // mov rax, gs:[0x58]
            a.StoreRaxAtParam(0x18);
            a.Emit({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00}); // mov rax, gs:[0x30]
            a.StoreRaxAtParam(0x20);
            a.Return(0);
            const uint64_t main = a.Function();
            a.Call(k32("TlsAlloc"), {});
            a.StoreRax(idx);
            a.Call(k32("TlsSetValue"), {M(idx), I(0x99)});
            for (int i = 0; i < 2; ++i) {
                a.Call(k32("CreateThread"), {I(0), I(0), I(worker), I(kSlots + 0x100 + 0x40 * i), I(0), I(kSlots + 0x20 + 8 * i)});
                a.StoreRax(kSlots + 0x10 + 8 * i);
            }
            a.Call(k32("WaitForMultipleObjects"), {I(2), I(kSlots + 0x10), I(1), I(kInf)});
            a.Call(k32("TlsGetValue"), {M(idx)});
            a.StoreRax(kSlots + 0x30);
            a.Call(k32("GetCurrentThreadId"), {});
            a.StoreRax(kSlots + 0x38);
            a.Emit({0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00});
            a.StoreRax(kSlots + 0x40);
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        assert(run.U64(kSlots + 0x30) == 0x99 && run.U32(kSlots + 0x38) == run.U32(kSlots + 0x40));
        std::set<uint64_t> ids{run.U32(kSlots + 0x38)}, tebs, tls;
        for (int i = 0; i < 2; ++i) {
            const uint64_t blk = kSlots + 0x100 + 0x40 * i;
            assert(run.U64(blk) == blk);                       // its own TLS slot value
            const uint32_t tid = run.U32(kSlots + 0x20 + 8 * i); // CreateThread's lpThreadId
            assert(run.U32(blk + 8) == tid && run.U32(blk + 0x10) == tid);
            ids.insert(tid);
            tebs.insert(run.U64(blk + 0x20));
            tls.insert(run.U64(blk + 0x18));
            const macky::X64Thread* t = run.ex.FindThread(tid);
            assert(t && t->teb == run.U64(blk + 0x20));
        }
        assert(ids.size() == 3 && tebs.size() == 2 && tls.size() == 2 && !tebs.count(X64HybridExecutor::kTebVa));
    }

    // 5. Condition variables: SRW + SleepConditionVariableSRW / WakeConditionVariable, then std::mutex +
    //    std::condition_variable (msvcp140 _Mtx_lock / _Cnd_wait / _Cnd_signal), then a timed-out sleep.
    for (int flavor = 0; flavor < 2; ++flavor) {
        Run run;
        RunGuest(run, [flavor](Asm& a, auto k32, auto cpp) {
            const uint64_t lock = kSlots + 0x200, cv = kSlots + 0x300, flag = kSlots, ht = kSlots + 8;
            auto acquire = [&] { if (flavor) a.Call(cpp("_Mtx_lock"), {I(lock)}); else a.Call(k32("AcquireSRWLockExclusive"), {I(lock)}); };
            auto release = [&] { if (flavor) a.Call(cpp("_Mtx_unlock"), {I(lock)}); else a.Call(k32("ReleaseSRWLockExclusive"), {I(lock)}); };
            const uint64_t setter = a.Function();
            a.Call(k32("Sleep"), {I(5)});
            acquire();
            a.Log('S');
            a.SetDword(flag, 1);
            release();
            if (flavor) a.Call(cpp("_Cnd_signal"), {I(cv)}); else a.Call(k32("WakeConditionVariable"), {I(cv)});
            a.Return(0);
            const uint64_t main = a.Function();
            if (flavor) {
                a.Call(cpp("_Mtx_init_in_situ"), {I(lock), I(1)});
                a.Call(cpp("_Cnd_init_in_situ"), {I(cv)});
            }
            a.Call(k32("CreateThread"), {I(0), I(0), I(setter), I(0), I(0), I(0)});
            a.StoreRax(ht);
            acquire();
            const size_t top = a.b.size();
            a.CmpDword0(flag);
            const size_t done = a.Jnz();
            a.Log('W');
            if (flavor) a.Call(cpp("_Cnd_wait"), {I(cv), I(lock)});
            else a.Call(k32("SleepConditionVariableSRW"), {I(cv), I(lock), I(kInf), I(0)});
            a.Jmp(top);
            a.Patch(done);
            a.Log('M');
            // No one wakes it now: a 10 ms sleep times out and still takes the lock back.
            if (flavor) a.Call(cpp("_Cnd_timedwait_for"), {I(cv), I(lock), I(10)});
            else a.Call(k32("SleepConditionVariableSRW"), {I(cv), I(lock), I(10), I(0)});
            a.StoreRax(kSlots + 0x10);
            a.Call(k32("GetLastError"), {});
            a.StoreRax(kSlots + 0x18);
            release();
            a.Call(k32("WaitForSingleObject"), {M(ht), I(kInf)});
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        assert(run.log == "WSM");
        if (flavor) {
            assert(run.U32(kSlots + 0x10) == 2);                                     // _Thrd_timedout
            assert(run.U32(kSlots + 0x200 + 0x4C) == 0);                             // unlocked at the end
        } else {
            assert(run.U32(kSlots + 0x10) == 0 && run.U32(kSlots + 0x18) == 1460);   // FALSE, ERROR_TIMEOUT
            assert(run.U64(kSlots + 0x200) == 0);
        }
    }

    // 5b. msvcp140 _Thrd_t = { HANDLE, unsigned id } (16 bytes: the x64 ABI passes a POINTER in rcx). _Thrd_join waits,
    //     stores the exit code and closes the handle; _Thrd_detach closes it; a closed/bogus handle is _Thrd_error (4).
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto cpp) {
            const uint64_t t1 = kSlots + 0x400, t2 = kSlots + 0x420, bad = kSlots + 0x440, code = kSlots + 0x460;
            const uint64_t worker = a.Function();
            a.Call(k32("Sleep"), {I(5)});
            a.Return(7);
            const uint64_t main = a.Function();
            a.SetDword(code, 0xDEAD);
            a.Call(k32("CreateThread"), {I(0), I(0), I(worker), I(0), I(0), I(0)});
            a.StoreRax(t1); a.SetDword(t1 + 8, 1);
            a.Call(cpp("_Thrd_join"), {I(t1), I(code)});
            a.StoreRax(kSlots + 0x10);                        // 0
            a.Call(k32("CloseHandle"), {M(t1)});
            a.StoreRax(kSlots + 0x18);                        // 0: already closed by the join
            a.Call(cpp("_Thrd_join"), {I(t1), I(0)});
            a.StoreRax(kSlots + 0x20);                        // 4: handle gone
            a.Call(k32("CreateThread"), {I(0), I(0), I(worker), I(0), I(0), I(0)});
            a.StoreRax(t2); a.SetDword(t2 + 8, 2);
            a.Call(cpp("_Thrd_detach"), {I(t2)});
            a.StoreRax(kSlots + 0x28);                        // 0
            a.Call(k32("CloseHandle"), {M(t2)});
            a.StoreRax(kSlots + 0x30);                        // 0: detach closed it
            a.Call(cpp("_Thrd_detach"), {I(t2)});
            a.StoreRax(kSlots + 0x38);                        // 4
            a.SetDword(bad, 0x7FFF0);
            a.Call(cpp("_Thrd_detach"), {I(bad)});
            a.StoreRax(kSlots + 0x40);                        // 4
            a.Call(cpp("_Xtime_get_ticks"), {});
            a.StoreRax(kSlots + 0x48);
            a.Call(k32("Sleep"), {I(20)});                    // let the detached worker end
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        assert(run.U32(kSlots + 0x10) == 0 && run.U32(kSlots + 0x400 + 0x60) == 7);
        assert(run.U32(kSlots + 0x18) == 0 && run.U32(kSlots + 0x20) == 4);
        assert(run.U32(kSlots + 0x28) == 0 && run.U32(kSlots + 0x30) == 0);
        assert(run.U32(kSlots + 0x38) == 4 && run.U32(kSlots + 0x40) == 4);
        assert(run.U64(kSlots + 0x48) > 17000000000000000ull); // 100 ns ticks since 1970 (year 2024+)
    }

    // 6. A wait no other thread can satisfy stops the run instead of hanging the host (Deadlock is reported by the
    //    main thread; here the only other thread waits on the main thread's own event).
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t stuck = a.Function();
            a.Call(k32("WaitForSingleObject"), {M(kSlots), I(kInf)});
            a.Return(0);
            const uint64_t main = a.Function();
            a.Call(k32("CreateEventW"), {I(0), I(1), I(0), I(0)});
            a.StoreRax(kSlots);
            a.Call(k32("CreateThread"), {I(0), I(0), I(stuck), I(0), I(0), I(0)});
            a.StoreRax(kSlots + 8);
            a.Call(k32("WaitForSingleObject"), {M(kSlots + 8), I(kInf)});
            a.Return(0);
            return main;
        });
        assert(run.r.reason != X64StopReason::Returned && run.r.reason != X64StopReason::StepLimit);
        assert(run.r.error.find("WaitForSingleObject") != std::string::npos);
    }

    // 7. SuspendThread / ResumeThread on a thread that spins (preempted only by the quantum): while suspended its
    //    counter does not move; after ResumeThread (previous count 1) it moves again, then ends on a flag.
    //    Meanwhile a host thread polls ProbeLive() the way the dev console does (lock-free; TSan checks it).
    {
        Run run;
        std::atomic<bool> done{false};
        uint64_t probe_max = 0;
        uint32_t probe_live_max = 0;
        std::thread prober([&] {
            while (!done.load(std::memory_order_relaxed)) {
                const auto p = run.ex.ProbeLive();
                probe_max = std::max(probe_max, p.total_steps);
                probe_live_max = std::max(probe_live_max, p.live_threads);
                std::this_thread::yield();
            }
        });
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t counter = kSlots + 0x80, stop = kSlots + 0x88;
            const uint64_t spin = a.Function();
            const size_t top = a.Here() - kCode;
            a.IncDword(counter);
            a.CmpDword0(stop);
            a.Emit({0x0F, 0x84}); a.Imm32(static_cast<uint32_t>(top - (a.b.size() + 4))); // je top
            a.Return(9);
            const uint64_t main = a.Function();
            a.Call(k32("CreateThread"), {I(0), I(0), I(spin), I(0), I(0), I(0)});
            a.StoreRax(kSlots);
            a.Call(k32("Sleep"), {I(5)});
            a.Call(k32("SuspendThread"), {M(kSlots)});
            a.StoreRax(kSlots + 8);
            a.Emit({0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(counter)); // mov eax, [counter]
            a.StoreRax(kSlots + 0x10);
            a.Call(k32("Sleep"), {I(5)});
            a.Emit({0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(counter));
            a.StoreRax(kSlots + 0x18);
            a.Call(k32("ResumeThread"), {M(kSlots)});
            a.StoreRax(kSlots + 0x20);
            a.Call(k32("Sleep"), {I(5)});
            a.Emit({0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(counter));
            a.StoreRax(kSlots + 0x28);
            a.SetDword(kSlots + 0x88, 1); // the spinner returns 9
            a.Call(k32("WaitForSingleObject"), {M(kSlots), I(kInf)});
            a.StoreRax(kSlots + 0x30);
            a.Call(k32("GetExitCodeThread"), {M(kSlots), I(kSlots + 0x38)});
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned);
        const uint32_t before = run.U32(kSlots + 0x10), during = run.U32(kSlots + 0x18), after = run.U32(kSlots + 0x28);
        assert(run.U32(kSlots + 8) == 0 && run.U32(kSlots + 0x20) == 1);
        assert(before > 0 && during == before && after > during);
        assert(run.U32(kSlots + 0x30) == 0 && run.U32(kSlots + 0x38) == 9);
        done = true;
        prober.join();
        const auto last = run.ex.ProbeLive();
        assert(probe_max <= last.total_steps && probe_live_max <= 2 && last.live_threads == 1);
    }
    std::cout << "[x64_hybrid] guest threads (events ping-pong, semaphore, WaitForMultipleObjects, ExitThread, "
                 "CREATE_SUSPENDED, SuspendThread, per-thread TEB/TLS/ids, condition variables, deadlock, determinism) OK"
              << std::endl;
}

// ---- ClockPolicy (macky/clock_policy.hpp): the x86 kWallSync tests (test_x86_hybrid.cpp) on the x64 executor ----

using Policy = X64HybridExecutor::ClockPolicy;
const char* PolicyName(Policy p) { return p == Policy::kWallSync ? "wall" : "det"; }

// RunGuest under `policy`, timed on the host; `setup` may register test imports (they survive Reset).
template <typename F>
double RunTimed(Run& run, Policy policy, F build, const std::function<void(X64HybridExecutor&)>& setup = {}) {
    run.ex.SetClockPolicy(policy);
    assert(run.ex.GetClockPolicy() == policy);
    if (setup) setup(run.ex);
    const auto t0 = std::chrono::steady_clock::now();
    RunGuest(run, build);
    assert(run.r.reason == X64StopReason::Returned);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void MovRaxFrom(Asm& a, uint64_t va) { a.Emit({0x48, 0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(va)); }

/**
 * A busy wait on QueryPerformanceCounter for 20 ms. Deterministic: every query adds 1 us, so the wait is
 * at most 20000 queries and ends as fast as the host runs them. Wall sync: a query never moves the clock
 * past the host's (each costs at least one host microsecond), so it ends after ~20 ms of real time.
 */
void TestBusyWaitOnQpcFollowsWall() {
    auto build = [](Asm& a, auto k32, auto) {
        const uint64_t qpc = k32("QueryPerformanceCounter");
        const uint64_t main = a.Function();
        a.Call(qpc, {I(kSlots)}); // start
        const size_t top = a.b.size();
        a.Call(qpc, {I(kSlots + 8)}); // now
        a.IncDword(kSlots + 0x10);
        MovRaxFrom(a, kSlots + 8);
        a.Emit({0x48, 0x2B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(kSlots)); // sub rax, [start]
        a.Emit({0x48, 0x3D}); a.Imm32(200000);                                    // cmp rax, 200000 (20 ms at 10 MHz)
        a.Emit({0x0F, 0x82}); a.Imm32(static_cast<uint32_t>(top - (a.b.size() + 4))); // jb top
        a.Return(0);
        return main;
    };
    Run det, wall;
    const double det_ms = RunTimed(det, Policy::kDeterministic, build);
    const double wall_ms = RunTimed(wall, Policy::kWallSync, build);
    const uint32_t det_n = det.U32(kSlots + 0x10), wall_n = wall.U32(kSlots + 0x10);
    assert(det_n >= 15000u && det_n <= 20001u); // 1 us per query, plus the loop's own steps
    assert(wall_ms >= 19.0 && wall_ms < 500.0);  // real time, not ahead
    assert(wall_n <= 20001u);                    // never 2 queries per host us
    const auto& sync = wall.ex.GetClockSyncStats();
    std::cout << "[x64_hybrid] busy wait on QPC, 20 ms: det " << det_n << " queries in " << det_ms << " ms wall, wall "
              << wall_n << " queries in " << wall_ms << " ms (" << wall.r.steps << " steps, " << sync.catchups
              << " catch-ups, held " << sync.held_us / 1000 << " ms) OK" << std::endl;
}

/**
 * Sleep(30) and WaitForSingleObject(never-signaled event, 30) on the only thread, and Sleep(30) on the main
 * thread while a second one sleeps 20 (every thread idle: the scheduler's jump). Deterministic: the idle
 * clock jumps at once. Wall sync: the jump waits on the host until real time gets there, and 30 ms still
 * read 30.
 */
void TestTimedWaitsPacedByWall() {
    auto single = [](Asm& a, auto k32, auto) {
        const uint64_t main = a.Function();
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots);
        a.Call(k32("Sleep"), {I(30)});
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 8);
        a.Call(k32("CreateEventW"), {I(0), I(1), I(0), I(0)});
        a.StoreRax(kSlots + 0x18);
        a.Call(k32("WaitForSingleObject"), {M(kSlots + 0x18), I(30)});
        a.StoreRax(kSlots + 0x20);
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 0x28);
        a.Return(0);
        return main;
    };
    auto two = [](Asm& a, auto k32, auto) {
        const uint64_t sleeper = a.Function();
        a.Call(k32("Sleep"), {I(20)});
        a.Return(0);
        const uint64_t main = a.Function();
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots);
        a.Call(k32("CreateThread"), {I(0), I(0), I(sleeper), I(0), I(0), I(0)});
        a.StoreRax(kSlots + 0x18);
        a.Call(k32("Sleep"), {I(30)});
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 8);
        a.Call(k32("WaitForSingleObject"), {M(kSlots + 0x18), I(kInf)});
        a.Return(0);
        return main;
    };
    for (Policy p : {Policy::kDeterministic, Policy::kWallSync}) {
        Run s, t;
        const double s_ms = RunTimed(s, p, single);
        const double t_ms = RunTimed(t, p, two);
        const uint32_t slept = s.U32(kSlots + 8) - s.U32(kSlots), waited = s.U32(kSlots + 0x28) - s.U32(kSlots + 8);
        const uint32_t slept2 = t.U32(kSlots + 8) - t.U32(kSlots);
        assert(slept >= 30u && slept <= 32u && waited >= 30u && waited <= 32u && slept2 >= 30u && slept2 <= 32u);
        assert(s.U32(kSlots + 0x20) == 0x102u); // WAIT_TIMEOUT
        const auto& ss = s.ex.GetClockSyncStats();
        const auto& ts = t.ex.GetClockSyncStats();
        if (p == Policy::kWallSync) {
            assert(s_ms >= 57.0 && ss.idle_waits > 0u); // two 30 ms waits in real time
            assert(t_ms >= 28.0 && ts.idle_waits > 0u);
        } else {
            assert(s_ms < 50.0 && t_ms < 25.0); // instant jumps, nothing waits on the host
            assert(ss.idle_waits == 0u && ss.catchups == 0u && ts.idle_waits == 0u && ts.catchups == 0u);
        }
        std::cout << "[x64_hybrid] Sleep(30) + WaitForSingleObject(30) / two idle threads (" << PolicyName(p) << "): "
                  << s_ms << " / " << t_ms << " ms wall OK" << std::endl;
    }
}

/**
 * A host hitch (an import that blocks the host 400 ms, like a cold compile or a debugger stop) is not
 * handed to the guest whole under wall sync: one catch-up adds at most 250 ms and the rest is forgiven.
 * The deterministic clock never sees it.
 */
void TestHostHitchCatchUpIsCapped() {
    auto build = [](Asm& a, auto k32, auto) {
        const uint64_t main = a.Function();
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots);
        a.Call(k32("HostStall"), {});
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 8);
        a.Return(0);
        return main;
    };
    auto stall = [](X64HybridExecutor& e) {
        e.RegisterImport("HostStall", [](X64CpuState& cpu, X64HybridExecutor&) {
            usleep(400000);
            cpu.gpr[X64CpuState::RAX] = 0;
            return true;
        });
    };
    Run det, wall;
    RunTimed(det, Policy::kDeterministic, build, stall);
    RunTimed(wall, Policy::kWallSync, build, stall);
    const uint32_t det_ms = det.U32(kSlots + 8) - det.U32(kSlots), wall_ms = wall.U32(kSlots + 8) - wall.U32(kSlots);
    assert(det_ms <= 1u);
    assert(wall_ms >= 249u && wall_ms <= 300u);
    assert(wall.ex.GetClockSyncStats().forgiven_us >= 100000u);
    std::cout << "[x64_hybrid] host hitch of 400 ms: det " << det_ms << " ms, wall " << wall_ms << " ms (forgiven "
              << wall.ex.GetClockSyncStats().forgiven_us / 1000 << " ms) OK" << std::endl;
}

/**
 * A host faster than the virtual CPU (native code far past 100 steps/us) must not make guest time run
 * faster than real time under wall sync. A test import stands in for 100000 instructions the host ran in
 * ~0 us (AdvanceVirtualClock(1000)). 2000 of them in a busy loop: deterministic, GetTickCount reads 2 s;
 * wall sync, the few ms that really passed.
 */
void TestFastHostDoesNotRunClockAhead(Policy policy) {
    auto build = [](Asm& a, auto k32, auto) {
        const uint64_t main = a.Function();
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots);
        const size_t top = a.Loop(2000);
        a.Call(k32("Burst"), {});
        a.EndLoop(top);
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 8);
        a.Return(0);
        return main;
    };
    auto burst = [](X64HybridExecutor& e) {
        e.RegisterImport("Burst", [](X64CpuState& cpu, X64HybridExecutor& ex) {
            ex.AdvanceVirtualClock(1000);
            cpu.gpr[X64CpuState::RAX] = 0;
            return true;
        });
    };
    Run run;
    const double wall_ms = RunTimed(run, policy, build, burst);
    const uint32_t virt_ms = run.U32(kSlots + 8) - run.U32(kSlots);
    if (policy == Policy::kDeterministic) {
        assert(virt_ms >= 2000u && virt_ms <= 2001u);
    } else {
        if (virt_ms > wall_ms + 5.0)
            std::cerr << "[x64_hybrid] fast host: " << virt_ms << " ms virtual in " << wall_ms << " ms wall\n";
        assert(virt_ms <= wall_ms + 5.0);                                // never ahead of the wall (1 ms lead + rounding)
        assert(run.ex.GetClockSyncStats().held_us >= 1500000u);          // the 2 s of bursts were held back
    }
    std::cout << "[x64_hybrid] host faster than the virtual CPU (" << PolicyName(policy) << "): 2000 ms of instructions read "
              << virt_ms << " ms in " << wall_ms << " ms wall OK" << std::endl;
}

/**
 * Sleep(10) on the main thread while a second thread spins without ever waiting. Deterministic: the
 * sleeper wakes after 10 virtual ms of the spinner's steps. Wall sync: it wakes on real time (the catch-up
 * and hold at each thread switch), whatever the host's speed.
 */
void TestSleepOnlyBlocksCaller(Policy policy) {
    auto build = [](Asm& a, auto k32, auto) {
        const uint64_t counter = kSlots + 0x80, stop = kSlots + 0x88;
        const uint64_t spin = a.Function();
        const size_t top = a.Here() - kCode;
        a.IncDword(counter);
        a.CmpDword0(stop);
        a.Emit({0x0F, 0x84}); a.Imm32(static_cast<uint32_t>(top - (a.b.size() + 4))); // je top
        a.Return(9);
        const uint64_t main = a.Function();
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots);
        a.Call(k32("CreateThread"), {I(0), I(0), I(spin), I(0), I(0), I(0)});
        a.StoreRax(kSlots + 0x18);
        a.Call(k32("Sleep"), {I(10)});
        a.Call(k32("GetTickCount"), {});
        a.StoreRax(kSlots + 8);
        a.SetDword(stop, 1);
        a.Call(k32("WaitForSingleObject"), {M(kSlots + 0x18), I(kInf)});
        a.Return(0);
        return main;
    };
    Run run;
    const double wall_ms = RunTimed(run, policy, build);
    const uint32_t virt_ms = run.U32(kSlots + 8) - run.U32(kSlots), spins = run.U32(kSlots + 0x80);
    if (policy == Policy::kDeterministic) {
        assert(virt_ms >= 10u && virt_ms <= 12u);
        assert(spins > 100000u); // 1M steps in 10 virtual ms, ~3 per iteration
    } else {
        assert(virt_ms >= 10u && virt_ms <= 60u);
        assert(spins > 0u && wall_ms >= 9.0);
    }
    std::cout << "[x64_hybrid] Sleep blocks only the caller (" << PolicyName(policy) << ", " << spins << " spins, " << virt_ms
              << " ms virtual, " << wall_ms << " ms wall) OK" << std::endl;
}

/**
 * One clock under wall sync too: after a real 50 ms sleep, QueryPerformanceCounter, GetSystemTimeAsFileTime,
 * GetTickCount64, NtQuerySystemTime and KUSER_SHARED_DATA (InterruptTime, SystemTime) agree, and the clock
 * follows the host's.
 */
void TestOneClockUnderWallSync() {
    auto build = [](Asm& a, auto k32, auto) {
        const uint64_t main = a.Function();
        a.Call(k32("Sleep"), {I(50)});
        a.Call(k32("QueryPerformanceCounter"), {I(kSlots)});
        a.Call(k32("GetSystemTimeAsFileTime"), {I(kSlots + 8)});
        a.Call(k32("GetTickCount64"), {});
        a.StoreRax(kSlots + 0x10);
        a.Return(0);
        return main;
    };
    Run run;
    const uint64_t origin = 133000000000000000ull;
    const double wall_ms = RunTimed(run, Policy::kWallSync, build, [origin](X64HybridExecutor& e) { e.SetFileTimeOrigin(origin); });
    const uint64_t qpc_us = run.U64(kSlots) / 10, ft_us = (run.U64(kSlots + 8) - origin) / 10;
    const uint64_t tick_ms = run.U64(kSlots + 0x10);
    uint64_t interrupt = 0, system = 0;
    assert(run.ex.ReadU64(X64HybridExecutor::kUserSharedData + 0x08, interrupt));
    assert(run.ex.ReadU64(X64HybridExecutor::kUserSharedData + 0x14, system));
    assert(qpc_us >= 50000u && qpc_us <= static_cast<uint64_t>(wall_ms * 1000.0) + 2000u);
    assert(ft_us >= qpc_us && ft_us - qpc_us < 2000u);
    assert(tick_ms * 1000u >= qpc_us - 1000u && tick_ms * 1000u <= ft_us + 1000u);
    assert(interrupt / 10 <= ft_us && ft_us - interrupt / 10 < 5000u);
    assert(system - origin == interrupt);
    const uint64_t nt_before = run.ex.SystemFileTime();
    assert(nt_before > run.U64(kSlots + 8));
    std::cout << "[x64_hybrid] one clock under wall sync: QPC " << qpc_us / 1000 << " ms, FILETIME " << ft_us / 1000
              << " ms, GetTickCount64 " << tick_ms << " ms, KUSER " << interrupt / 10000 << " ms after a 50 ms sleep ("
              << wall_ms << " ms wall) OK" << std::endl;
}

void TestClockPolicy() {
    unsetenv("MACKY_CLOCK"); // the policies under test, not the environment's
    assert(X64HybridExecutor().GetClockPolicy() == Policy::kDeterministic); // default: AoMRT's behavior unchanged
    for (Policy p : {Policy::kDeterministic, Policy::kWallSync}) {
        TestSleepOnlyBlocksCaller(p);
        TestFastHostDoesNotRunClockAhead(p);
    }
    TestBusyWaitOnQpcFollowsWall();
    TestTimedWaitsPacedByWall();
    TestHostHitchCatchUpIsCapped();
    TestOneClockUnderWallSync();
}

// ---- timer queues (kernel32!CreateTimerQueue family): real guest callbacks on the queue's worker thread ----
void TestTimerQueue() {
    constexpr uint64_t kCbParam = kSlots + 0x100, kCbFired = kSlots + 0x108, kCbCount = kSlots + 0x110, kSlowStarted = kSlots + 0x118,
                       kSlowCount = kSlots + 0x120, kEvt = kSlots + 0x10;
    constexpr uint64_t kBad = ~0ull; // INVALID_HANDLE_VALUE
    // 1. Guest scenarios on the real threads (one run).
    {
        Run run;
        std::map<std::string, uint64_t> R;
        RunGuest(run, [&](Asm& a, auto k32, auto) {
            uint64_t next = kSlots + 0x200;
            auto res = [&](const char* name) { R[name] = next; next += 8; return R[name]; };
            // WAITORTIMERCALLBACK: records Parameter (rcx) and TimerOrWaitFired (rdx), counts, signals the auto-reset event.
            const uint64_t cb = a.Function();
            a.Emit({0x48, 0x89, 0x14, 0x25}); a.Imm32(static_cast<uint32_t>(kCbFired)); // mov [kCbFired], rdx
            a.Emit({0x48, 0x8B, 0x44, 0x24, 0x40});                                      // mov rax, [rsp+0x40] (rcx)
            a.StoreRax(kCbParam);
            a.IncDword(kCbCount);
            a.Call(k32("SetEvent"), {M(kEvt)});
            a.Return(0);
            // A slow callback: marks that it started, sleeps 50 ms, counts.
            const uint64_t slow = a.Function();
            a.SetDword(kSlowStarted, 1);
            a.Call(k32("Sleep"), {I(50)});
            a.IncDword(kSlowCount);
            a.Return(0);
            auto load_dword = [&](uint64_t va, uint64_t to) { a.Emit({0x8B, 0x04, 0x25}); a.Imm32(static_cast<uint32_t>(va)); a.StoreRax(to); };
            auto last_error = [&](const char* name) { a.Call(k32("GetLastError"), {}); a.StoreRax(res(name)); };
            const uint64_t main = a.Function();
            a.Call(k32("CreateEventW"), {I(0), I(0), I(0), I(0)});
            a.StoreRax(kEvt);
            a.Call(k32("CreateEventW"), {I(0), I(1), I(0), I(0)}); // manual reset: completion events
            a.StoreRax(res("done1"));
            a.Call(k32("CreateEventW"), {I(0), I(1), I(0), I(0)});
            a.StoreRax(res("done2"));
            a.Call(k32("CreateEventW"), {I(0), I(1), I(0), I(0)});
            a.StoreRax(res("done3"));
            a.Call(k32("CreateTimerQueue"), {});
            a.StoreRax(res("q1"));
            // A. one-shot, DueTime 0: Parameter and TimerOrWaitFired = TRUE reach the guest callback; the event is signaled.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t1")), M(R["q1"]), I(cb), I(0xABCD1234), I(0), I(0), I(0)});
            a.StoreRax(res("ctqt1"));
            a.Call(k32("WaitForSingleObject"), {M(kEvt), I(kInf)});
            a.StoreRax(res("wait1"));
            load_dword(kCbCount, res("count_a"));
            // B. periodic 1 ms: three callbacks, then DeleteTimerQueueTimer(INVALID_HANDLE_VALUE) waits and no more come.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t2")), M(R["q1"]), I(cb), I(0x77), I(1), I(1), I(0)});
            a.StoreRax(res("ctqt2"));
            size_t top = a.Loop(3);
            a.Call(k32("WaitForSingleObject"), {M(kEvt), I(kInf)});
            a.EndLoop(top);
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q1"]), M(R["t2"]), I(kBad)});
            a.StoreRax(res("dtqt2"));
            load_dword(kCbCount, res("count_b1"));
            a.Call(k32("Sleep"), {I(20)});
            load_dword(kCbCount, res("count_b2"));
            // C. ChangeTimerQueueTimer arms a timer that was INFINITE.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t3")), M(R["q1"]), I(cb), I(0x33), I(0xFFFFFFFF), I(0), I(0)});
            a.Call(k32("Sleep"), {I(5)});
            load_dword(kCbCount, res("count_c1"));
            a.Call(k32("ChangeTimerQueueTimer"), {M(R["q1"]), M(R["t3"]), I(1), I(0)});
            a.StoreRax(res("change3"));
            a.Call(k32("WaitForSingleObject"), {M(kEvt), I(kInf)});
            load_dword(kCbCount, res("count_c2"));
            load_dword(kCbCount, res("count_c3"));
            a.Call(k32("Sleep"), {I(5)});
            load_dword(kCbCount, res("count_c4")); // a one-shot does not fire twice
            // D. DeleteTimerQueueTimer with no callback running: NULL event, twice (second: bad timer), and an event handle.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t4")), M(R["q1"]), I(cb), I(0), I(0xFFFFFFFF), I(0), I(0)});
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q1"]), M(R["t4"]), I(0)});
            a.StoreRax(res("dtqt4a"));
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q1"]), M(R["t4"]), I(0)});
            a.StoreRax(res("dtqt4b"));
            last_error("dtqt4b_err");
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t5")), M(R["q1"]), I(cb), I(0), I(0xFFFFFFFF), I(0), I(0)});
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q1"]), M(R["t5"]), M(R["done1"])});
            a.StoreRax(res("dtqt5"));
            a.Call(k32("WaitForSingleObject"), {M(R["done1"]), I(0)});
            a.StoreRax(res("done1_wait"));
            // E1. callback running: NULL event -> FALSE + ERROR_IO_PENDING; DeleteTimerQueueEx(event) -> the event comes after it ends.
            a.Call(k32("CreateTimerQueue"), {});
            a.StoreRax(res("q2"));
            a.Call(k32("CreateTimerQueueTimer"), {I(res("e1")), M(R["q2"]), I(slow), I(0), I(0), I(0), I(0)});
            a.Call(k32("Sleep"), {I(5)});
            load_dword(kSlowStarted, res("slow_started"));
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q2"]), M(R["e1"]), I(0)});
            a.StoreRax(res("dtqt_e1"));
            last_error("dtqt_e1_err");
            a.Call(k32("DeleteTimerQueueEx"), {M(R["q2"]), M(R["done2"])});
            a.StoreRax(res("dtqex_e1"));
            last_error("dtqex_e1_err");
            a.Call(k32("DeleteTimerQueueEx"), {M(R["q2"]), I(0)}); // the handle is gone now
            a.StoreRax(res("dtqex_e1b"));
            last_error("dtqex_e1b_err");
            a.Call(k32("WaitForSingleObject"), {M(R["done2"]), I(kInf)});
            a.StoreRax(res("done2_wait"));
            load_dword(kSlowCount, res("slow_e1"));
            // E2. INVALID_HANDLE_VALUE waits for the running callback.
            a.Call(k32("CreateTimerQueue"), {});
            a.StoreRax(res("q3"));
            a.Call(k32("CreateTimerQueueTimer"), {I(res("e2")), M(R["q3"]), I(slow), I(0), I(0), I(0), I(0)});
            a.Call(k32("Sleep"), {I(5)});
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q3"]), M(R["e2"]), I(kBad)});
            a.StoreRax(res("dtqt_e2"));
            load_dword(kSlowCount, res("slow_e2"));
            a.Call(k32("DeleteTimerQueueEx"), {M(R["q3"]), I(kBad)});
            a.StoreRax(res("dtqex_e2"));
            // E3. DeleteTimerQueueTimer(event) while it runs, then DeleteTimerQueue.
            a.Call(k32("CreateTimerQueue"), {});
            a.StoreRax(res("q4"));
            a.Call(k32("CreateTimerQueueTimer"), {I(res("e3")), M(R["q4"]), I(slow), I(0), I(0), I(0), I(0)});
            a.Call(k32("Sleep"), {I(5)});
            a.Call(k32("DeleteTimerQueueTimer"), {M(R["q4"]), M(R["e3"]), M(R["done3"])});
            a.StoreRax(res("dtqt_e3"));
            last_error("dtqt_e3_err");
            a.Call(k32("WaitForSingleObject"), {M(R["done3"]), I(kInf)});
            a.StoreRax(res("done3_wait"));
            load_dword(kSlowCount, res("slow_e3"));
            a.Call(k32("DeleteTimerQueue"), {M(R["q4"])});
            a.StoreRax(res("dtq_e3"));
            // E4. DeleteTimerQueueEx(INVALID_HANDLE_VALUE) waits for the running callback.
            a.Call(k32("CreateTimerQueue"), {});
            a.StoreRax(res("q5"));
            a.Call(k32("CreateTimerQueueTimer"), {I(res("e4")), M(R["q5"]), I(slow), I(0), I(0), I(0), I(0)});
            a.Call(k32("Sleep"), {I(5)});
            a.Call(k32("DeleteTimerQueueEx"), {M(R["q5"]), I(kBad)});
            a.StoreRax(res("dtqex_e4"));
            load_dword(kSlowCount, res("slow_e4"));
            // F. the default queue (NULL): a timer fires there; the default queue itself cannot be deleted.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t6")), I(0), I(cb), I(0x66), I(0), I(0), I(0)});
            a.StoreRax(res("ctqt6"));
            a.Call(k32("WaitForSingleObject"), {M(kEvt), I(kInf)});
            a.Call(k32("DeleteTimerQueueTimer"), {I(0), M(R["t6"]), I(0)});
            a.StoreRax(res("dtqt6"));
            a.Call(k32("DeleteTimerQueueEx"), {I(0), I(0)});
            a.StoreRax(res("dtqex_null"));
            last_error("dtqex_null_err");
            // G. clean shutdown with live timers: a periodic timer on q1 and one on the default queue are left running.
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t7")), M(R["q1"]), I(cb), I(0x11), I(1), I(1), I(0)});
            a.Call(k32("CreateTimerQueueTimer"), {I(res("t8")), I(0), I(cb), I(0x22), I(1), I(1), I(0)});
            a.Call(k32("Sleep"), {I(3)});
            a.Return(0);
            return main;
        });
        auto u = [&](const char* n) { return run.U64(R.at(n)); };
        auto d = [&](const char* n) { return static_cast<uint32_t>(run.U64(R.at(n))); };
        assert(run.r.reason == X64StopReason::Returned); // the run ends with live timers and their workers: nothing hangs
        assert(u("q1") != 0 && u("q2") != 0 && u("q1") != u("q2"));
        // A
        assert(d("ctqt1") == 1 && u("t1") != 0 && d("wait1") == 0 && d("count_a") == 1);
        assert(run.U64(kCbParam) != 0); // overwritten by the later callbacks; the first one is checked through count and below
        // B
        assert(d("ctqt2") == 1 && u("t2") != u("t1") && d("dtqt2") == 1);
        assert(d("count_b1") >= 3 && d("count_b2") == d("count_b1"));
        // C
        assert(d("count_c1") == d("count_b2") && d("change3") == 1 && d("count_c2") == d("count_c1") + 1 && d("count_c4") == d("count_c3"));
        // D
        assert(d("dtqt4a") == 1 && d("dtqt4b") == 0 && d("dtqt4b_err") == 87);
        assert(d("dtqt5") == 1 && d("done1_wait") == 0);
        // E
        assert(d("slow_started") == 1);
        assert(d("dtqt_e1") == 0 && d("dtqt_e1_err") == 997);
        assert(d("dtqex_e1") == 0 && d("dtqex_e1_err") == 997 && d("dtqex_e1b") == 0 && d("dtqex_e1b_err") == 6);
        assert(d("done2_wait") == 0 && d("slow_e1") == 1);
        assert(d("dtqt_e2") == 1 && d("slow_e2") == 2 && d("dtqex_e2") == 1);
        assert(d("dtqt_e3") == 0 && d("dtqt_e3_err") == 997 && d("done3_wait") == 0 && d("slow_e3") == 3 && d("dtq_e3") == 1);
        assert(d("dtqex_e4") == 1 && d("slow_e4") == 4);
        // F
        assert(d("ctqt6") == 1 && d("dtqt6") == 1 && d("dtqex_null") == 0 && d("dtqex_null_err") == 6);
        assert(run.U64(kCbFired) == 1 || (run.U64(kCbFired) & 0xFF) == 1); // TimerOrWaitFired = TRUE on every callback
    }
    // 2. The first callback's arguments, exactly: one run with only that timer.
    {
        Run run;
        RunGuest(run, [](Asm& a, auto k32, auto) {
            const uint64_t cb = a.Function();
            a.Emit({0x48, 0x89, 0x14, 0x25}); a.Imm32(static_cast<uint32_t>(kCbFired));
            a.Emit({0x48, 0x8B, 0x44, 0x24, 0x40});
            a.StoreRax(kCbParam);
            a.Call(k32("SetEvent"), {M(kEvt)});
            a.Return(0);
            const uint64_t main = a.Function();
            a.Call(k32("CreateEventW"), {I(0), I(0), I(0), I(0)});
            a.StoreRax(kEvt);
            a.Call(k32("CreateTimerQueueTimer"), {I(kSlots + 0x200), I(0), I(cb), I(0xABCD1234ull), I(2), I(0), I(0)});
            a.Call(k32("WaitForSingleObject"), {M(kEvt), I(kInf)});
            a.StoreRax(kSlots + 0x208);
            a.Return(0);
            return main;
        });
        assert(run.r.reason == X64StopReason::Returned && run.U64(kSlots + 0x208) == 0);
        assert(run.U64(kCbParam) == 0xABCD1234ull && (run.U64(kCbFired) & 0xFF) == 1);
        assert(run.ex.Threads().size() == 2); // main + the queue's worker
    }
    // 3. Parameter and handle validation, on the host side (no thread runs).
    {
        X64HybridExecutor ex;
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) {
            return ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        };
        auto err = [&] { uint32_t v = 0; ex.ReadU32(ex.Teb() + 0x68, v); return v; };
        const uint64_t out = kData + 0x40, cb = kCode + 0x100, kBogus = 0x123450;
        ex.WriteU64(out, 0);
        const uint64_t q = k32("CreateTimerQueue", {});
        assert(q != 0 && q != k32("CreateTimerQueue", {}));
        assert(k32("CreateTimerQueueTimer", {0, q, cb, 0, 0, 0, 0}) == 0 && err() == 87);     // no phNewTimer
        assert(k32("CreateTimerQueueTimer", {out, q, 0, 0, 0, 0, 0}) == 0 && err() == 87);    // no callback
        assert(k32("CreateTimerQueueTimer", {out, kBogus, cb, 0, 0, 0, 0}) == 0 && err() == 6); // not a queue
        assert(k32("CreateTimerQueueTimer", {out, ~0ull, cb, 0, 0, 0, 0}) == 0 && err() == 6);
        uint64_t zero = 0;
        assert(ex.ReadU64(out, zero) && zero == 0);
        assert(k32("CreateTimerQueueTimer", {out, q, cb, 5, 0xFFFFFFFF, 0, 0}) == 1);
        uint64_t t = 0;
        assert(ex.ReadU64(out, t) && t != 0);
        assert(k32("ChangeTimerQueueTimer", {kBogus, t, 1, 0}) == 0 && err() == 6);
        assert(k32("ChangeTimerQueueTimer", {q, kBogus, 1, 0}) == 0 && err() == 87);
        assert(k32("ChangeTimerQueueTimer", {q, t, 0xFFFFFFFF, 0}) == 1);
        assert(k32("DeleteTimerQueueTimer", {kBogus, t, 0}) == 0 && err() == 6);
        assert(k32("DeleteTimerQueueTimer", {q, kBogus, 0}) == 0 && err() == 87);
        assert(k32("DeleteTimerQueueTimer", {q, t, 0}) == 1);
        assert(k32("DeleteTimerQueueTimer", {q, t, 0}) == 0 && err() == 87);
        assert(k32("ChangeTimerQueueTimer", {q, t, 1, 0}) == 0 && err() == 87);
        assert(k32("DeleteTimerQueueEx", {0, 0}) == 0 && err() == 6);
        assert(k32("DeleteTimerQueueEx", {kBogus, 0}) == 0 && err() == 6);
        assert(k32("DeleteTimerQueue", {q}) == 1);
        assert(k32("DeleteTimerQueue", {q}) == 0 && err() == 6);                              // deleted: invalid
        assert(k32("CreateTimerQueueTimer", {out, q, cb, 0, 0, 0, 0}) == 0 && err() == 6);
    }
    std::cout << "[x64_hybrid] timer queues (CreateTimerQueue family: guest callbacks, change, delete modes, errors, clean shutdown) OK" << std::endl;
}

} // namespace thr

// ---- randomness family (x64_random.cpp), through the synthetic export tables + CallGuest ----
namespace rnd {

constexpr uint64_t kRegion = 0x100000, kRegionSize = 0x40000; // scratch: 256 KiB
constexpr uint64_t kBuf = kRegion, kBuf2 = kRegion + 0x20000, kSmall = kRegion + 0x3F000;
constexpr uint32_t kOk = 0, kInvalidHandle = 0xC0000008u, kInvalidParam = 0xC000000Du, kNotFound = 0xC0000225u;
constexpr uint32_t kNteBadUid = 0x80090001u, kNteBadFlags = 0x80090009u, kNteBadProvider = 0x80090013u,
                   kNteBadProvType = 0x80090014u, kNteBadKeyset = 0x80090016u, kNtePerm = 0x80090010u;
constexpr uint32_t kBcryptSystemRng = 0x2, kBcryptEntropyInBuffer = 0x1, kVerifyContext = 0xF0000000u;

struct Env {
    X64HybridExecutor ex;
    uint64_t advapi = 0, cryptbase = 0, bcrypt = 0, primitives = 0, ucrt = 0;
    explicit Env(std::optional<uint64_t> seed) {
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        assert(ex.MapRegion(kRegion, kRegionSize, "random scratch"));
        macky::X64CrtShimConfig cfg;
        cfg.random_seed = seed;
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        for (const char* dll : {"advapi32.dll", "cryptbase.dll", "bcrypt.dll", "bcryptprimitives.dll"}) assert(ex.AddLoaderModule(dll));
        ex.AddLoaderExport("ucrtbase.dll", "_errno"); // not in the family: only here to read errno
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flush the loader tables
        advapi = ex.LoaderModuleBase("advapi32.dll");
        cryptbase = ex.LoaderModuleBase("cryptbase.dll");
        bcrypt = ex.LoaderModuleBase("bcrypt.dll");
        primitives = ex.LoaderModuleBase("bcryptprimitives.dll");
        ucrt = ex.LoaderModuleBase("ucrtbase.dll");
        assert(advapi && cryptbase && bcrypt && primitives && ucrt);
    }
    uint64_t Call(uint64_t module, const char* name, std::initializer_list<uint64_t> a) {
        const uint64_t f = FindExport(ex, module, name);
        assert(f != 0);
        return ex.CallGuest(f, a);
    }
    uint32_t Err() { uint32_t v = 0; assert(ex.ReadU32(X64HybridExecutor::kTebVa + 0x68, v)); return v; }
    void ClearErr() { assert(ex.WriteU32(X64HybridExecutor::kTebVa + 0x68, 0)); }
    std::vector<uint8_t> Get(uint64_t va, size_t n) { std::vector<uint8_t> v(n); assert(ex.ReadMem(va, v.data(), n)); return v; }
    void Fill(uint64_t va, size_t n, uint8_t b) { std::vector<uint8_t> v(n, b); assert(ex.WriteMem(va, v.data(), n)); }
    void PutW(uint64_t va, const char16_t* s) { assert(ex.WriteMem(va, s, 2 * (std::char_traits<char16_t>::length(s) + 1))); }
    void PutA(uint64_t va, const char* s) { assert(ex.WriteMem(va, s, std::strlen(s) + 1)); }
    uint64_t GetU64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint32_t GetU32(uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; }
    uint32_t Bcrypt(const char* name, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call(bcrypt, name, a)); }
    // HCRYPTPROV through CryptAcquireContextW(PROV_RSA_AES, VERIFYCONTEXT).
    uint64_t Provider() {
        assert(Call(advapi, "CryptAcquireContextW", {kSmall, 0, 0, 24, kVerifyContext}) == 1);
        return GetU64(kSmall);
    }
    // BCRYPT_ALG_HANDLE for L"RNG".
    uint64_t RngHandle() {
        PutW(kSmall + 0x40, u"RNG");
        assert(Bcrypt("BCryptOpenAlgorithmProvider", {kSmall, kSmall + 0x40, 0, 0}) == kOk);
        return GetU64(kSmall);
    }
};

// SplitMix64 as the test's own oracle (independent of x64_random.cpp): little-endian byte stream.
struct Oracle {
    uint64_t s;
    explicit Oracle(uint64_t seed) : s(seed) {}
    std::vector<uint8_t> Bytes(size_t n) {
        std::vector<uint8_t> out;
        while (out.size() < n) {
            uint64_t z = (s += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            z ^= z >> 31;
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(z >> (8 * i)));
        }
        out.resize(n);
        return out;
    }
};

bool AllZero(const std::vector<uint8_t>& v) { return std::all_of(v.begin(), v.end(), [](uint8_t b) { return b == 0; }); }

// Every API of the family once, in a fixed order; returns the concatenated bytes.
std::vector<uint8_t> Sequence(Env& e) {
    std::vector<uint8_t> all;
    auto take = [&](uint64_t va, size_t n) { auto b = e.Get(va, n); all.insert(all.end(), b.begin(), b.end()); };
    assert(e.Call(e.advapi, "SystemFunction036", {kBuf, 32}) == 1);
    take(kBuf, 32);
    assert(e.Call(e.cryptbase, "SystemFunction036", {kBuf, 5}) == 1);
    take(kBuf, 5);
    assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, kBcryptSystemRng}) == kOk);
    take(kBuf, 16);
    assert(e.Call(e.primitives, "ProcessPrng", {kBuf, 9}) == 1);
    take(kBuf, 9);
    const uint64_t prov = e.Provider();
    assert(e.Call(e.advapi, "CryptGenRandom", {prov, 12, kBuf}) == 1);
    take(kBuf, 12);
    assert(e.Call(e.advapi, "CryptReleaseContext", {prov, 0}) == 1);
    assert(e.Call(e.ucrt, "rand_s", {kBuf}) == 0);
    take(kBuf, 4);
    const uint64_t h = e.RngHandle();
    assert(e.Bcrypt("BCryptGenRandom", {h, kBuf, 7, 0}) == kOk);
    take(kBuf, 7);
    assert(e.Bcrypt("BCryptCloseAlgorithmProvider", {h, 0}) == kOk);
    return all;
}

void TestRandomFamily() {
    // ---- deterministic mode: one stream, call order, seed decides ----
    {
        Env a(0x1234), b(0x1234), c(0x1235);
        const auto sa = Sequence(a), sb = Sequence(b), sc = Sequence(c);
        assert(sa.size() == 32 + 5 + 16 + 9 + 12 + 4 + 7);
        assert(sa == sb);                // same seed, same call sequence
        assert(sa != sc);                // another seed
        assert(sa == Oracle(0x1234).Bytes(sa.size())); // the documented stream: SplitMix64, little-endian bytes
        assert(!AllZero(sa));
        // The bytes depend on how much was asked before, not on which API or chunking asked.
        Env w(77), p(77);
        assert(w.Call(w.advapi, "SystemFunction036", {kBuf, 64}) == 1);
        assert(p.Call(p.advapi, "SystemFunction036", {kBuf, 24}) == 1);
        assert(p.Bcrypt("BCryptGenRandom", {0, kBuf2, 40, kBcryptSystemRng}) == kOk);
        auto whole = w.Get(kBuf, 64), part = p.Get(kBuf, 24), rest = p.Get(kBuf2, 40);
        part.insert(part.end(), rest.begin(), rest.end());
        assert(whole == part);
        // rand_s: the next 4 bytes of the stream, as a little-endian unsigned.
        Env r(5);
        assert(r.Call(r.ucrt, "rand_s", {kSmall}) == 0);
        const auto o = Oracle(5).Bytes(4);
        assert(r.GetU32(kSmall) == (o[0] | o[1] << 8 | o[2] << 16 | static_cast<uint32_t>(o[3]) << 24));
        // msvcp140!?_Random_device@std@@YAIXZ: 32 bits from the same stream, in eax (consecutive calls differ).
        {
            Env d(5), d2(5);
            const uint64_t f = d.ex.AddImportTrampoline("msvcp140.dll", "?_Random_device@std@@YAIXZ");
            const uint64_t f2 = d2.ex.AddImportTrampoline("msvcp140.dll", "?_Random_device@std@@YAIXZ");
            assert(f && f2);
            const auto o4 = Oracle(5).Bytes(12);
            std::array<uint32_t, 3> exp{}, got{}, got2{};
            for (int i = 0; i < 3; ++i)
                exp[i] = o4[4 * i] | o4[4 * i + 1] << 8 | o4[4 * i + 2] << 16 | static_cast<uint32_t>(o4[4 * i + 3]) << 24;
            for (int i = 0; i < 3; ++i) {
                got[i] = static_cast<uint32_t>(d.ex.CallGuest(f, {}));
                got2[i] = static_cast<uint32_t>(d2.ex.CallGuest(f2, {}));
            }
            assert(got == exp && got2 == exp);
            assert(got[0] != got[1] && got[1] != got[2]);
            // It shares the stream with the rest of the family: rand_s after two calls gives the third word.
            Env m(5);
            const uint64_t g = m.ex.AddImportTrampoline("msvcp140.dll", "?_Random_device@std@@YAIXZ");
            m.ex.CallGuest(g, {});
            m.ex.CallGuest(g, {});
            assert(m.Call(m.ucrt, "rand_s", {kSmall}) == 0 && m.GetU32(kSmall) == exp[2]);
        }
        // Seed 0 is a valid seed (not "unseeded"): reproducible too.
        Env z1(0), z2(0);
        assert(Sequence(z1) == Sequence(z2));
    }

    // ---- real mode: fills big buffers, does not fail, runs differ ----
    {
        Env e(std::nullopt), f(std::nullopt);
        constexpr size_t k64k = 0x10000;
        e.Fill(kBuf, k64k, 0);
        assert(e.Call(e.advapi, "SystemFunction036", {kBuf, k64k}) == 1);
        const auto x = e.Get(kBuf, k64k);
        assert(!AllZero(x));
        e.Fill(kBuf, k64k, 0);
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, k64k, kBcryptSystemRng}) == kOk);
        assert(!AllZero(e.Get(kBuf, k64k)) && e.Get(kBuf, k64k) != x);
        e.Fill(kBuf, k64k, 0);
        assert(e.Call(e.primitives, "ProcessPrng", {kBuf, k64k}) == 1);
        assert(!AllZero(e.Get(kBuf, k64k)));
        e.Fill(kBuf, k64k, 0);
        const uint64_t prov = e.Provider();
        assert(e.Call(e.advapi, "CryptGenRandom", {prov, k64k, kBuf}) == 1);
        assert(!AllZero(e.Get(kBuf, k64k)));
        assert(e.Call(e.ucrt, "rand_s", {kSmall}) == 0);
        {
            // Real mode: _Random_device returns fresh values (3 identical 32-bit draws: 2^-64) and two executors differ.
            const uint64_t g = e.ex.AddImportTrampoline("msvcp140.dll", "?_Random_device@std@@YAIXZ");
            const uint64_t h = f.ex.AddImportTrampoline("msvcp140.dll", "?_Random_device@std@@YAIXZ");
            const uint32_t a = static_cast<uint32_t>(e.ex.CallGuest(g, {})), b = static_cast<uint32_t>(e.ex.CallGuest(g, {})),
                           c = static_cast<uint32_t>(e.ex.CallGuest(g, {})), d = static_cast<uint32_t>(f.ex.CallGuest(h, {}));
            assert(!(a == b && b == c) && !(a == d && b == d));
        }
        // Two real executors do not share a stream (16 random bytes colliding: 2^-128).
        f.Fill(kBuf, 16, 0);
        e.Fill(kBuf, 16, 0);
        assert(e.Call(e.advapi, "SystemFunction036", {kBuf, 16}) == 1 && f.Call(f.advapi, "SystemFunction036", {kBuf, 16}) == 1);
        assert(e.Get(kBuf, 16) != f.Get(kBuf, 16));
    }

    for (std::optional<uint64_t> seed : {std::optional<uint64_t>(9), std::optional<uint64_t>()}) {
        Env e(seed);
        // ---- zero length: success, nothing written, no stream consumed (deterministic mode) ----
        e.Fill(kBuf, 16, 0xAB);
        assert(e.Call(e.advapi, "SystemFunction036", {kBuf, 0}) == 1);
        assert(e.Call(e.advapi, "SystemFunction036", {0, 0}) == 1); // NULL + 0 touches nothing
        assert(e.Call(e.primitives, "ProcessPrng", {kBuf, 0}) == 1);
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 0, kBcryptSystemRng}) == kOk);
        const uint64_t prov = e.Provider();
        assert(e.Call(e.advapi, "CryptGenRandom", {prov, 0, kBuf}) == 1);
        assert(e.Get(kBuf, 16) == std::vector<uint8_t>(16, 0xAB));
        // BOOLEAN / BOOL results are 1 exactly; only the requested bytes change.
        assert(e.Call(e.advapi, "SystemFunction036", {kBuf + 1, 14}) == 1);
        assert(e.Get(kBuf, 1)[0] == 0xAB && e.Get(kBuf + 15, 1)[0] == 0xAB);
        // ULONG length: the upper half of RDX is ignored (a 64-bit garbage length would otherwise not fit).
        assert(e.Call(e.advapi, "SystemFunction036", {kBuf, 0xDEAD000000000008ull}) == 1);
        // A buffer that ends in unmapped memory is an access violation: the call fails as a shim (no partial result is promised).
        {
            Env f(seed);
            assert(f.ex.CallGuest(FindExport(f.ex, f.advapi, "SystemFunction036"), {kRegion + kRegionSize - 4, 8}) == 0);
            assert(f.ex.GuestCallFailed());
        }

        // ---- BCryptGenRandom: flags and handles ----
        e.Fill(kBuf, 16, 0xCD);
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, 0}) == kInvalidParam);              // NULL handle, no flag
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, kBcryptEntropyInBuffer}) == kInvalidParam);
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, kBcryptSystemRng | kBcryptEntropyInBuffer}) == kInvalidParam);
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, 0x4}) == kInvalidParam);            // unknown flag
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, kBcryptSystemRng | 0x8}) == kInvalidParam);
        assert(e.Bcrypt("BCryptGenRandom", {0, 0, 16, kBcryptSystemRng}) == kInvalidParam);  // NULL buffer
        assert(e.Bcrypt("BCryptGenRandom", {0xBAD0, kBuf, 16, 0}) == kInvalidHandle);        // not an open handle
        assert(e.Get(kBuf, 16) == std::vector<uint8_t>(16, 0xCD));                           // nothing written on errors
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, kBcryptSystemRng}) == kOk);
        // The flag has to travel in the 32-bit dwFlags: junk in the upper half of R9 is ignored, as for a ULONG.
        assert(e.Bcrypt("BCryptGenRandom", {0, kBuf, 16, 0xFFFFFFFF00000002ull}) == kOk);

        // ---- BCryptOpenAlgorithmProvider / Close: "RNG" only ----
        e.PutW(kSmall + 0x40, u"rng"); // algorithm ids compare case-insensitively
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall, kSmall + 0x40, 0, 0}) == kOk);
        const uint64_t h = e.GetU64(kSmall);
        assert(h != 0 && (h & 0xF) == 0);
        assert(e.Bcrypt("BCryptGenRandom", {h, kBuf, 16, 0}) == kOk);                         // handle, flags 0
        assert(e.Bcrypt("BCryptGenRandom", {h, kBuf, 16, kBcryptEntropyInBuffer}) == kOk);    // entropy-in-buffer needs a handle
        assert(e.Bcrypt("BCryptGenRandom", {h, kBuf, 16, kBcryptSystemRng}) == kInvalidParam); // flag 2 needs a NULL handle
        e.PutW(kSmall + 0x80, u"RNG");
        e.PutW(kSmall + 0xC0, u"Microsoft Primitive Provider");
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall + 8, kSmall + 0x80, kSmall + 0xC0, 0}) == kOk);
        const uint64_t h2 = e.GetU64(kSmall + 8);
        assert(h2 != h);                                                                      // handles are distinct
        e.PutW(kSmall + 0xC0, u"Some Other Provider");
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall + 16, kSmall + 0x80, kSmall + 0xC0, 0}) == kNotFound);
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {0, kSmall + 0x80, 0, 0}) == kInvalidParam);        // NULL out
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall + 16, 0, 0, 0}) == kInvalidParam);          // NULL id
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall + 16, kSmall + 0x80, 0, 0x8}) == kInvalidParam); // HMAC flag
        e.PutW(kSmall + 0x100, u"NoSuchAlgorithm");
        assert(e.Bcrypt("BCryptOpenAlgorithmProvider", {kSmall + 16, kSmall + 0x100, 0, 0}) == kNotFound);
        assert(e.Bcrypt("BCryptCloseAlgorithmProvider", {h, 1}) == kInvalidParam);            // flags must be 0 (still open)
        assert(e.Bcrypt("BCryptCloseAlgorithmProvider", {h, 0}) == kOk);
        assert(e.Bcrypt("BCryptCloseAlgorithmProvider", {h, 0}) == kInvalidHandle);           // double close
        assert(e.Bcrypt("BCryptGenRandom", {h, kBuf, 16, 0}) == kInvalidHandle);              // closed handle
        assert(e.Bcrypt("BCryptGenRandom", {h2, kBuf, 16, 0}) == kOk);                        // the other one lives on
        assert(e.Bcrypt("BCryptCloseAlgorithmProvider", {0, 0}) == kInvalidHandle);
        // A real CNG algorithm that is not implemented (asymmetric, see test_x64_bcrypt): the run stops (ShimFailed), no made-up handle.
        {
            Env f(seed);
            f.PutW(kSmall + 0x100, u"RSA");
            assert(f.ex.CallGuest(FindExport(f.ex, f.bcrypt, "BCryptOpenAlgorithmProvider"), {kSmall + 16, kSmall + 0x100, 0, 0}) == 0);
            assert(f.ex.GuestCallFailed());
        }
    }
}

void TestRandomCryptoApi() {
    for (std::optional<uint64_t> seed : {std::optional<uint64_t>(3), std::optional<uint64_t>()}) {
        Env e(seed);
        const uint64_t out = kSmall;
        // ---- CryptAcquireContextW / A: success ----
        e.ClearErr();
        for (uint32_t type : {1u, 24u}) {
            e.Fill(out, 8, 0);
            assert(e.Call(e.advapi, "CryptAcquireContextW", {out, 0, 0, type, kVerifyContext}) == 1);
            assert(e.GetU64(out) != 0);
            assert(e.Call(e.advapi, "CryptAcquireContextA", {out + 8, 0, 0, type, kVerifyContext | 0x40}) == 1); // + CRYPT_SILENT
            assert(e.GetU64(out + 8) != 0 && e.GetU64(out + 8) != e.GetU64(out));
        }
        e.PutA(kSmall + 0x100, "Microsoft Enhanced RSA and AES Cryptographic Provider");
        assert(e.Call(e.advapi, "CryptAcquireContextA", {out, 0, kSmall + 0x100, 24, kVerifyContext}) == 1);
        e.PutW(kSmall + 0x200, u"Microsoft Base Cryptographic Provider v1.0");
        assert(e.Call(e.advapi, "CryptAcquireContextW", {out, 0, kSmall + 0x200, 1, kVerifyContext}) == 1);
        assert(e.Err() == 0); // success leaves the last error alone

        // ---- errors (FALSE + last error; *phProv zeroed) ----
        auto fails = [&](const char* fn, std::initializer_list<uint64_t> a, uint32_t err) {
            e.ClearErr();
            assert(e.Call(e.advapi, fn, a) == 0);
            assert(e.Err() == err);
        };
        e.Fill(out, 8, 0xFF);
        fails("CryptAcquireContextW", {0, 0, 0, 24, kVerifyContext}, 87);                       // NULL phProv: ERROR_INVALID_PARAMETER
        e.Fill(out, 8, 0xFF);
        fails("CryptAcquireContextW", {out, 0, 0, 7, kVerifyContext}, kNteBadProvType);         // unsupported type
        assert(e.GetU64(out) == 0);
        fails("CryptAcquireContextW", {out, 0, 0, 0, kVerifyContext}, kNteBadProvType);
        fails("CryptAcquireContextW", {out, 0, 0, 24, kVerifyContext | 0x8}, kNteBadFlags);     // VERIFYCONTEXT + NEWKEYSET
        e.PutW(kSmall + 0x300, u"MyContainer");
        fails("CryptAcquireContextW", {out, kSmall + 0x300, 0, 24, kVerifyContext}, kNteBadFlags); // container with VERIFYCONTEXT
        fails("CryptAcquireContextW", {out, 0, kSmall + 0x300, 24, kVerifyContext}, kNteBadProvider); // unknown provider name
        fails("CryptAcquireContextA", {out, 0, kSmall + 0x100 + 4, 24, kVerifyContext}, kNteBadProvider);
        fails("CryptAcquireContextW", {out, 0, 0, 24, 0}, kNteBadKeyset);                        // default container: no key store
        fails("CryptAcquireContextW", {out, kSmall + 0x300, 0, 24, 0}, kNteBadKeyset);
        fails("CryptAcquireContextW", {out, kSmall + 0x300, 0, 24, 0x8}, kNtePerm);              // CRYPT_NEWKEYSET
        fails("CryptAcquireContextW", {out, kSmall + 0x300, 0, 24, 0x10}, kNtePerm);             // CRYPT_DELETEKEYSET

        // ---- CryptGenRandom / CryptReleaseContext ----
        const uint64_t prov = e.Provider();
        e.Fill(kBuf, 32, 0);
        assert(e.Call(e.advapi, "CryptGenRandom", {prov, 32, kBuf}) == 1);
        assert(!AllZero(e.Get(kBuf, 32)));
        fails("CryptGenRandom", {0xBAD0, 8, kBuf}, kNteBadUid);                                  // not a provider
        fails("CryptGenRandom", {0, 8, kBuf}, kNteBadUid);
        fails("CryptReleaseContext", {prov, 5}, kNteBadFlags);                                   // flags must be 0, still open
        assert(e.Call(e.advapi, "CryptGenRandom", {prov, 8, kBuf}) == 1);
        e.ClearErr();
        assert(e.Call(e.advapi, "CryptReleaseContext", {prov, 0}) == 1);
        assert(e.Err() == 0);
        fails("CryptGenRandom", {prov, 8, kBuf}, kNteBadUid);                                    // released
        fails("CryptReleaseContext", {prov, 0}, kNteBadUid);                                     // double release
        fails("CryptReleaseContext", {0, 0}, kNteBadUid);

        // ---- rand_s: errno_t, *out written; NULL -> EINVAL in both the result and errno ----
        const uint64_t errno_p = e.Call(e.ucrt, "_errno", {});
        assert(errno_p != 0 && e.ex.WriteU32(errno_p, 0));
        e.Fill(out, 4, 0xFF);
        assert(e.Call(e.ucrt, "rand_s", {out}) == 0 && e.GetU32(errno_p) == 0);
        std::set<uint32_t> distinct;
        for (int i = 0; i < 8; ++i) {
            assert(e.Call(e.ucrt, "rand_s", {out}) == 0);
            distinct.insert(e.GetU32(out));
        }
        assert(distinct.size() > 1);
        assert(e.Call(e.ucrt, "rand_s", {0}) == 22 && e.GetU32(errno_p) == 22);

        // ---- the synthetic export tables list the family (guests may resolve by name hash) ----
        for (const auto& [mod, fn] : std::initializer_list<std::pair<uint64_t, const char*>>{
                 {e.advapi, "SystemFunction036"}, {e.advapi, "CryptAcquireContextA"}, {e.advapi, "CryptAcquireContextW"},
                 {e.advapi, "CryptGenRandom"}, {e.advapi, "CryptReleaseContext"}, {e.cryptbase, "SystemFunction036"},
                 {e.bcrypt, "BCryptGenRandom"}, {e.bcrypt, "BCryptOpenAlgorithmProvider"},
                 {e.bcrypt, "BCryptCloseAlgorithmProvider"}, {e.primitives, "ProcessPrng"}, {e.ucrt, "rand_s"}}) {
            assert(FindExport(e.ex, mod, fn) != 0);
        }
    }
    std::cout << "[x64_hybrid] randomness family (RtlGenRandom, BCryptGenRandom, CryptGenRandom, ProcessPrng, rand_s: seed, errors, zero length, 64 KiB) OK" << std::endl;
}

// AoMRT_s.exe's allocator reserves ~4 GiB of big blocks it never frees and takes a NULL from VirtualAlloc as fatal (rip 0x1425b3dc7:
// the string builder adds 0x18 to a NULL block and writes [0]). Windows x64 has a 128 TiB space: the arena must hold far more than
// the old 4 GiB without the host committing it, and a released block must come back zeroed.
void TestVirtualAllocBeyondFourGiB() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    static_assert(X64HybridExecutor::kVirtualSize >= 0x10'0000'0000ull);
    constexpr uint64_t kBlock = 0x5BEF19CAull; // 1.5 GiB: one of AoM's reservations
    std::vector<uint64_t> blocks;
    for (int i = 0; i < 10; ++i) { // 15 GiB reserved, more than the old arena
        const uint64_t a = ex.VirtualAlloc(0, kBlock, 0x2000, 0x04); // MEM_RESERVE
        assert(a >= X64HybridExecutor::kVirtualBase && (a & 0xFFFF) == 0);
        for (uint64_t b : blocks) assert(a >= b + kBlock || a + kBlock <= b);
        blocks.push_back(a);
    }
    // A 64 KiB MEM_COMMIT|MEM_RESERVE after all of that still succeeds and is usable.
    const uint64_t small = ex.VirtualAlloc(0, 0x10000, 0x3000, 0x04);
    assert(small != 0);
    const uint64_t v = 0x1122334455667788ull;
    assert(ex.WriteU64(small, v) && ex.WriteU64(small + 0xFFF8, v));
    // Commit inside a big reservation, write at both ends, release it and reserve again: the memory is zero.
    const uint64_t big = blocks[0];
    assert(ex.VirtualAlloc(big, 0x1000, 0x1000, 0x04) == big);
    assert(ex.WriteU64(big, v));
    assert(ex.VirtualFree(big, 0, 0x8000));
    const uint64_t again = ex.VirtualAlloc(0, kBlock, 0x3000, 0x04);
    assert(again == big); // first fit reuses the freed range
    uint64_t z = ~0ull;
    assert(ex.ReadU64(again, z) && z == 0 && ex.ReadU64(again + 0x1234000, z) && z == 0);
    // A request larger than the arena fails with NULL (the guest's own check, not a crash).
    assert(ex.VirtualAlloc(0, X64HybridExecutor::kVirtualSize, 0x2000, 0x04) == 0);
    std::cout << "[x64_hybrid] VirtualAlloc: 15 GiB of reservations, then 64 KiB commits; released blocks come back zeroed OK" << std::endl;
}

// VirtualAlloc(NULL) after a guest reservation at a fixed address outside the arena (AoMRT_s.exe probes
// 0x147147000 first): the first-fit cursor must not drop below the arena, or the next section view
// lands on a range with no memory behind it.
void TestVirtualAllocAfterFixedReservation() {
    X64HybridExecutor ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    assert(ex.VirtualAlloc(0x147147000ull, 0x1001000, 0x3000, 0x40) != 0);
    const uint64_t a = ex.VirtualAlloc(0, 0x5e597b, 0x3000, 0x02);
    assert(a >= X64HybridExecutor::kVirtualBase && a < X64HybridExecutor::kVirtualBase + X64HybridExecutor::kVirtualSize);
    uint8_t probe[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    assert(ex.WriteMem(a + 0x5e5973, probe, 8) && ex.WriteMem(a, probe, 8)); // last bytes of the view
    const uint64_t b = ex.VirtualAlloc(0, 0x1000, 0x3000, 0x04);
    assert(b >= a + 0x5e6000);
    std::cout << "[x64_hybrid] VirtualAlloc(NULL) after a fixed reservation outside the arena OK" << std::endl;
}

} // namespace rnd

// ---------------------------------------------------------------------------------------------
// Guest exceptions (x64_exceptions.cpp): every case runs as guest code and enters through the
// guest-visible ntdll!KiUserExceptionDispatcher, like a fault on Windows x64.
namespace exc {

using macky::X64ExceptionCounters;
constexpr uint64_t kCounter = 0x11000, kVerdict = 0x11008, kSehCells = 0x11010, kHookCells = 0x11040, kSkip = 0x11080,
                   kLog = 0x11100, kTable = 0x11600, kUnwind = 0x11700, kArgs = 0x11800, kSlot = 0x11900;
constexpr uint32_t kContinueExecution = 0xFFFFFFFFu, kContinueSearch = 0;

struct Env {
    X64HybridExecutor ex;
    uint64_t ntdll = 0, k32 = 0;
    Code c;
    Env() {
        Code ret;
        ret.Emit({0xC3});
        Setup(ex, ret);
        macky::X64CrtShimConfig cfg;
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        assert(ex.AddLoaderModule("ntdll.dll") && ex.AddLoaderModule("kernel32.dll"));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flush the loader tables
        ntdll = ex.LoaderModuleBase("ntdll.dll");
        k32 = ex.LoaderModuleBase("kernel32.dll");
        assert(ntdll && k32);
    }
    uint64_t Nt(const char* n) { const uint64_t f = FindExport(ex, ntdll, n); assert(f); return f; }
    uint64_t K32(const char* n) { const uint64_t f = FindExport(ex, k32, n); assert(f); return f; }
    void Load() { assert(c.b.size() < 0x1000 && ex.WriteMem(kCode, c.b.data(), c.b.size())); }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    void Put(uint64_t va, uint64_t v) { assert(ex.WriteU64(va, v)); }
    // movabs rax, f; call rax
    void CallAbs(uint64_t f) { c.Emit({0x48, 0xB8}); c.Imm64(f); c.Emit({0xFF, 0xD0}); }
    // Guest PVECTORED_EXCEPTION_HANDLER: logs record + context fields (64 bytes per call at kLog:
    // code, address, nparams, info[0], info[1], ctx.Rip, ctx.EFlags, info[2]), adds kSkip[n] to
    // ctx.Rip, returns the dword at kVerdict.
    uint64_t Recorder() {
        const uint64_t at = c.Here();
        c.Emit({0x49, 0xBB}); c.Imm64(kCounter);               // movabs r11, counter
        c.Emit({0x4D, 0x8B, 0x0B, 0x4D, 0x89, 0xCA, 0x49, 0xC1, 0xE2, 0x06}); // mov r9,[r11]; mov r10,r9; shl r10,6
        c.Emit({0x49, 0xBB}); c.Imm64(kLog);                   // movabs r11, log
        c.Emit({0x4D, 0x01, 0xD3, 0x48, 0x8B, 0x01,            // add r11,r10; mov rax,[rcx] (record)
                0x44, 0x8B, 0x10, 0x4D, 0x89, 0x13,            // code
                0x4C, 0x8B, 0x50, 0x10, 0x4D, 0x89, 0x53, 0x08, // address
                0x44, 0x8B, 0x50, 0x18, 0x4D, 0x89, 0x53, 0x10, // nparams
                0x4C, 0x8B, 0x50, 0x20, 0x4D, 0x89, 0x53, 0x18, // info[0]
                0x4C, 0x8B, 0x50, 0x28, 0x4D, 0x89, 0x53, 0x20, // info[1]
                0x48, 0x8B, 0x51, 0x08,                        // mov rdx,[rcx+8] (context)
                0x4C, 0x8B, 0x92, 0xF8, 0, 0, 0, 0x4D, 0x89, 0x53, 0x28, // Rip
                0x44, 0x8B, 0x52, 0x44, 0x4D, 0x89, 0x53, 0x30, // EFlags
                0x4C, 0x8B, 0x50, 0x30, 0x4D, 0x89, 0x53, 0x38}); // info[2]
        c.Emit({0x49, 0xBA}); c.Imm64(kSkip);                  // movabs r10, skip
        c.Emit({0x4F, 0x8B, 0x14, 0xCA,                        // mov r10,[r10+r9*8]
                0x4C, 0x01, 0x92, 0xF8, 0, 0, 0,               // add [rdx+0xF8], r10
                0x49, 0xFF, 0xC1});                            // inc r9
        c.Emit({0x49, 0xBB}); c.Imm64(kCounter);
        c.Emit({0x4D, 0x89, 0x0B});                            // mov [r11], r9
        c.Emit({0x49, 0xBB}); c.Imm64(kVerdict);
        c.Emit({0x41, 0x8B, 0x03, 0xC3});                      // mov eax,[r11]; ret
        return at;
    }
    // Handler / filter taking EXCEPTION_POINTERS*: Rip += 2, EXCEPTION_CONTINUE_EXECUTION.
    uint64_t SkipTwo() {
        const uint64_t at = c.Here();
        c.Emit({0x48, 0x8B, 0x41, 0x08, 0x48, 0x83, 0x80, 0xF8, 0, 0, 0, 0x02, 0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0xC3});
        return at;
    }
    // Language handler (rec, frame, ctx, dc): logs EstablisherFrame and a count at kSehCells,
    // ctx.Rip += 2, ExceptionContinueExecution.
    uint64_t SehHandler() {
        const uint64_t at = c.Here();
        c.Emit({0x49, 0xBB}); c.Imm64(kSehCells);
        c.Emit({0x49, 0x89, 0x13, 0x49, 0xFF, 0x43, 0x08,      // mov [r11],rdx; inc qword [r11+8]
                0x4D, 0x89, 0x4B, 0x10,                        // mov [r11+0x10], r9 (DispatcherContext)
                0x49, 0x83, 0x80, 0xF8, 0, 0, 0, 0x02,         // add qword [r8+0xF8], 2
                0x31, 0xC0, 0xC3});                            // xor eax,eax; ret
        return at;
    }
    // One RUNTIME_FUNCTION at kTable for [begin, end) with `sub rsp, 0x28` as its 4-byte prolog and
    // `handler` (RVA from kCode) as its exception handler; `data` follows as HandlerData. Registered
    // through the guest's RtlAddFunctionTable.
    void FunctionTable(uint64_t begin, uint64_t end, uint64_t handler, const std::vector<uint32_t>& data = {}) {
        const uint32_t rt[3] = {static_cast<uint32_t>(begin - kCode), static_cast<uint32_t>(end - kCode),
                                static_cast<uint32_t>(kUnwind - kCode)};
        assert(ex.WriteMem(kTable, rt, sizeof(rt)));
        std::vector<uint8_t> ui = {0x09, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00}; // v1|EHANDLER, prolog 4, UWOP_ALLOC_SMALL 0x28
        const uint32_t h = static_cast<uint32_t>(handler - kCode);
        ui.insert(ui.end(), reinterpret_cast<const uint8_t*>(&h), reinterpret_cast<const uint8_t*>(&h) + 4);
        for (uint32_t d : data) ui.insert(ui.end(), reinterpret_cast<const uint8_t*>(&d), reinterpret_cast<const uint8_t*>(&d) + 4);
        assert(ex.WriteMem(kUnwind, ui.data(), ui.size()));
        assert(ex.CallGuest(Nt("RtlAddFunctionTable"), {kTable, 1, kCode}) == 1);
    }
    struct Log { uint32_t code; uint64_t address; uint32_t nparams; uint64_t info0, info1, rip; uint32_t eflags; uint64_t info2; };
    Log Entry(size_t i) {
        const uint64_t b = kLog + 64 * i;
        return {static_cast<uint32_t>(U64(b)), U64(b + 8), static_cast<uint32_t>(U64(b + 0x10)), U64(b + 0x18), U64(b + 0x20),
                U64(b + 0x28), static_cast<uint32_t>(U64(b + 0x30)), U64(b + 0x38)};
    }
    void Skips(std::initializer_list<uint64_t> s) { uint64_t at = kSkip; for (uint64_t v : s) { Put(at, v); at += 8; } }
    void AddVeh(uint64_t handler, uint32_t verdict) {
        assert(ex.WriteU32(kVerdict, verdict));
        assert(ex.CallGuest(K32("AddVectoredExceptionHandler"), {1, handler}) != 0);
    }
};

// Which undecodable bytes are guest exceptions and which are executor gaps.
void TestClassifier() {
    auto cls = [](std::initializer_list<uint8_t> b) { std::vector<uint8_t> v(b); return macky::X64ClassifyUndecodable(v.data(), v.size()); };
    using namespace macky;
    assert(cls({0x0F, 0x0B}) == kX64StatusIllegalInstruction);              // ud2
    assert(cls({0x0F, 0xFF, 0x00}) == kX64StatusIllegalInstruction);        // ud0
    assert(cls({0x06}) == kX64StatusIllegalInstruction);                    // push es (i64)
    assert(cls({0xD5, 0x08, 0x5A, 0x2C}) == kX64StatusIllegalInstruction);  // AoMRT 0x143778d44 (encrypted)
    assert(cls({0x62, 0xF1, 0x7C, 0x48, 0x58, 0xC1}) == kX64StatusIllegalInstruction); // EVEX: no AVX-512 in CPUID
    assert(cls({0x66, 0xC5, 0xF8, 0x58, 0xC1}) == kX64StatusIllegalInstruction); // VEX after 66
    assert(cls({0xF4}) == kX64StatusPrivilegedInstruction);                 // hlt
    assert(cls({0xFA}) == kX64StatusPrivilegedInstruction);                 // cli
    assert(cls({0xF3, 0x6C}) == kX64StatusPrivilegedInstruction);           // rep insb (AoMRT port-I/O trap)
    assert(cls({0x0F, 0x20, 0xC0}) == kX64StatusPrivilegedInstruction);     // mov rax, cr0
    assert(cls({0x0F, 0xA2}) == 0);                                         // cpuid: valid, an executor gap if missing
    assert(cls({0xC5, 0xF8, 0x58, 0xC1}) == 0);                             // vaddps: valid
    assert(cls({0x0F}) == 0);                                               // truncated: never guessed
    std::cout << "[x64_hybrid] exceptions: invalid vs unsupported bytes (#UD, privileged, executor gap) OK" << std::endl;
}

// VEH takes #UD (ud2, and a one-byte opcode invalid in 64-bit mode), skips it, execution resumes.
void TestVehIllegalInstruction() {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x31, 0xC0});                 // xor eax, eax
    const uint64_t ud = e.c.Here();
    e.c.Emit({0x0F, 0x0B});                 // ud2
    const uint64_t push_es = e.c.Here();
    e.c.Emit({0x06});                       // invalid in 64-bit mode
    e.c.Emit({0xB8}); e.c.Imm32(0x1234);    // mov eax, 0x1234
    e.c.Emit({0xC3});
    const uint64_t veh = e.Recorder();
    e.Load();
    e.Skips({2, 1});
    e.AddVeh(veh, kContinueExecution);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x1234);
    assert(e.U64(kCounter) == 2);
    const auto a = e.Entry(0), b = e.Entry(1);
    assert(a.code == macky::kX64StatusIllegalInstruction && a.address == ud && a.rip == ud && a.nparams == 0);
    assert(b.code == macky::kX64StatusIllegalInstruction && b.address == push_es && b.rip == push_es);
    const auto st = X64ExceptionCounters(e.ex);
    assert(st.delivered == 2 && st.veh_handled == 2 && st.by_code.at(macky::kX64StatusIllegalInstruction) == 2);
    std::cout << "[x64_hybrid] exceptions: VEH handles #UD and skips it OK" << std::endl;
}

// int3 / int 3 / hlt / in: codes, ExceptionAddress, Context.Rip, parameters.
void TestBreakpointAndPrivileged() {
    Env e;
    const uint64_t main = e.c.Here();
    const uint64_t cc = e.c.Here();
    e.c.Emit({0xCC});                       // int3
    const uint64_t cd = e.c.Here();
    e.c.Emit({0xCD, 0x03});                 // int 3
    const uint64_t hlt = e.c.Here();
    e.c.Emit({0xF4});                       // hlt
    const uint64_t in = e.c.Here();
    e.c.Emit({0xEC});                       // in al, dx
    e.c.Emit({0xB8}); e.c.Imm32(0x42);
    e.c.Emit({0xC3});
    const uint64_t veh = e.Recorder();
    e.Load();
    e.Skips({1, 1, 1, 1});
    e.AddVeh(veh, kContinueExecution);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x42);
    assert(e.U64(kCounter) == 4);
    const auto a = e.Entry(0), b = e.Entry(1), h = e.Entry(2), i = e.Entry(3);
    // int3: address and Rip at the CC byte, one parameter (BREAKPOINT_BREAK = 0).
    assert(a.code == macky::kX64StatusBreakpoint && a.address == cc && a.rip == cc && a.nparams == 1 && a.info0 == 0);
    // int 3 (CD 03): Rip one byte in, on the 03.
    assert(b.code == macky::kX64StatusBreakpoint && b.address == cd + 1 && b.rip == cd + 1);
    assert(h.code == macky::kX64StatusPrivilegedInstruction && h.address == hlt && h.rip == hlt && h.nparams == 0);
    assert(i.code == macky::kX64StatusPrivilegedInstruction && i.address == in && i.rip == in);
    std::cout << "[x64_hybrid] exceptions: int3 / int 3 / hlt / in (codes and addresses) OK" << std::endl;
}

// Access violation: ExceptionInformation = {0 read / 1 write / 8 execute, address}.
void TestAccessViolation() {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x48, 0xB8}); e.c.Imm64(0x3008);  // movabs rax, 0x3008 (unmapped)
    const uint64_t w = e.c.Here();
    e.c.Emit({0x89, 0x08});                     // mov [rax], ecx
    const uint64_t rd = e.c.Here();
    e.c.Emit({0x8B, 0x08});                     // mov ecx, [rax]
    e.c.Emit({0x48, 0xB8}); e.c.Imm64(0x5000);  // movabs rax, 0x5000
    e.c.Emit({0xFF, 0xE0});                     // jmp rax (fetch from unmapped)
    const uint64_t after = e.c.Here();
    e.c.Emit({0xB8}); e.c.Imm32(0x77);
    e.c.Emit({0xC3});
    const uint64_t veh = e.Recorder();
    e.Load();
    e.Skips({2, 2, after - 0x5000});            // the execute fault resumes after the jmp
    e.AddVeh(veh, kContinueExecution);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x77);
    assert(e.U64(kCounter) == 3);
    const auto a = e.Entry(0), b = e.Entry(1), c = e.Entry(2);
    assert(a.code == macky::kX64StatusAccessViolation && a.address == w && a.nparams == 2 && a.info0 == 1 && a.info1 == 0x3008);
    assert(b.code == macky::kX64StatusAccessViolation && b.address == rd && b.nparams == 2 && b.info0 == 0 && b.info1 == 0x3008);
    assert(c.code == macky::kX64StatusAccessViolation && c.address == 0x5000 && c.rip == 0x5000 && c.info0 == 8 && c.info1 == 0x5000);
    std::cout << "[x64_hybrid] exceptions: access violations (read / write / execute, ExceptionInformation) OK" << std::endl;
}

// Wow64PrepareForException runs first, in guest code, with (ExceptionRecord, ContextRecord) at the
// Windows offsets (rsp + 0x4F0, rsp); then the VEH.
void TestWow64HookFirst() {
    Env e;
    const uint64_t main = e.c.Here();
    const uint64_t ud = e.c.Here();
    e.c.Emit({0x0F, 0x0B, 0xC3});
    const uint64_t hook = e.c.Here();
    e.c.Emit({0x49, 0xBB}); e.c.Imm64(kHookCells);
    e.c.Emit({0x49, 0x89, 0x0B, 0x49, 0x89, 0x53, 0x08,   // mov [r11],rcx; mov [r11+8],rdx
              0x48, 0x8D, 0x44, 0x24, 0x08, 0x49, 0x89, 0x43, 0x10}); // lea rax,[rsp+8]; mov [r11+0x10],rax
    e.c.Emit({0x48, 0xB8}); e.c.Imm64(kCounter);
    e.c.Emit({0x48, 0x8B, 0x00, 0x49, 0x89, 0x43, 0x18,   // [r11+0x18] = VEH calls so far
              0x8B, 0x01, 0x49, 0x89, 0x43, 0x20, 0xC3}); // [r11+0x20] = record->ExceptionCode; ret
    const uint64_t veh = e.Recorder();
    e.Load();
    e.Skips({2});
    e.AddVeh(veh, kContinueExecution);
    e.Put(e.ex.Wow64PrepareForExceptionSlot(), hook);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned);
    const uint64_t rec = e.U64(kHookCells), ctx = e.U64(kHookCells + 8), rsp = e.U64(kHookCells + 0x10);
    assert(rec == ctx + 0x4F0 && ctx == rsp && (ctx & 0xF) == 0);
    assert(e.U64(kHookCells + 0x18) == 0 && e.U64(kCounter) == 1);           // before the VEH
    assert(static_cast<uint32_t>(e.U64(kHookCells + 0x20)) == macky::kX64StatusIllegalInstruction);
    uint64_t rip = 0;
    assert(e.ex.ReadU64(ctx + 0xF8, rip) && rip == e.Entry(0).rip + 2 && e.Entry(0).rip == ud); // VEH wrote the same CONTEXT
    // Machine frame above the record (the kernel's): Rip, CS 0x33, EFlags, Rsp, SS 0x2B.
    uint64_t mf_rip = 0, mf_cs = 0;
    assert(e.ex.ReadU64(ctx + 0x598, mf_rip) && mf_rip == ud && e.ex.ReadU64(ctx + 0x5A0, mf_cs) && mf_cs == 0x33);
    std::cout << "[x64_hybrid] exceptions: Wow64PrepareForException hook first, (record, context) at rsp+0x4F0 / rsp OK" << std::endl;
}

// VEH returns EXCEPTION_CONTINUE_SEARCH; the frame's .pdata handler (RtlAddFunctionTable) takes it.
// leaf = true: the fault is in a function without .pdata (a leaf), called from the one that has it.
void TestVehThenSeh(bool leaf) {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});     // sub rsp, 0x28
    const uint64_t call_f = e.c.Here();
    e.c.Emit({0xE8}); e.c.Imm32(0);         // call f (patched)
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t leaf_fn = e.c.Here();
    e.c.Emit({0x0F, 0x0B, 0xC3});           // leaf: ud2; ret
    const uint64_t f = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});     // sub rsp, 0x28 (prolog)
    if (leaf) {
        e.c.Emit({0xE8}); e.c.Imm32(static_cast<uint32_t>(leaf_fn - (e.c.Here() + 4)));
    } else {
        e.c.Emit({0x0F, 0x0B});             // ud2
    }
    e.c.Emit({0x49, 0xBB}); e.c.Imm64(kSehCells + 0x18);
    e.c.Emit({0x49, 0x89, 0x23});           // mov [r11], rsp (f's frame)
    e.c.Emit({0xB8}); e.c.Imm32(7);
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t f_end = e.c.Here();
    const int32_t rel = static_cast<int32_t>(f - (call_f + 5));
    std::memcpy(&e.c.b[call_f - kCode + 1], &rel, 4);
    const uint64_t veh = e.Recorder();
    const uint64_t seh = e.SehHandler();
    e.Load();
    e.Skips({0});
    e.AddVeh(veh, kContinueSearch);
    e.FunctionTable(f, f_end, seh);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 7);
    assert(e.U64(kCounter) == 1 && e.U64(kSehCells + 8) == 1);
    assert(e.U64(kSehCells) == e.U64(kSehCells + 0x18)); // EstablisherFrame = f's rsp after its prolog
    // DISPATCHER_CONTEXT: ControlPc inside f (the call's return address for the leaf case), ImageBase, FunctionEntry.
    const uint64_t dc = e.U64(kSehCells + 0x10);
    assert(e.U64(dc) == (leaf ? f + 9 : f + 4) && e.U64(dc + 8) == kCode && e.U64(dc + 0x10) == kTable);
    assert(e.Entry(0).address == (leaf ? leaf_fn : f + 4));
    const auto st = X64ExceptionCounters(e.ex);
    assert(st.seh_handled == 1 && st.veh_handled == 0);
    std::cout << "[x64_hybrid] exceptions: VEH continue-search then .pdata handler" << (leaf ? " (fault in a leaf frame)" : "")
              << " OK" << std::endl;
}

// __try / __except through __C_specific_handler: SCOPE_TABLE in HandlerData, EXCEPTION_EXECUTE_HANDLER,
// RtlUnwindEx back into the frame, the __except block runs with the frame's rsp.
void TestCSpecificHandler() {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    const uint64_t call_g = e.c.Here();
    e.c.Emit({0xE8}); e.c.Imm32(0);
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t thunk = e.c.Here();
    e.c.Emit({0xFF, 0x25}); e.c.RipDisp(kSlot); // jmp [__C_specific_handler]
    const uint64_t g = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    const uint64_t try_begin = e.c.Here();
    e.c.Emit({0x31, 0xC9, 0xB8, 1, 0, 0, 0, 0x99, 0xF7, 0xF9}); // xor ecx,ecx; mov eax,1; cdq; idiv ecx
    const uint64_t try_end = e.c.Here();
    e.c.Emit({0xB8, 1, 0, 0, 0, 0xEB, 0x05});   // mov eax, 1; jmp out
    const uint64_t except_block = e.c.Here();
    e.c.Emit({0xB8, 0x0E, 0, 0, 0});            // __except: mov eax, 0xE
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});   // out:
    const uint64_t g_end = e.c.Here();
    const int32_t rel = static_cast<int32_t>(g - (call_g + 5));
    std::memcpy(&e.c.b[call_g - kCode + 1], &rel, 4);
    e.Load();
    e.Put(kSlot, e.Nt("__C_specific_handler"));
    // SCOPE_TABLE: Count 1, {BeginAddress, EndAddress, HandlerAddress = 1 (EXCEPTION_EXECUTE_HANDLER), JumpTarget}.
    e.FunctionTable(g, g_end, thunk, {1, static_cast<uint32_t>(try_begin - kCode), static_cast<uint32_t>(try_end - kCode), 1,
                                      static_cast<uint32_t>(except_block - kCode)});
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0xE);
    const auto st = X64ExceptionCounters(e.ex);
    assert(st.by_code.at(macky::kX64StatusIntegerDivideByZero) == 1 && st.unwinds == 1);
    std::cout << "[x64_hybrid] exceptions: __try/__except (__C_specific_handler, RtlUnwindEx) on divide by zero OK" << std::endl;
}


// C++ EH (vcruntime140 __CxxFrameHandler3): g() { Obj o; /* state 0, dtor funclet counts at kCounter */
// try { thrower(); /* state 1 */ } catch (T v) { /* funclet, state 2 */ } } with the MSVC x64 tables (FuncInfo
// 0x19930522, unwind map, try map, IP-to-state map, UnwindHelp at frame + 0x40). thrower raises 0xE06D7363 {magic,
// &int 0x55, ThrowInfo(int), image}. mode 0: catch (int) -> the funclet returns the continuation, which reads the
// copied catch variable (0x155) and the object before the try is not destroyed; mode 1: catch (double) does not match
// -> main's __except (0xE) after g is unwound (the destructor runs once); mode 2: catch (int) does `throw;` -> main's
// __except, destructor once; mode 3: catch (int) does `throw;` inside its own try/catch(...) (nested in the funclet):
// the inner catch ends, the outer returns normally (0x155).
void TestCxxFrameHandler3(int mode) {
    Env e;
    constexpr uint64_t kEh = 0x11C00, kObj = 0x11BF0;
    const uint64_t slot_csh = kSlot, slot_fh3 = kSlot + 8, slot_throw = kSlot + 0x10, slot_raise = kSlot + 0x18;
    auto rva = [](uint64_t va) { return static_cast<uint32_t>(va - kCode); };
    auto call_rel = [&](uint64_t target) { e.c.Emit({0xE8}); e.c.Imm32(static_cast<uint32_t>(target - (e.c.Here() + 4))); };
    // main: __try { g(); } __except (1) { return 0xE; }
    const uint64_t main = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    const uint64_t main_try = e.c.Here();
    const size_t call_g_at = e.c.b.size();
    e.c.Emit({0xE8}); e.c.Imm32(0);
    e.c.Emit({0x90});
    const uint64_t main_try_end = e.c.Here();
    e.c.Emit({0xEB, 0x05});
    const uint64_t main_except = e.c.Here();
    e.c.Emit({0xB8, 0x0E, 0, 0, 0});
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t main_end = e.c.Here();
    const uint64_t csh = e.c.Here();
    e.c.Emit({0xFF, 0x25}); e.c.RipDisp(slot_csh);
    const uint64_t fh3 = e.c.Here();
    e.c.Emit({0xFF, 0x25}); e.c.RipDisp(slot_fh3);
    // g
    const uint64_t g = e.c.Here();
    const int32_t rel_g = static_cast<int32_t>(g - (kCode + call_g_at + 5));
    std::memcpy(&e.c.b[call_g_at + 1], &rel_g, 4);
    e.c.Emit({0x48, 0x83, 0xEC, 0x48});
    e.c.Emit({0x48, 0xC7, 0x44, 0x24, 0x40, 0xFE, 0xFF, 0xFF, 0xFF}); // UnwindHelp = -2
    const uint64_t s0 = e.c.Here();
    e.c.Emit({0x90});
    const uint64_t try_begin = e.c.Here();
    const size_t call_thrower_at = e.c.b.size();
    e.c.Emit({0xE8}); e.c.Imm32(0);
    e.c.Emit({0x90});
    const uint64_t try_end = e.c.Here();
    e.c.Emit({0xB8, 1, 0, 0, 0, 0xEB, 0x09});
    const uint64_t cont = e.c.Here();
    e.c.Emit({0x8B, 0x44, 0x24, 0x30, 0x05, 0x00, 0x01, 0x00, 0x00}); // eax = catch var + 0x100
    e.c.Emit({0x48, 0x83, 0xC4, 0x48, 0xC3});
    const uint64_t g_end = e.c.Here();
    // catch funclet (rdx = g's frame)
    const uint64_t funclet = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    uint64_t inner_try = 0, inner_try_end = 0;
    if (mode >= 2) {
        e.c.Emit({0x48, 0x89, 0x54, 0x24, 0x20});        // keep rdx
        inner_try = e.c.Here();
        e.c.Emit({0x31, 0xC9, 0x31, 0xD2, 0xFF, 0x15}); e.c.RipDisp(slot_throw); // throw;
        e.c.Emit({0x90});
        inner_try_end = e.c.Here();
    }
    const uint64_t inner_cont = e.c.Here();
    e.c.Emit({0x48, 0x8D, 0x05}); e.c.RipDisp(cont);     // lea rax, [cont]
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t funclet_end = e.c.Here();
    // inner catch(...) funclet of mode 3 (rdx = g's frame): continues at inner_cont
    const uint64_t inner_funclet = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    e.c.Emit({0x48, 0x8D, 0x05}); e.c.RipDisp(inner_cont);
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t inner_funclet_end = e.c.Here();
    // destructor funclet of state 0
    const uint64_t dtor = e.c.Here();
    e.c.Emit({0x49, 0xBB}); e.c.Imm64(kCounter);
    e.c.Emit({0x49, 0xFF, 0x03, 0xC3});
    // thrower: RaiseException(0xE06D7363, EXCEPTION_NONCONTINUABLE, 4, kArgs)
    const uint64_t thrower = e.c.Here();
    const int32_t rel_t = static_cast<int32_t>(thrower - (kCode + call_thrower_at + 5));
    std::memcpy(&e.c.b[call_thrower_at + 1], &rel_t, 4);
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    e.c.Emit({0xB9}); e.c.Imm32(0xE06D7363);
    e.c.Emit({0xBA, 1, 0, 0, 0, 0x41, 0xB8, 4, 0, 0, 0});
    e.c.Emit({0x49, 0xB9}); e.c.Imm64(kArgs);
    e.c.Emit({0xFF, 0x15}); e.c.RipDisp(slot_raise);
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t thrower_end = e.c.Here();
    (void)call_rel;
    e.Load();
    e.Put(slot_csh, e.Nt("__C_specific_handler"));
    e.Put(slot_fh3, e.ex.AddImportTrampoline("vcruntime140.dll", "__CxxFrameHandler3"));
    e.Put(slot_throw, e.ex.AddImportTrampoline("vcruntime140.dll", "_CxxThrowException"));
    e.Put(slot_raise, e.K32("RaiseException"));
    // EH data (RVAs from kCode)
    const uint64_t td_int = kEh, td_dbl = kEh + 0x20, ct = kEh + 0x40, cta = kEh + 0x60, ti = kEh + 0x70, unwind_map = kEh + 0x80,
                   try_map = kEh + 0xA0, handlers = kEh + 0xE0, ipmap = kEh + 0x100, funcinfo = kEh + 0x180,
                   inner_handlers = kEh + 0x1C0;
    assert(e.ex.WriteMem(td_int + 16, ".H", 3) && e.ex.WriteMem(td_dbl + 16, ".N", 3));
    const uint32_t ct_w[7] = {1, rva(td_int), 0, 0xFFFFFFFFu, 0, 4, 0};   // simple type, PMD {0,-1,0}, size 4
    assert(e.ex.WriteMem(ct, ct_w, sizeof(ct_w)));
    const uint32_t cta_w[2] = {1, rva(ct)};
    assert(e.ex.WriteMem(cta, cta_w, sizeof(cta_w)));
    const uint32_t ti_w[4] = {0, 0, 0, rva(cta)};
    assert(e.ex.WriteMem(ti, ti_w, sizeof(ti_w)));
    // states: 0 object, 1 try, 2 catch funclet, 3 inner try (mode 3), 4 inner catch(...)
    const int32_t um[10] = {-1, static_cast<int32_t>(rva(dtor)), 0, 0, 0, 0, 2, 0, 2, 0};
    assert(e.ex.WriteMem(unwind_map, um, sizeof(um)));
    const uint32_t tries[10] = {3, 3, 4, 1, rva(inner_handlers), 1, 1, 4, 1, rva(handlers)}; // inner try first (MSVC order)
    const bool nested = mode == 3;
    assert(e.ex.WriteMem(try_map, tries + (nested ? 0 : 5), nested ? 40 : 20));
    const uint32_t h_w[5] = {0, rva(mode == 1 ? td_dbl : td_int), 0x30, rva(funclet), 0x20};
    assert(e.ex.WriteMem(handlers, h_w, sizeof(h_w)));
    const uint32_t ih_w[5] = {0x40, 0, 0, rva(inner_funclet), 0x20};                          // catch (...)
    assert(e.ex.WriteMem(inner_handlers, ih_w, sizeof(ih_w)));
    std::vector<int32_t> ips = {static_cast<int32_t>(rva(g)), -1, static_cast<int32_t>(rva(s0)), 0,
                                static_cast<int32_t>(rva(try_begin)), 1, static_cast<int32_t>(rva(try_end)), 0,
                                static_cast<int32_t>(rva(funclet)), 2};
    if (nested) {
        ips.insert(ips.end(), {static_cast<int32_t>(rva(inner_try)), 3, static_cast<int32_t>(rva(inner_try_end)), 2,
                               static_cast<int32_t>(rva(inner_funclet)), 4});
    }
    ips.insert(ips.end(), {static_cast<int32_t>(rva(nested ? inner_funclet_end : funclet_end)), -1});
    assert(e.ex.WriteMem(ipmap, ips.data(), ips.size() * 4));
    const uint32_t fi[10] = {0x19930522, nested ? 5u : 3u, rva(unwind_map), nested ? 2u : 1u, rva(try_map),
                             static_cast<uint32_t>(ips.size() / 2), rva(ipmap), 0x40, 0, 1};
    assert(e.ex.WriteMem(funcinfo, fi, sizeof(fi)));
    const uint64_t args[4] = {0x19930520, kObj, ti, kCode};
    assert(e.ex.WriteMem(kArgs, args, sizeof(args)) && e.ex.WriteU32(kObj, 0x55));
    // .pdata: main (CSH), g / funclets (FH3), thrower (plain)
    auto ui = [&](uint64_t at, uint8_t flags, uint8_t alloc, std::vector<uint32_t> tail) {
        std::vector<uint8_t> u = {static_cast<uint8_t>(1 | (flags << 3)), 0x04, 0x01, 0x00, 0x04, static_cast<uint8_t>(0x02 | (((alloc - 8) / 8) << 4)), 0, 0};
        for (uint32_t d : tail) u.insert(u.end(), reinterpret_cast<const uint8_t*>(&d), reinterpret_cast<const uint8_t*>(&d) + 4);
        assert(e.ex.WriteMem(at, u.data(), u.size()));
        return rva(at);
    };
    const uint32_t ui_main = ui(kUnwind, 1, 0x28, {rva(csh), 1, rva(main_try), rva(main_try_end), 1, rva(main_except)});
    const uint32_t ui_g = ui(kUnwind + 0x40, 3, 0x48, {rva(fh3), rva(funcinfo)});
    const uint32_t ui_f = ui(kUnwind + 0x60, 3, 0x28, {rva(fh3), rva(funcinfo)});
    const uint32_t ui_t = ui(kUnwind + 0x80, 0, 0x28, {});
    const uint32_t rt[18] = {rva(main), rva(main_end), ui_main, rva(g), rva(g_end), ui_g, rva(funclet), rva(funclet_end), ui_f,
                             rva(inner_funclet), rva(inner_funclet_end), ui_f, rva(thrower), rva(thrower_end), ui_t, 0, 0, 0};
    assert(e.ex.WriteMem(kTable, rt, sizeof(rt)));
    assert(e.ex.CallGuest(e.Nt("RtlAddFunctionTable"), {kTable, 5, kCode}) == 1);
    X64RunResult r = e.ex.Run(main, 100000);
    if (r.reason != X64StopReason::Returned) std::cout << "  stop: " << r.error << " rip=" << std::hex << r.final_cpu.rip << " rsp=" << r.final_cpu.gpr[X64CpuState::RSP] << std::dec << std::endl;
    assert(r.reason == X64StopReason::Returned);
    const uint64_t want = (mode == 0 || mode == 3) ? 0x155 : 0xE;
    if (r.final_cpu.gpr[X64CpuState::RAX] != want) std::cout << "  rax=" << std::hex << r.final_cpu.gpr[X64CpuState::RAX] << " counter=" << e.U64(kCounter) << std::dec << std::endl;
    assert(r.final_cpu.gpr[X64CpuState::RAX] == want);
    assert(e.U64(kCounter) == ((mode == 0 || mode == 3) ? 0u : 1u)); // the object before the try: destroyed only when g is left
    const char* what[] = {"catch (int) and continuation", "no matching catch: destructors on the way out",
                          "`throw;` from the catch block", "`throw;` caught inside the catch block"};
    std::cout << "[x64_hybrid] exceptions: C++ __CxxFrameHandler3, " << what[mode] << " OK" << std::endl;
}

// RaiseException(code, flags, n, args): record with parameters, ExceptionAddress = return address,
// EXCEPTION_CONTINUE_EXECUTION returns from RaiseException.
void TestRaiseException() {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28});
    e.c.Emit({0xB9}); e.c.Imm32(0xE0000001);    // mov ecx, code
    e.c.Emit({0x31, 0xD2});                     // xor edx, edx
    e.c.Emit({0x41, 0xB8}); e.c.Imm32(3);       // mov r8d, 3
    e.c.Emit({0x49, 0xB9}); e.c.Imm64(kArgs);   // movabs r9, args
    e.CallAbs(e.K32("RaiseException"));
    const uint64_t after = e.c.Here();
    e.c.Emit({0xB8}); e.c.Imm32(0x55);
    e.c.Emit({0x48, 0x83, 0xC4, 0x28, 0xC3});
    const uint64_t veh = e.Recorder();
    e.Load();
    e.Put(kArgs, 0x111); e.Put(kArgs + 8, 0x222); e.Put(kArgs + 16, 0x333);
    e.Skips({0});
    e.AddVeh(veh, kContinueExecution);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x55);
    const auto a = e.Entry(0);
    assert(a.code == 0xE0000001u && a.address == after && a.rip == after && a.nparams == 3);
    assert(a.info0 == 0x111 && a.info1 == 0x222 && a.info2 == 0x333);
    assert(X64ExceptionCounters(e.ex).raised == 1);
    // Nobody handles it: the run ends with the code and address (second chance).
    Env u;
    u.c = e.c;
    u.Load();
    r = u.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::UnhandledException && r.exception_code == 0xE0000001u && r.exception_address == after);
    std::cout << "[x64_hybrid] exceptions: RaiseException with parameters (handled, then unhandled) OK" << std::endl;
}

// A VEH that never returns: NtContinue (syscall through the ntdll stub) with a modified CONTEXT, as
// AoMRT's hook does. Rax, a nonvolatile (R12) and Rip come from the CONTEXT.
void TestNtContinue() {
    Env e;
    const uint64_t main = e.c.Here();
    e.c.Emit({0x41, 0x54, 0x48, 0x83, 0xEC, 0x20});  // push r12; sub rsp, 0x20
    e.c.Emit({0x31, 0xC0, 0x45, 0x31, 0xE4});        // xor eax,eax; xor r12d,r12d
    e.c.Emit({0x0F, 0x0B});                          // ud2
    e.c.Emit({0x4C, 0x89, 0xE2});                    // mov rdx, r12
    e.c.Emit({0x48, 0x83, 0xC4, 0x20, 0x41, 0x5C, 0xC3});
    const uint64_t veh = e.c.Here();
    e.c.Emit({0x48, 0x83, 0xEC, 0x28,                // sub rsp, 0x28
              0x48, 0x8B, 0x41, 0x08,                // mov rax, [rcx+8]
              0x48, 0xC7, 0x40, 0x78, 0x77, 0, 0, 0, // ctx.Rax = 0x77
              0x48, 0xC7, 0x80, 0xD8, 0, 0, 0, 0x99, 0, 0, 0, // ctx.R12 = 0x99
              0x48, 0x83, 0x80, 0xF8, 0, 0, 0, 0x02, // ctx.Rip += 2
              0x48, 0x89, 0xC1, 0x31, 0xD2});        // mov rcx, rax; xor edx, edx
    e.CallAbs(e.Nt("NtContinue"));
    e.c.Emit({0xCC});                                // never reached
    e.Load();
    assert(e.ex.CallGuest(e.Nt("RtlAddVectoredExceptionHandler"), {0, veh}) != 0);
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned);
    assert(r.final_cpu.gpr[X64CpuState::RAX] == 0x77 && r.final_cpu.gpr[X64CpuState::RDX] == 0x99);
    const auto st = X64ExceptionCounters(e.ex);
    assert(st.nt_continue == 1 && st.veh_handled == 0);
    std::cout << "[x64_hybrid] exceptions: NtContinue from a handler with a modified CONTEXT OK" << std::endl;
}

// Unhandled: second chance ends the run; then SetUnhandledExceptionFilter's filter fixes it.
void TestUnhandledAndTopFilter() {
    Env e;
    const uint64_t main = e.c.Here();
    const uint64_t ud = e.c.Here();
    e.c.Emit({0x0F, 0x0B});
    e.c.Emit({0xB8}); e.c.Imm32(0x99);
    e.c.Emit({0xC3});
    const uint64_t filter = e.SkipTwo();
    e.Load();
    X64RunResult r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::UnhandledException && r.exception_code == macky::kX64StatusIllegalInstruction &&
           r.exception_address == ud);
    assert(X64ExceptionCounters(e.ex).unhandled == 1);
    assert(e.ex.CallGuest(e.K32("SetUnhandledExceptionFilter"), {filter}) == 0);
    r = e.ex.Run(main, 10000);
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RAX] == 0x99);
    assert(X64ExceptionCounters(e.ex).filter_handled == 1);
    std::cout << "[x64_hybrid] exceptions: second chance stop, top-level filter OK" << std::endl;
}

// The guest reads KiUserExceptionDispatcher and finds the Windows instructions (nothing patched in).
void TestKiBytesGuestVisible() {
    Env e;
    const uint64_t ki = e.Nt("KiUserExceptionDispatcher");
    uint8_t b[0x2B] = {};
    assert(e.ex.ReadMem(ki, b, sizeof(b)));
    const uint8_t head[] = {0xFC, 0x48, 0x8B, 0x05};
    const uint8_t mid[] = {0x48, 0x85, 0xC0, 0x74, 0x0D, 0x48, 0x89, 0xE2, 0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x04, 0x00, 0x00, 0xFF, 0xD0,
                           0x48, 0x89, 0xE2, 0x48, 0x8D, 0x8C, 0x24, 0xF0, 0x04, 0x00, 0x00, 0xE8};
    assert(std::memcmp(b, head, 4) == 0 && std::memcmp(b + 8, mid, sizeof(mid)) == 0 && b[0x2A] == 0xCC);
    std::cout << "[x64_hybrid] exceptions: KiUserExceptionDispatcher bytes are the real prologue OK" << std::endl;
}

// 100k #UD traps through KiUserExceptionDispatcher + one VEH: time per trap.
void TestTrapBenchmark() {
    Env e;
    constexpr uint32_t kTraps = 100000;
    const uint64_t main = e.c.Here();
    e.c.Emit({0xB9}); e.c.Imm32(kTraps);           // mov ecx, n
    e.c.Emit({0x0F, 0x0B, 0xFF, 0xC9, 0x75, 0xFA}); // L: ud2; dec ecx; jnz L
    e.c.Emit({0xC3});
    const uint64_t veh = e.SkipTwo();
    e.Load();
    assert(e.ex.CallGuest(e.K32("AddVectoredExceptionHandler"), {1, veh}) != 0);
    macky::SetX64ExceptionTrace(e.ex, true, 256, false); // the AoMRT configuration: dedup keeps it O(1)
    const auto t0 = std::chrono::steady_clock::now();
    X64RunResult r = e.ex.Run(main, 100000000);
    const auto t1 = std::chrono::steady_clock::now();
    assert(r.reason == X64StopReason::Returned && r.final_cpu.gpr[X64CpuState::RCX] == 0);
    const auto st = X64ExceptionCounters(e.ex);
    assert(st.delivered == kTraps && st.veh_handled == kTraps);
    const auto tr = macky::X64ExceptionTrace(e.ex);
    assert(tr.size() == 1 && tr[0].count == kTraps);
    const double us = std::chrono::duration<double, std::micro>(t1 - t0).count() / kTraps;
    std::printf("[x64_hybrid] exceptions: %u #UD traps (Ki + VEH + NtContinue path) %.2f us/trap, %.1f guest steps/trap OK\n",
                kTraps, us, static_cast<double>(r.steps) / kTraps);
}

void TestExceptions() {
    TestClassifier();
    TestVehIllegalInstruction();
    TestBreakpointAndPrivileged();
    TestAccessViolation();
    TestWow64HookFirst();
    TestVehThenSeh(false);
    TestVehThenSeh(true);
    TestCSpecificHandler();
    for (int mode = 0; mode < 4; ++mode) TestCxxFrameHandler3(mode);
    TestRaiseException();
    TestNtContinue();
    TestUnhandledAndTopFilter();
    TestKiBytesGuestVisible();
    TestTrapBenchmark();
}

} // namespace exc

// Real PE32+: AoMRT_s.exe from the user's Steam library (read-only). Every address, count and step number below
// belongs to Steam buildid 26901076 (the exe updated on 2026-12-12, sha256
// 7170d0307495ca2b4cf0fda2d2b624ced0b5a3f3664440e12253dcfbb5ac823a, 218,081 .pdata entries); another build moves
// them (re-derive them with MACKY_X64_AOM_IMPORTS, MACKY_X64_EXCEPTIONS, MACKY_X64_DUMP_DIR and MACKY_X64_AOM_STEPS).
// Entry 0x14370df80 calls __security_init_cookie (0x14370ec48), which reads GetSystemTimeAsFileTime,
// GetCurrentThreadId, GetCurrentProcessId and QueryPerformanceCounter, then jumps to __scrt_common_main_seh.
//
// Measured startup (static TLS + 2 TLS callbacks, then the entry point, deterministic):
//  - _initterm_e table 0x143cf1b50..0x143cf1b68: 2/2 initializers return 0.
//  - _initterm table 0x143ce3ce0..0x143cf1b28: 7112 initializers; 14 complete before the anti-tamper. They read
//    game\config\game.cfg, data.bar, render.bar, create 2 worker threads (start 0x1425ea460, real guest threads:
//    they take a std::mutex and wait on their events) and run AVX (VEX) code.
//  - Initializer #15 (0x14371db00) allocates through the anti-tamper's heap, which resolves RtlCreateHeap /
//    RtlAllocateHeap / RtlFreeHeap / RtlReAllocateHeap / RtlSizeHeap / RtlDestroyHeap by FNV-1a name hash walking
//    PEB->Ldr export tables (RtlCreateHeap is called from 0x1438b244b, in 0x1438b1c5c).
//  - Then the anti-tamper builds its syscall table: PEB (0x1438d0d70, gs:[0x60], cached by 0x1438cabc4 at
//    [0x1453fe7e0]) -> Ldr -> 2nd InLoadOrder entry = ntdll; every export named Nt* goes into a map keyed by address;
//    walking it in address order gives each name's number (NtGetTickCount, not a stub, is skipped), stored as
//    hash(name) -> number. Its SYSCALL wrappers (the first at 0x1438d0d9e) pass hash("Nt...") to the lookup at
//    0x1438b6fcc and SYSCALL; after the first ones they jump to a `syscall; ret` gadget planted in a random RWX page.
//    The same walk keeps KiUserExceptionDispatcher and 5 more entry points by hash; 0x14377c99c reads the
//    `mov rax, [rip + x]` of KiUserExceptionDispatcher and writes its handler 0x1438aff29 (lea at 0x14377cbd8) into
//    Wow64PrepareForException (exception hook; a mismatch jumps into still-encrypted code).
//  - Syscalls seen: NtAllocateVirtualMemory (a 16 MiB RWX block right after the image, 0x147162000), NtProtectVirtualMemory,
//    NtFlushInstructionCache, a Toolhelp process snapshot looking for lsass.exe (NtQuerySystemInformation(5) +
//    NtCreateSection + NtMapViewOfSection/NtUnmapViewOfSection + NtClose), NtQueryInformationProcess(0) +
//    NtReadVirtualMemory over PEB->Ldr, NtQueryVirtualMemory(MemoryMappedFilenameInformation) on the image, which it
//    formats as \\.\GLOBALROOT + NT path with swprintf_s(L"%.*ls") (0x1410ce060, calling the CRT from 0x1410ce09f).
//  - __stdio_common_vswprintf_s (UCRT printf family) formats, with XOR-obfuscated templates,
//    \\.\GLOBALROOT\Device\HarddiskVolume3\...\Age of Mythology Retold\athens.dat (6 MB, next to
//    the exe) and passes it to the game's own CreateFileW (0x1438b4bf8): it resolves
//    ntdll!RtlDosPathNameToNtPathName_U (hash 0x280771943fbb75c2, cached at 0x1453fe438), builds
//    OBJECT_ATTRIBUTES (OBJ_CASE_INSENSITIVE) and calls NtCreateFile through its SYSCALL wrapper
//    (0x80100080, FileAttributes 0x80, share READ, FILE_OPEN, SYNCHRONOUS_IO_NONALERT |
//    NON_DIRECTORY_FILE), then frees the NT name with RtlFreeHeap (hash 0xf6af3bb4dc3ae595) on
//    GetProcessHeap(). 0x1438b777c only checks that the file opens (CreateFileW at 0x1438b789f, closed right after);
//    0x1438b7cac opens it again (0x1438b7e1d) and keeps the handle: NtCreateSection on the file (0x1438b4ae8,
//    PAGE_READONLY), its size (0x1438b5790, NtQueryInformationFile).
//  - Clock check on athens.dat (right after the open/section above): GetSystemTime (kernelbase,
//    resolved by hash 0x9901bad9060f680f, tail-jumped from 0x1438c6809, returns to 0x1438b7eae),
//    SystemTimeToFileTime (hash 0xc7aa756d4b7283db, 0x1438c91a0), the file's times (0x1438b57f4,
//    NtQueryInformationFile), "file newer than now" and FileTimeToSystemTime (hash 0xa46eb944b9470d97, 0x1438c453c)
//    "year < 2005" would clear a flag at [rbx+0x878] (a stack object here, 0x7f0ffdf8; the stores are at
//    0x1438b7efa / 0x1438b7f1a / 0x1438b7f2a). It needs the guest's "now" to be after the file's mtime, so the clock
//    starts at the host's wall clock (TestAomClockFlag checks the flag survives, and that it is cleared with the old
//    fixed 2026-01-01 origin). Then 0x1438b7b48 maps the view of the section (NtMapViewOfSection).
//  - advapi32!SystemFunction036 (RtlGenRandom, imported by name, x64_random.cpp) is called four times, all from
//    0x14393c2a1 (returning to 0x14391e40e). The test seeds the stream (cfg.random_seed) so any dependence of the step
//    count on the bytes is reproducible. After it the guest scans the view of athens.dat backwards for a trailer,
//    then keeps running initializer #15 (RtlAllocateHeap, memcpy, strncmp loops) for ~230 M steps. VirtualAlloc(NULL)
//    used to place that view below the arena, over unmapped memory, once the guest had reserved the RWX block
//    (fixed: TestVirtualAllocAfterFixedReservation).
//  - Encrypted code, decrypted on #UD (x64_exceptions.cpp): the direct CALL at 0x14377e9aa (in 0x14377c99c, right
//    after NtProtectVirtualMemory + NtFlushInstructionCache) lands on 0x14378b92c, still encrypted
//    (27 bd 75 e9 ...). Those bytes are invalid opcodes, so the CPU raises #UD (0xC000001D) and the kernel
//    enters ntdll!KiUserExceptionDispatcher, which calls the Wow64PrepareForException hook first. The hook
//    (0x1438aff29) saves the registers and calls 0x14378c30c: for 0xC000001D it skips a real `0f 0b` (Rip += 2),
//    otherwise it looks Rip up in its map and decrypts that function in place; 0xC0000096 with `f3 6c` at Rip is its
//    port-I/O map; 80000003 / 80000004 / Dr7 != 0 go to its debug-register path (the maps and the decryptor were
//    described on the previous build and not re-derived here). Then it resumes with NtContinue(Context, FALSE)
//    through its own SYSCALL wrapper (0x1438b6114 -> 0x1438d0e11). No VEH is registered. Five such traps
//    (0x14378b92c, 0x14378c23c, 0x14378c24a, 0x14378c24b, 0x1437aa394), each resumed at the decrypted code. Then
//    NtSetInformationThread(-2, ThreadHideFromDebugger, NULL, 0), at ~244.6 M steps.
//  - NtCreateEvent (number 3) from the `syscall; ret` gadget at 0x4002106f0 (the anti-tamper's RWX page):
//    &handle, EVENT_ALL_ACCESS (0x1F0003), OBJECT_ATTRIBUTES without a name (Attributes 0x20), NotificationEvent.
//    Called by the CreateEvent-like helper 0x1438b4a68 (wrapper 0x1438e050a) from 0x1437ab0c0, in the function
//    decrypted at 0x1437aa394, which stores the handle at [0x1453fbb70] and calls 0x1437ab5dc (decrypted on #UD
//    next). NT synchronization objects share State::handles with kernel32's (RegisterNtSync). Then NtSetEvent and
//    two NtCreateThreadEx (0x1FFFFF, current process, CreateFlags 0x44 = HIDE_FROM_DEBUGGER | BYPASS_PROCESS_FREEZE,
//    an attribute list with the CLIENT_ID): start 0x1437ba798 (param 0) and 0x1437b6740 (param 0x2710), real guest
//    threads that run and decrypt their own code the same way (see the per-thread summary and the stop below).
//  - Stop: 462,303,230 steps, UnsupportedImport kernelbase.dll!OpenProcessToken (from 0x1438c7ff0), inside initializer
//    0x14011aecc = _initterm #2030 (2029 of 7112 done; #2029 = 0x140113ea4 finished). NtOpenProcess (0x11) now runs
//    (Process object for the guest PID); NtResetWriteWatch (0x22) runs (MEM_WRITE_WATCH). An earlier build stopped at UnsupportedImport ucrt!_wcsupr_s (368,591,624 steps), then at the next
//    hash-resolved NULL call (386,725,850 steps).
//  - WinMain is not reached.
void TestAomRetoldPrologue() {
    const char* env_path = std::getenv("MACKY_AOM_EXE");
    const char* path = (env_path && *env_path) ? env_path
        : (std::filesystem::exists("/Volumes/Teban SSD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe")
            ? "/Volumes/Teban SSD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe"
            : "/Volumes/Teban SD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe");
    if (!std::filesystem::exists(path)) {
        std::cout << "[x64_hybrid] AoMRT_s.exe not found, real test skipped" << std::endl;
        return;
    }
    macky::Pe64Image pe;
    assert(pe.LoadFromFile(path));
    assert(pe.EntryPointVa() == 0x14370df80ull);

    X64HybridExecutor ex;
    // Playing in a window: several guest threads at once unless MACKY_THREADS says otherwise (docs/hilos-invitados-estudio.md,
    // 12.2b). Headless runs keep the deterministic mode.
    if (const char* t = std::getenv("MACKY_THREADS"); (!t || !*t) && std::getenv("MACKY_X64_AOM_WINDOW"))
        ex.SetThreadMode(macky::X64ThreadMode::Concurrent);
    assert(ex.LoadPe(pe));
    if (const char* d = std::getenv("MACKY_X64_AOM_D3D12"); d && *d && std::strcmp(d, "0") != 0)
        ex.SetGuestDllDirectory(std::filesystem::path(path).parent_path().string());
    // Measurement: MACKY_X64_NATIVE=<module built by macky_recomp from this exe> runs it natively (docs/x64-aot.md).
    if (const char* mod = std::getenv("MACKY_X64_NATIVE")) {
        std::string err;
        const bool ok = ex.LoadNativeModule(mod, err);
        std::printf("[x64_hybrid]   native module %s: %s\n", mod, ok ? "loaded" : err.c_str());
        assert(ok);
    }
    constexpr uint64_t kCookieVa = 0x1450f8cc0ull;    // __security_cookie
    constexpr uint64_t kCookieNotVa = 0x1450f8d00ull; // __security_cookie_complement
    constexpr uint64_t kDefaultCookie = 0x2b992ddfa232ull;
    uint64_t cookie = 0;
    assert(ex.ReadU64(kCookieVa, cookie) && cookie == kDefaultCookie);

    macky::X64CrtShimStats stats;
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Age of Mythology Retold\\AoMRT_s.exe";
    cfg.stats = &stats;
    cfg.random_seed = 0x4D41434B59ull; // reproducible RtlGenRandom / BCryptGenRandom bytes (exact step counts below)
    // steam_api64.dll goes through the real steam_bridge. ctest must never open Steam on the host: the launcher is inert
    // (RestartAppIfNecessary reports "could not relaunch"). With Steam running and a license for AppID 1934680,
    // SteamInternal_SteamAPI_Init connects for real; without it the bridge's honest failure is what AoM sees.
    cfg.steam_config.emplace();
    cfg.steam_config->url_launcher = [](const std::string&) { return false; };
    cfg.path_map.emplace_back("C:\\Program Files (x86)\\Steam\\steamapps\\common\\Age of Mythology Retold",
                              std::filesystem::path(path).parent_path().string());
    cfg.trace_files = std::getenv("MACKY_X64_TRACE_FILES") != nullptr;
    // C:\Users\macky (the profile SHGetKnownFolderPath reports: AoM looks for C:\Users\macky\Games and creates what it needs
    // under it) is an empty scratch folder on the host, the only writable prefix: neither the real home nor the install folder
    // is ever written. Removed when the test ends. MACKY_X64_AOM_PROFILE=<dir> uses that folder instead and never removes
    // it, so preferences and the first-run flow carry over between live runs.
    struct ScratchProfile {
        std::string dir;
        bool keep = false;
        ScratchProfile() {
            if (const char* p = std::getenv("MACKY_X64_AOM_PROFILE"); p && *p) {
                keep = true;
                dir = std::filesystem::absolute(p).string();
                std::filesystem::create_directories(std::filesystem::path(dir) / "Users" / "macky");
                std::printf("[x64_hybrid]   persistent profile %s\n", dir.c_str());
                return;
            }
            std::string tmpl = (std::filesystem::temp_directory_path() / "macky_aom_profile_XXXXXX").string();
            const char* made = ::mkdtemp(tmpl.data());
            assert(made != nullptr);
            dir = made;
            std::filesystem::create_directories(std::filesystem::path(dir) / "Users" / "macky");
        }
        ~ScratchProfile() {
            if (keep) return;
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } profile;
    // The run signs in with the developer's own Steam account: whatever the game writes to it (Steam Cloud saves, stats,
    // achievements, Workshop) stays in this folder. Always on here, no switch; login and license are still the real ones.
    cfg.steam_isolation_dir = profile.dir + "/steam_isolated";
    // The player's app only: the invitations sent from a lobby reach the friend.
    if (const char* v = std::getenv("MACKY_STEAM_INVITES")) cfg.steam_isolation_invites = *v == '1';
    cfg.path_map.emplace_back("C:\\Users", profile.dir + "/Users"); // C:\Users exists (read-only); only C:\Users\macky is writable
    cfg.writable_prefixes.push_back("C:\\Users\\macky");
    // The player's app only: "TestWebClient.exe=/host/program;..." answers the game's sign-in window, and the session it gets is
    // kept in MACKY_X64_CREDENTIALS. Test runs set neither, so they stay signed out, also on a copied profile.
    if (const char* list = std::getenv("MACKY_X64_CHILD_PROGRAMS")) {
        std::stringstream ss(list);
        for (std::string item; std::getline(ss, item, ';');)
            if (const size_t eq = item.find('='); eq != std::string::npos) {
                std::string name = item.substr(0, eq);
                for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                cfg.child_programs[name] = item.substr(eq + 1);
            }
    }
    if (const char* c = std::getenv("MACKY_X64_CREDENTIALS")) cfg.credentials_path = c;
    // The splash the game shows after ours, so both are the same picture: its own list, one further on each launch as the
    // game does, handed to it with its documented launch parameter (movies/splash/SplashOrder.xml).
    std::string hero_image;
    if (std::getenv("MACKY_X64_AOM_WINDOW")) {
        const std::string splash = std::filesystem::path(path).parent_path().string() + "/game/movies/splash/";
        std::vector<std::string> names;
        std::ifstream order(splash + "SplashOrder.xml");
        for (std::string line; std::getline(order, line);) {
            const size_t a = line.find("<SplashItem>"), b = line.find("</SplashItem>");
            if (a == std::string::npos || b == std::string::npos) continue;
            const std::string name = line.substr(a + 12, b - a - 12);
            if (std::filesystem::exists(splash + "static_startup_splash4k_" + name + ".png")) names.push_back(name);
        }
        if (!names.empty()) {
            size_t turn = 0;
            const char* sc = std::getenv("MACKY_X64_SHADER_CACHE");
            const std::string turn_file = sc && *sc ? std::string(sc) + "/loading_splash" : std::string();
            if (!turn_file.empty()) {
                std::ifstream(turn_file) >> turn;
                std::ofstream(turn_file) << turn + 1;
            }
            const std::string& name = names[turn % names.size()];
            hero_image = splash + "static_startup_splash4k_" + name + ".png";
            cfg.command_line = "\"" + cfg.module_path + "\" SplashScreenImagePath=" + name;
        }
    }
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    // Diagnostics: MACKY_X64_AOM_D3D12=1 registers the headless DXGI/D3D12 bridge, to look past dxgi.dll!CreateDXGIFactory
    // (the first graphics import AoM reaches, ~9.87G steps). Off by default: the asserted budgets below never reach it.
    std::shared_ptr<macky::X64D3d12Bridge> d3d12_bridge;
    // Loading screen of the windowed run (macky/loading_overlay.hpp): our window opens before the guest starts, with the
    // stone wall over it, and becomes the game's window when it creates one. The game's sizes wait until the wall opens,
    // so the window does not shrink to its first 853x480. MACKY_X64_AOM_LOADING=0 turns it off.
    struct Loading {
        std::unique_ptr<macky::progress::Plan> plan;
        std::unique_ptr<macky::boot_screen::LoadingOverlay> overlay;
        SDL_Window* window = nullptr; // until the game's first window takes it
        uint64_t hwnd = 0;            // the game's window under the wall
        int want_w = 0, want_h = 0;   // points: the size the game asked for meanwhile
        std::atomic<bool> first_present{false};
        std::atomic<bool> graphics_failed{false};
        bool revealed = false, first_time = false;
        double t0 = 0;
        bool Covers(uint64_t h) const { return overlay && !revealed && h == hwnd; }
    } loading;
    std::unique_ptr<macky::X64CodeCapture> capture; // MACKY_X64_CAPTURE
    struct SdlWindowHost {
        // scale: the panel's pixels per point. The guest sizes its windows in screen pixels (what the DXGI outputs and
        // GetSystemMetrics report); the SDL window takes points (macky/x64_game_host.hpp).
        struct Entry { SDL_Window* win = nullptr; SDL_MetalView view = nullptr; void* layer = nullptr; float scale = 1.0f;
                       int pt_w = 0, pt_h = 0; };   // the size already known to the guest, in points
        bool active = false;
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        std::map<uint64_t, Entry> windows;

        void RunOnMain(std::function<void()> fn) {
            bool done = false;
            std::condition_variable done_cv;
            {
                std::lock_guard<std::mutex> lk(mu);
                queue.push_back([&]() {
                    fn();
                    std::lock_guard<std::mutex> lk2(mu);
                    done = true;
                    done_cv.notify_one();
                });
            }
            cv.notify_one();
            std::unique_lock<std::mutex> lk(mu);
            done_cv.wait(lk, [&]() { return done; });
        }
        void Drain() {
            std::deque<std::function<void()>> todo;
            {
                std::lock_guard<std::mutex> lk(mu);
                todo.swap(queue);
            }
            for (auto& f : todo) f();
        }
        void Cleanup() {
            for (auto& [h, e] : windows) {
                if (e.view) SDL_Metal_DestroyView(e.view);
                if (e.win) SDL_DestroyWindow(e.win);
            }
            windows.clear();
            if (active) { SDL_Quit(); active = false; }
        }
    } sdl_host;
    const bool use_window = std::getenv("MACKY_X64_AOM_WINDOW") != nullptr;
    if (std::getenv("MACKY_X64_AOM_D3D12")) {
        // Model a realistic 3.0 GHz CPU (3000 steps/us, matching RDTSC) instead of the 100 MHz test default,
        // so AoM's anti-tamper periodic watchdogs (ACR:4, TMC:10001) don't time out during multi-billion-step
        // .bar archive indexing across 38 guest threads.
        uint64_t spu = 3000;
        if (const char* s = std::getenv("MACKY_X64_STEPS_PER_US"); s && *s) {
            uint64_t parsed = std::strtoull(s, nullptr, 10);
            if (parsed > 0) spu = parsed;
        }
        ex.SetStepsPerMicrosecond(spu);
        if (!std::getenv("MACKY_X64_IMPORT_LOG")) ex.SetImportLogging(false);
        macky::X64D3d12BridgeConfig d3d12_cfg;
        if (const char* sc = std::getenv("MACKY_X64_SHADER_CACHE"); sc && *sc) d3d12_cfg.shader_cache_dir = sc;
        if (use_window) {
            if (SDL_Init(SDL_INIT_VIDEO) == 0) {
                sdl_host.active = true;
                auto win = macky::X64WindowingOf(ex);
                if (win) {
                    macky::win32wnd::HostWindowHooks hooks;
                    hooks.create = [&sdl_host, &loading](const macky::win32wnd::HostWindowDesc& d) -> void* {
                        void* layer = nullptr;
                        sdl_host.RunOnMain([&]() {
                            const int w = d.client_width > 0 ? d.client_width : (d.width > 0 ? d.width : 1280);
                            const int h = d.client_height > 0 ? d.client_height : (d.height > 0 ? d.height : 720);
                            const char* title = d.title_utf8.empty() ? "Age of Mythology: Retold" : d.title_utf8.c_str();
                            SDL_Window* const ours = std::exchange(loading.window, nullptr);
                            SDL_Window* sw = ours ? ours : SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                                                              SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
                            if (sw) {
                                SDL_MetalView mv = SDL_Metal_CreateView(sw);
                                layer = macky::FindWindowMetalLayer(sw);
                                // Retina: the drawable/points ratio of the new window is the panel's scale; the
                                // guest's w x h pixels become w / s x h / s points, as on a DPI-aware Windows.
                                int pw = 0, ph = 0, dw = 0, dh = 0;
                                SDL_GetWindowSize(sw, &pw, &ph);
                                SDL_Metal_GetDrawableSize(sw, &dw, &dh);
                                const float scale = (pw > 0 && dw > 0) ? static_cast<float>(dw) / static_cast<float>(pw) : 1.0f;
                                if (ours) {
                                    loading.hwnd = d.hwnd;
                                    loading.want_w = macky::game::PixelsToPoints(w, scale);
                                    loading.want_h = macky::game::PixelsToPoints(h, scale);
                                } else {
                                    SDL_SetWindowSize(sw, macky::game::PixelsToPoints(w, scale), macky::game::PixelsToPoints(h, scale));
                                    SDL_SetWindowPosition(sw, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
                                }
                                SDL_GetWindowSize(sw, &pw, &ph);
                                sdl_host.windows[d.hwnd] = {sw, mv, layer, scale, pw, ph};
                                std::fprintf(stderr, "[x64 window] created SDL2 Metal window %dx%d px = %dx%d pt (x%.2f) '%s' (hwnd=0x%llx, layer=%p)\n",
                                             w, h, macky::game::PixelsToPoints(w, scale), macky::game::PixelsToPoints(h, scale), scale,
                                             title, (unsigned long long)d.hwnd, layer);
                                std::fflush(stderr);
                            }
                        });
                        return layer;
                    };
                    hooks.move = [&sdl_host, &loading](uint64_t hwnd, int32_t, int32_t, int32_t w, int32_t h, int32_t cw, int32_t ch) {
                        sdl_host.RunOnMain([&]() {
                            auto it = sdl_host.windows.find(hwnd);
                            if (it != sdl_host.windows.end() && it->second.win) {
                                const int pxw = cw > 0 ? cw : w, pxh = ch > 0 ? ch : h;
                                const int ptw = macky::game::PixelsToPoints(pxw, it->second.scale);
                                const int pth = macky::game::PixelsToPoints(pxh, it->second.scale);
                                if (loading.Covers(hwnd)) {
                                    loading.want_w = ptw;
                                    loading.want_h = pth;
                                    return;
                                }
                                // In native full screen the window stays: as a borderless window over the whole screen, the
                                // game's image is fitted to it and the mouse follows (WindowToClient).
                                macky::ResizeWindowForGame(it->second.win, ptw, pth);
                                int aw = 0, ah = 0;
                                SDL_GetWindowSize(it->second.win, &aw, &ah);
                                it->second.pt_w = aw;
                                it->second.pt_h = ah;
                                std::fprintf(stderr, "[x64 window] hwnd=0x%llx client %dx%d px -> %dx%d pt (got %dx%d pt)\n",
                                             (unsigned long long)hwnd, pxw, pxh, ptw, pth, aw, ah);
                            }
                        });
                    };
                    hooks.show = [&sdl_host, &loading](uint64_t hwnd, bool visible) {
                        sdl_host.RunOnMain([&]() {
                            auto it = sdl_host.windows.find(hwnd);
                            if (it != sdl_host.windows.end() && it->second.win) {
                                if (visible) SDL_ShowWindow(it->second.win);
                                else if (!loading.Covers(hwnd)) SDL_HideWindow(it->second.win);
                            }
                        });
                    };
                    hooks.set_title = [&sdl_host](uint64_t hwnd, const std::string& title) {
                        sdl_host.RunOnMain([&]() {
                            auto it = sdl_host.windows.find(hwnd);
                            if (it != sdl_host.windows.end() && it->second.win)
                                SDL_SetWindowTitle(it->second.win, title.c_str());
                        });
                    };
                    hooks.destroy = [&sdl_host, &loading](uint64_t hwnd) {
                        sdl_host.RunOnMain([&]() {
                            auto it = sdl_host.windows.find(hwnd);
                            if (it != sdl_host.windows.end()) {
                                if (hwnd == loading.hwnd) loading.overlay.reset();
                                if (it->second.view) SDL_Metal_DestroyView(it->second.view);
                                if (it->second.win) SDL_DestroyWindow(it->second.win);
                                sdl_host.windows.erase(it);
                            }
                        });
                    };
                    win->SetHost(std::move(hooks));
                    d3d12_cfg.layer_for_hwnd = [win](uint64_t hwnd) { return win->LayerForHwnd(hwnd); };
                }
            } else {
                std::fprintf(stderr, "[x64 window] SDL_Init failed: %s (falling back to headless)\n", SDL_GetError());
            }
        }
        d3d12_cfg.on_first_present = [&loading, &capture] {
            loading.first_present.store(true);
            if (capture) capture->Milestone();
        };
        d3d12_cfg.on_prepare = [&loading](uint32_t done, uint32_t total) {
            if (!loading.plan) return;
            loading.plan->Begin("graphics");
            loading.plan->Count(done, total);
        };
        d3d12_cfg.on_prepared = [&loading](uint32_t failed) {
            if (!loading.plan) return;
            if (failed) loading.plan->Fail(); // the game goes on without them; the screen says so
            loading.graphics_failed.store(failed > 0);
            loading.plan->Begin("first_picture");
        };
        d3d12_bridge = macky::RegisterX64D3d12Bridge(ex, d3d12_cfg);
    } else {
        // Fixed values for __security_init_cookie (deterministic cookie for the asserts below).
        // Never override under MACKY_X64_AOM_D3D12=1: freezing QPC/FileTime while NtQPC/KUSER advance trips anti-tamper TMC.
        ex.RegisterImport("GetSystemTimeAsFileTime", [](X64CpuState&, X64HybridExecutor& e) {
            return e.WriteU64(e.Arg(0), 0x01DB4A2B3C4D5E6Full);
        });
        ex.RegisterImport("QueryPerformanceCounter", [](X64CpuState& cpu, X64HybridExecutor& e) {
            cpu.gpr[X64CpuState::RAX] = 1;
            return e.WriteU64(e.Arg(0), 0x000000123456789Aull);
        });
        // Deterministic single-adapter network source so headless step counts do not depend on the host's
        // active network interfaces or VPNs. Live runs (MACKY_X64_AOM_D3D12=1) keep the Mac's real adapters.
        macky::X64NetworkSource net;
        macky::X64NetAdapter wifi;
        wifi.bsd_name = "en0";
        wifi.friendly = "Wi-Fi";
        wifi.index = 6;
        wifi.if_type = 71; // IF_TYPE_IEEE80211
        wifi.mac = {0x3C, 0x22, 0xFB, 0x12, 0x34, 0x56};
        wifi.up = true;
        wifi.dhcp = true;
        wifi.v4.push_back({{192, 168, 7, 23}, {255, 255, 255, 0}});
        wifi.gateway4 = std::array<uint8_t, 4>{192, 168, 7, 1};
        net.adapters = {wifi};
        net.arp = {{{192, 168, 7, 1}, {0x00, 0x11, 0x22, 0x33, 0x44, 0x55}}};
        macky::X64IpHelperOptions net_opts;
        net_opts.source = std::move(net);
        net_opts.salt = std::array<uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        macky::RegisterX64IpHelperShims(ex, std::move(net_opts));
    }

    // Playing runs the maths of the game's own ucrtbase.dll (x64_guest_math.hpp); headless runs keep their exact step counts.
    if (const char* m = std::getenv("MACKY_X64_GUEST_MATH"); m && *m ? std::strcmp(m, "0") != 0 : std::getenv("MACKY_X64_AOM_WINDOW") != nullptr) {
        std::string why;
        if (!macky::LoadX64GuestMath(ex, (std::filesystem::path(path).parent_path() / "ucrtbase.dll").string(), why))
            std::fprintf(stderr, "[x64_hybrid] the host's maths stays, online matches can lose synchrony: %s\n", why.c_str());
    }

    std::printf("[x64_hybrid]   static TLS block 0x%llx, %zu TLS callbacks\n",
                static_cast<unsigned long long>(ex.TlsBlock()), ex.TlsCallbacks().size());
    if (!ex.TlsCallbacks().empty()) {
        X64RunResult t = ex.RunTlsCallbacks(1, 1000000);
        std::printf("[x64_hybrid]   TLS callbacks: stop=%s steps=%llu %s\n", macky::X64StopReasonName(t.reason),
                    static_cast<unsigned long long>(t.steps), t.error.c_str());
        assert(t.reason == X64StopReason::Returned);
    }
    if (std::getenv("MACKY_X64_RIP_HISTORY")) ex.EnableRipHistory(40);
    macky::SetX64ExceptionTrace(ex, true, 256, std::getenv("MACKY_X64_EXCEPTIONS") != nullptr);
    const char* budget_env = std::getenv("MACKY_X64_AOM_STEPS"); // diagnostics: look past the asserted budget
    // A diagnostic run is usually piped to a log: line-buffer stdout so a crash after the stop does not
    // swallow the end of the summary.
    if (budget_env) std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const uint64_t step_budget = budget_env ? std::strtoull(budget_env, nullptr, 10) : 1500000000;
    // MACKY_X64_CAPTURE=<file>: the run ends by itself once the game has drawn and nothing more is decrypted
    // (x64_code_capture.hpp). The step count plays no part. Outside every repo.
    if (const char* to = std::getenv("MACKY_X64_CAPTURE"); to && *to) {
        macky::X64CodeCapture::Options o;
        o.path = to;
        o.on_look = [t0 = std::chrono::steady_clock::now()](uint64_t bytes, bool drawn) {
            std::fprintf(stderr, "[capture] %.0f s: %llu bytes%s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                         static_cast<unsigned long long>(bytes), drawn ? ", drawn" : "");
        };
        capture = std::make_unique<macky::X64CodeCapture>(ex, pe, std::move(o));
    }
    X64RunResult r;
    if (sdl_host.active) {
        // Host input: SDL events -> WM_* through GuestInput, the path every macky game host takes
        // (macky/game_input.hpp). Window points map to guest client pixels by the real sizes of both.
        auto windowing = macky::X64WindowingOf(ex);
        macky::game::X64Guest guest(ex);
        macky::game::GuestInput host_input;
        auto hwnd_of = [&sdl_host](uint32_t window_id) -> std::pair<uint64_t, SDL_Window*> {
            for (auto& [h, e] : sdl_host.windows)
                if (e.win && SDL_GetWindowID(e.win) == window_id) return {h, e.win};
            if (!sdl_host.windows.empty()) return {sdl_host.windows.begin()->first, sdl_host.windows.begin()->second.win};
            return {0, nullptr};
        };
        auto client_size = [&windowing](uint64_t hwnd, int* cw, int* ch) {
            int32_t rc[4] = {};
            if (!windowing || !hwnd || !windowing->ClientScreenRect(hwnd, rc)) return false;
            *cw = rc[2] - rc[0];
            *ch = rc[3] - rc[1];
            return *cw > 0 && *ch > 0;
        };
        // Script (MACKY_GUION, docs/guion.md): clicks at guest client pixels are pushed into SDL's queue at the
        // matching window point and come back through the loop below like the physical mouse.
        // Static: the console's timer reads it until the process ends.
        static std::atomic<bool> guest_started{false};
        {
            // Language of the app's own menus: the system's. The game keeps its own language option.
            const std::string bundled = macky::locale::BundleLocaleDir();
            const std::string dir = bundled.empty() ? (std::filesystem::path(__FILE__).parent_path().parent_path() / "locale").string()
                                                    : bundled + "/macky";
            const std::vector<std::string> have = {"en", "es", "de", "fr", "it", "ja", "ko", "pl", "pt-BR", "ru", "zh-Hans", "zh-Hant"};
            std::string language;
            for (const std::string& tag : macky::locale::SystemPreferredLanguages())
                if (language.empty()) language = macky::locale::MatchSupported(tag, have);
            macky::locale::LoadTables({dir}, language.empty() ? "en" : language, "en");
        }
        macky::game::ServicesOptions services;
        services.game_id = "aomretold-mac";
        services.app_name = "Age of Mythology: Retold";
        services.exe_path = path;
        if (const char* sc = std::getenv("MACKY_X64_SHADER_CACHE")) services.shader_cache_dir = sc;
        // The launcher says where the player's answer is, the Worker and the list the app carries. The launcher asks, not the game.
        if (const char* state = std::getenv("MACKY_X64_AOM_STATE"); state && *state) {
            const auto env = [](const char* name) { const char* v = std::getenv(name); return std::string(v ? v : ""); };
            services.state_dir = state;
            services.ask_consent = false;
            services.cache_url = env("MACKY_X64_CACHE_URL");
            services.seed_public_key_hex = env("MACKY_X64_SEED_KEY");
            services.known_pso_list = env("MACKY_X64_PSO_LIST");
        }
        macky::game::InstallX64Services(services, ex, &guest_started);
        macky::boot_screen::ApplyBundleDockIcon();
        auto to_host = [&](int cx, int cy, uint32_t* id, float* wx, float* wy) {
            if (sdl_host.windows.empty()) return false;
            const auto& e = sdl_host.windows.begin()->second;
            int ww = 0, wh = 0, cw = 0, ch = 0;
            if (!e.win) return false;
            SDL_GetWindowSize(e.win, &ww, &wh);
            if (!client_size(sdl_host.windows.begin()->first, &cw, &ch)) return false;
            *id = SDL_GetWindowID(e.win);
            return macky::game::ClientToWindow(cx, cy, ww, wh, cw, ch, wx, wy);
        };
        macky::guion::Hooks guion_hooks = macky::game::X64GuionHooks(
            [&]() -> X64HybridExecutor* { return guest_started.load() ? &ex : nullptr; }, to_host, [&ex]() { ex.RequestStop(); });
        // Operator step for long runs: `orden <file>` waits until <file> exists, then runs the one line in it
        // ("clic X Y", "clic_derecho X Y", "doble_clic X Y", "arrastre X1 Y1 X2 Y2 [SECONDS]", "tecla NAME", "cerrar" or "nada") through the same hooks and deletes the file, so
        // whoever watches the frame dumps decides each input after seeing the screen, without restarting the game.
        guion_hooks.commands["orden"] = [click = guion_hooks.click, key = guion_hooks.key, to_host, drag_t0 = 0u](
                                            const std::vector<std::string>& args, double) mutable -> macky::guion::CommandResult {
            if (args.size() != 1) return macky::guion::CommandResult::Fail("usage: orden <file>");
            std::ifstream in(args[0]);
            if (!in) return macky::guion::CommandResult::Pending();
            std::string op;
            int x = 0, y = 0;
            in >> op;
            bool ok = false;
            std::string detail = op;
            if (op == "clic" || op == "clic_derecho" || op == "doble_clic") {
                in >> x >> y;
                ok = click && click(x, y, op == "clic_derecho" ? 1 : 0);
                if (ok && op == "doble_clic") ok = click(x, y, 0);
                detail += " " + std::to_string(x) + " " + std::to_string(y);
            } else if (op == "arrastre") { // left button held from one point to the other, one step per tick
                int x2 = 0, y2 = 0;
                double secs = 1.0;
                in >> x >> y >> x2 >> y2;
                if (double v = 0; in >> v) secs = std::max(v, 0.05);
                const Uint32 now = SDL_GetTicks();
                const bool first = drag_t0 == 0;
                if (first) drag_t0 = std::max<Uint32>(now, 1);
                const double f = std::min(1.0, (now - drag_t0) / (secs * 1000.0));
                uint32_t id = 0;
                float wx = 0, wy = 0;
                if (to_host(x + static_cast<int>((x2 - x) * f), y + static_cast<int>((y2 - y) * f), &id, &wx, &wy)) {
                    SDL_Event m{};
                    m.type = SDL_MOUSEMOTION;
                    m.motion.windowID = id;
                    m.motion.state = first ? 0 : SDL_BUTTON_LMASK;
                    m.motion.x = static_cast<int>(wx);
                    m.motion.y = static_cast<int>(wy);
                    SDL_PushEvent(&m);
                    if (first || f >= 1.0) {
                        SDL_Event b{};
                        b.type = first ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
                        b.button.windowID = id;
                        b.button.button = SDL_BUTTON_LEFT;
                        b.button.state = first ? SDL_PRESSED : SDL_RELEASED;
                        b.button.clicks = 1;
                        b.button.x = m.motion.x;
                        b.button.y = m.motion.y;
                        SDL_PushEvent(&b);
                    }
                    ok = !first && f >= 1.0;
                }
                if (ok) drag_t0 = 0;
                detail += " " + std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(x2) + " " + std::to_string(y2);
            } else if (op == "tecla") {
                std::string name;
                in >> name;
                ok = key && key(name);
                detail += " " + name;
            } else if (op == "cerrar") { // what the red button and Cmd+Q queue
                SDL_Event quit{};
                quit.type = SDL_QUIT;
                ok = SDL_PushEvent(&quit) == 1;
            } else if (op == "nada") {
                ok = true;
            }
            if (!ok) return macky::guion::CommandResult::Pending(); // no window yet, or an unknown line: retried
            in.close();
            std::remove(args[0].c_str());
            return macky::guion::CommandResult::Ok(detail);
        };
        auto guion = macky::guion::FromEnv(std::move(guion_hooks));
        // Closing the window asks the game (WM_CLOSE), which saves and quits as on Windows; SIGTERM / SIGINT stop the run.
        macky::CloseFlow::Options close_options;
        close_options.game_title = "Age of Mythology: Retold";
        close_options.log_tag = "[x64 close]";
        close_options.flush = [] {}; // the profile is written as the game writes it
        macky::CloseFlow close_flow(std::move(close_options));
        const char* no_loading = std::getenv("MACKY_X64_AOM_LOADING");
        if (!(no_loading && *no_loading == '0')) {
            const std::string cache = services.shader_cache_dir;
            // A launch that builds every pipeline has nothing in common with one that finds them: each kind keeps its times.
            loading.first_time = cache.empty() || !std::filesystem::exists(cache + "/pso_archive_d3d12");
            loading.plan = std::make_unique<macky::progress::Plan>(
                std::vector<macky::progress::StageDef>{{"start", 5.7}, {"graphics", loading.first_time ? 4.0 : 0.35}, {"first_picture", 12.7}},
                cache.empty() ? std::string() : cache + (loading.first_time ? "/loading_first.tsv" : "/loading.tsv"));
            // The size the game asks for in the end: the panel's pixels.
            SDL_Rect area{0, 0, 1280, 800};
            SDL_GetDisplayBounds(0, &area);
            float dpi_scale = 2.0f;
            for (const auto& o : macky::dxgi::EnumerateOutputs()) {
                const CGRect b = CGDisplayBounds(o.display_id);
                if (o.synthetic || static_cast<int>(b.origin.x) != area.x || static_cast<int>(b.origin.y) != area.y) continue;
                if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(o.display_id)) {
                    dpi_scale = static_cast<float>(CGDisplayModeGetPixelWidth(mode)) / static_cast<float>(std::max<size_t>(1, CGDisplayModeGetWidth(mode)));
                    CGDisplayModeRelease(mode);
                }
                area.w = macky::game::PixelsToPoints(static_cast<int>(o.width), dpi_scale);
                area.h = macky::game::PixelsToPoints(static_cast<int>(o.height), dpi_scale);
            }
            loading.window = SDL_CreateWindow("Age of Mythology: Retold", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, area.w, area.h,
                                              SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN);
            if (loading.window) macky::HideUntilTakeOver(loading.window);
            std::string error = "no window";
            if (loading.window)
                loading.overlay = macky::boot_screen::LoadingOverlay::Create(
                    loading.window, hero_image, loading.plan.get(),
                    [&loading](const macky::progress::Snapshot& snap, macky::boot_screen::State& state) {
                        const auto* v = snap.active >= 0 ? &snap.stages[static_cast<size_t>(snap.active)] : nullptr;
                        state.detail = loading.first_time ? macky::L("macky.loading.first_time") : std::string();
                        state.status = macky::L(!v || v->id == "start" ? "macky.loading.starting" : v->id == "graphics" ? "macky.loading.graphics" : "macky.loading.first_picture");
                        if (v && v->id == "graphics" && v->counted) state.detail = macky::L("macky.loading.graphics_n", {v->done, v->total});
                        state.detail_is_notice = loading.graphics_failed.load();
                        if (state.detail_is_notice) state.detail = macky::L("macky.loading.graphics_failed");
                    },
                    &error);
            if (!loading.overlay) {
                std::fprintf(stderr, "[loading] %s\n", error.c_str());
                if (loading.window) SDL_DestroyWindow(std::exchange(loading.window, nullptr));
            }
            loading.t0 = SDL_GetTicks() / 1000.0;
            loading.plan->Begin("start");
        }
        const char* state_env = std::getenv("MACKY_X64_AOM_STATE"); // the launcher's: where full screen or window is remembered
        const std::string state_dir = state_env ? state_env : "";
        int loading_ticks = 0, shown_ticks = 0;
        bool fullscreen_asked = false; // once per start: afterwards the player decides
        auto start_fullscreen = [&](SDL_Window* window) {
            fullscreen_asked = true;
            if (macky::StartInNativeFullscreenIfWanted(window, state_dir, -1)) std::fprintf(stderr, "[x64 window] starting in full screen\n");
        };
        auto tick_loading = [&] {
            if (!loading.overlay) return;
            const auto snap = loading.plan->Take();
            const std::string stage = snap.active >= 0 ? snap.stages[static_cast<size_t>(snap.active)].id : "";
            if (stage == "start" && stats.initterm_total) loading.plan->Count(stats.initterm_done, stats.initterm_total);
            if (stage == "first_picture") loading.plan->CountLikeLastRun(macky::Win32Vfs::FilesOpened());
            if (loading.first_present.load() && !loading.revealed) {
                loading.plan->Finish();
                loading.revealed = true;
                if (auto it = sdl_host.windows.find(loading.hwnd); it != sdl_host.windows.end() && it->second.win && loading.want_w > 0) {
                    int w = 0, h = 0;
                    SDL_GetWindowSize(it->second.win, &w, &h);
                    if ((w != loading.want_w || h != loading.want_h) && macky::ResizeWindowForGame(it->second.win, loading.want_w, loading.want_h)) {
                        SDL_GetWindowSize(it->second.win, &it->second.pt_w, &it->second.pt_h);
                        std::fprintf(stderr, "[loading] window %dx%d pt -> %dx%d pt\n", w, h, it->second.pt_w, it->second.pt_h);
                    }
                }
                loading.overlay->Reveal();
                std::fprintf(stderr, "[loading] first picture %.1f s after the window:", SDL_GetTicks() / 1000.0 - loading.t0);
                for (const auto& v : loading.plan->Take().stages) std::fprintf(stderr, " %s %.2f s (%llu/%llu)", v.id.c_str(), v.elapsed_s, (unsigned long long)v.done, (unsigned long long)v.total);
                std::fprintf(stderr, "; %llu files\n", (unsigned long long)macky::Win32Vfs::FilesOpened());
            }
            loading.overlay->Tick();
            if (loading.overlay->Gone()) loading.overlay.reset();
        };
        guest_started.store(true);
        std::atomic<bool> guest_done{false};
        std::thread guest_thread([&]() {
            // The guest's main thread runs here while the process main thread serves SDL: give it the main
            // thread's QoS, so a busy Mac does not push it to the efficiency cores (headless runs it on main).
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            r = ex.RunFromEntry(step_budget);
            guest_done.store(true, std::memory_order_release);
            sdl_host.cv.notify_one();
        });
        while (!guest_done.load(std::memory_order_acquire)) {
            sdl_host.Drain();
            close_flow.Tick(&guest, guest_done.load(std::memory_order_acquire));
            SDL_Event ev;
            while (!close_flow.DialogOpen() && SDL_PollEvent(&ev)) {
                if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && windowing) {
                    // Resized by the player (border, zoom, full screen): the game gets the new client size and redraws at it.
                    // A size the game itself asked for is not reported back, even when macOS clamped it.
                    const auto [hwnd, sw] = hwnd_of(ev.window.windowID);
                    if (auto it = sdl_host.windows.find(hwnd); it != sdl_host.windows.end() && sw) {
                        int pw = 0, ph = 0, dw = 0, dh = 0;
                        SDL_GetWindowSize(sw, &pw, &ph);
                        SDL_Metal_GetDrawableSize(sw, &dw, &dh);
                        if ((pw != it->second.pt_w || ph != it->second.pt_h) && dw > 0 && dh > 0) {
                            it->second.pt_w = pw;
                            it->second.pt_h = ph;
                            it->second.scale = static_cast<float>(dw) / static_cast<float>(pw);
                            // The panel's own pixels, as DXGI reports it: a scaled desktop has a larger drawable than the panel.
                            int cw = dw, ch = dh;
                            SDL_Rect screen{};
                            if (SDL_GetDisplayBounds(SDL_GetWindowDisplayIndex(sw), &screen) == 0)
                                for (const auto& o : macky::dxgi::EnumerateOutputs()) {
                                    const CGRect b = CGDisplayBounds(o.display_id);
                                    if (!o.synthetic && static_cast<int>(b.origin.x) == screen.x && static_cast<int>(b.origin.y) == screen.y)
                                        macky::game::ClientPixels(pw, ph, dw, dh, screen.w, static_cast<int>(o.width), &cw, &ch);
                                }
                            std::fprintf(stderr, "[x64 window] resized by the player: %dx%d pt, client %dx%d px (drawable %dx%d)\n", pw, ph, cw, ch, dw, dh);
                            windowing->ResizeClient(hwnd, cw, ch);
                        }
                    }
                }
                if (ev.type == SDL_QUIT) { close_flow.OnQuitEvent(&guest); continue; }
                uint32_t wid = 0;
                if (ev.type == SDL_MOUSEMOTION) wid = ev.motion.windowID;
                else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) wid = ev.button.windowID;
                else if (ev.type == SDL_MOUSEWHEEL) wid = ev.wheel.windowID;
                const auto [hwnd, sw] = hwnd_of(wid);
                const macky::game::PointMapper map = [&, hwnd = hwnd, sw = sw](float x, float y) {
                    int ww = 0, wh = 0, cw = 0, ch = 0;
                    if (sw) SDL_GetWindowSize(sw, &ww, &wh);
                    if (!client_size(hwnd, &cw, &ch)) return macky::game::GamePoint{false, 0, 0};
                    return macky::game::WindowToClient(x, y, ww, wh, cw, ch);
                };
                if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                    const macky::game::GamePoint p = map(static_cast<float>(ev.button.x), static_cast<float>(ev.button.y));
                    std::fprintf(stderr, "[x64 input] button %d %s at %d,%d pt -> client %u,%u%s\n", ev.button.button,
                                 ev.type == SDL_MOUSEBUTTONDOWN ? "down" : "up", ev.button.x, ev.button.y, p.x, p.y,
                                 p.inside ? "" : " (outside)");
                }
                host_input.OnEvent(ev, guest, map);
            }
            tick_loading();
            // The launcher's wall becomes this one: its window is taken once the wall is drawn.
            if (loading.overlay && loading.window && ++loading_ticks == 3) {
                macky::TakeOverLauncherWindow(loading.window);
                start_fullscreen(loading.window);
            }
            // Without the wall it is the game's own window, once it has been on screen for as long.
            if (!fullscreen_asked && !loading.window)
                for (auto& [h, e] : sdl_host.windows)
                    if (e.win && (SDL_GetWindowFlags(e.win) & SDL_WINDOW_SHOWN)) {
                        if (++shown_ticks == 3) start_fullscreen(e.win);
                        break;
                    }
            if (guion) guion->Tick();
            // Up to 8 ms between event polls, but a window call the guest thread queued (RunOnMain blocks it until
            // done) is served at once instead of after the rest of the sleep.
            std::unique_lock<std::mutex> lk(sdl_host.mu);
            sdl_host.cv.wait_for(lk, std::chrono::milliseconds(8),
                                 [&]() { return !sdl_host.queue.empty() || guest_done.load(std::memory_order_acquire); });
        }
        close_flow.CloseDialog();
        sdl_host.Drain();
        guest_thread.join();
        // The player closed it or the game ended by itself: what it learned may be sent (with a yes). A game that stops with an
        // error while it is played sends nothing.
        if (close_flow.UserQuit() || r.reason == X64StopReason::HostStop || (r.reason == X64StopReason::ExitRequested && r.exit_code == 0))
            macky::shared_cache::MarkCleanExit();
        loading.overlay.reset();
        if (loading.window) SDL_DestroyWindow(loading.window);
        guest_started.store(false);
        for (auto& [h, e] : sdl_host.windows)
            if (e.win && (SDL_GetWindowFlags(e.win) & SDL_WINDOW_SHOWN)) {
                macky::RememberFullscreen(e.win, state_dir); // next start: same state
                macky::ReturnToLauncherWindow(e.win);
                break;
            }
        sdl_host.Cleanup();
    } else {
        r = ex.RunFromEntry(step_budget);
    }
    if (capture) {
        std::string why;
        const bool ok = capture->Finish(&why);
        std::printf("[capture] %s: %s\n", std::getenv("MACKY_X64_CAPTURE"), ok ? "written" : why.c_str());
    }
    std::printf("[x64_hybrid] AoMRT_s.exe: stop=%s steps=%llu rip=0x%llx (%s) %s\n", macky::X64StopReasonName(r.reason),
                static_cast<unsigned long long>(r.steps), static_cast<unsigned long long>(r.rip),
                ex.Memory().SegmentName(r.rip).c_str(), r.error.c_str());
    std::printf("[x64_hybrid]   _initterm_e: %llu/%llu initializers, _initterm: %llu/%llu, last initializer 0x%llx, "
                "heap blocks %llu, imports dispatched %zu\n",
                static_cast<unsigned long long>(stats.initterm_e_done), static_cast<unsigned long long>(stats.initterm_e_total),
                static_cast<unsigned long long>(stats.initterm_done), static_cast<unsigned long long>(stats.initterm_total),
                static_cast<unsigned long long>(stats.current_initializer),
                static_cast<unsigned long long>(ex.HeapLiveBlocks()), static_cast<size_t>(ex.ImportsDispatched()));
    for (const macky::X64Thread* t : ex.Threads()) {
        static const char* kStates[] = {"created", "runnable", "blocked", "finished", "halted"};
        std::printf("[x64_hybrid]   thread 0x%x: start 0x%llx param 0x%llx, %s, %llu steps, rip 0x%llx%s%s\n", t->id,
                    static_cast<unsigned long long>(t->start), static_cast<unsigned long long>(t->param),
                    kStates[static_cast<int>(t->state)], static_cast<unsigned long long>(t->steps),
                    static_cast<unsigned long long>(t->cpu.rip), t->state == macky::X64Thread::State::Blocked ? ", waiting on " : "",
                    t->state == macky::X64Thread::State::Blocked ? t->wait_what.c_str() : "");
        if (t->index == 0) continue;
        std::vector<std::pair<std::string, int>> calls; // imports this thread made, in first-call order
        for (const auto& c : ex.ImportLog()) {
            if (c.thread_id != t->id) continue;
            auto it = std::find_if(calls.begin(), calls.end(), [&](const auto& p) { return p.first == c.function; });
            if (it == calls.end()) calls.emplace_back(c.function, 1); else ++it->second;
        }
        std::printf("[x64_hybrid]     imports:");
        for (const auto& [fn, n] : calls) std::printf(" %s x%d", fn.c_str(), n);
        std::printf("\n");
    }
    {
        const auto& log = ex.ImportLog();
        std::printf("[x64_hybrid]   last imports:");
        for (size_t i = log.size() > 12 ? log.size() - 12 : 0; i < log.size(); ++i)
            std::printf(" %s@0x%llx", log[i].function.c_str(), static_cast<unsigned long long>(log[i].caller_rip));
        std::printf("\n");
        if (std::getenv("MACKY_X64_RIP_HISTORY")) {
            std::printf("[x64_hybrid]   rip history:");
            for (uint64_t a : ex.RipHistory()) std::printf(" 0x%llx", static_cast<unsigned long long>(a));
            std::printf("\n");
        }
    }
    if (const char* dir = std::getenv("MACKY_X64_DUMP_DIR")) {
        // Host-side diagnostics: the whole image as the guest sees it at the stop, plus the stack.
        const auto dump = [&](uint64_t va, uint64_t size, const char* name) {
            std::vector<uint8_t> buf(size);
            for (uint64_t off = 0; off < size; off += 0x1000) ex.ReadMem(va + off, buf.data() + off, std::min<uint64_t>(0x1000, size - off));
            FILE* f = std::fopen((std::string(dir) + "/" + name).c_str(), "wb");
            if (f) { std::fwrite(buf.data(), 1, buf.size(), f); std::fclose(f); }
        };
        dump(ex.ImageBase(), 0x5400000, "image.bin");
        dump(X64HybridExecutor::kStackLimit, 0x100000, "stack.bin");
        for (int i = 0; i < 16; ++i) std::printf("[x64_hybrid]   r%d=0x%llx\n", i, (unsigned long long)r.final_cpu.gpr[i]);
        // Committed regions just past the image (the anti-tamper's RWX probe lands there), probed every 64 KiB.
        for (uint64_t va = ex.ImageBase() + pe.SizeOfImage(), end = va + 0x2000000, last = 0; va < end; va += 0x10000) {
            X64HybridExecutor::MemoryInfo mi;
            if (ex.VirtualQuery(va, mi) && mi.state == X64HybridExecutor::kMemCommit && mi.base != last) {
                std::printf("[x64_hybrid]   region 0x%llx size 0x%llx protect 0x%x\n", (unsigned long long)mi.base,
                            (unsigned long long)mi.region_size, mi.protect);
                last = mi.base;
            }
        }
        const auto& log = ex.ImportLog();
        for (size_t i = log.size() > 40 ? log.size() - 40 : 0; i < log.size(); ++i)
            std::printf("[x64_hybrid]   log %s!%s caller 0x%llx ret 0x%llx step %llu\n", log[i].dll.c_str(), log[i].function.c_str(),
                        (unsigned long long)log[i].caller_rip, (unsigned long long)log[i].return_address, (unsigned long long)log[i].step);
    }
    if (std::getenv("MACKY_X64_AOM_IMPORTS")) {
        // Re-baseline aid: every distinct (thread, import, caller) with its first step and count, in first-call order.
        struct Site { uint32_t thread; std::string fn; uint64_t caller, ret, step, n; };
        std::vector<Site> sites;
        for (const auto& c : ex.ImportLog()) {
            auto it = std::find_if(sites.begin(), sites.end(), [&](const Site& s) {
                return s.thread == c.thread_id && s.caller == c.caller_rip && s.fn == c.dll + "!" + c.function;
            });
            if (it == sites.end()) sites.push_back({c.thread_id, c.dll + "!" + c.function, c.caller_rip, c.return_address, c.step, 1});
            else ++it->n;
        }
        for (const Site& s : sites)
            std::printf("[x64_hybrid]   import thread 0x%x %s caller 0x%llx ret 0x%llx step %llu x%llu\n", s.thread, s.fn.c_str(),
                        (unsigned long long)s.caller, (unsigned long long)s.ret, (unsigned long long)s.step, (unsigned long long)s.n);
    }
    if (d3d12_bridge) {
        std::printf("[x64_hybrid]   d3d12 bridge: %zu live objects, %llu dropped draws, pending calls:", d3d12_bridge->LiveObjects(),
                    static_cast<unsigned long long>(d3d12_bridge->DroppedDraws()));
        for (const auto& [name, n] : d3d12_bridge->PendingCalls()) std::printf(" %s x%llu", name.c_str(), static_cast<unsigned long long>(n));
        std::printf("\n");
    }
    if (ex.HasNativeModule()) {
        const auto ns = ex.GetNativeStats();
        std::printf("[x64_hybrid]   native: %llu functions, %llu entries | verified %llu, changed bytes %llu | %llu enters, "
                    "native steps %llu (step hooks %llu), call hooks %llu (abandoned %llu), interpreted steps %llu | writable-page enters %llu (mismatches %llu), own writes %llu\n",
                    (unsigned long long)ns.functions, (unsigned long long)ns.entries, (unsigned long long)ns.verified,
                    (unsigned long long)ns.disabled, (unsigned long long)ns.enters, (unsigned long long)ns.native_steps,
                    (unsigned long long)ns.step_hooks, (unsigned long long)ns.call_hooks, (unsigned long long)ns.abandoned,
                    (unsigned long long)ns.interp_steps, (unsigned long long)ns.writable_enters,
                    (unsigned long long)ns.writable_mismatches, (unsigned long long)ns.own_writes);
        std::printf("[x64_hybrid]   native windows: %llu translate hooks, %llu walks (uncached: watched page %llu, writable image page %llu), %llu flushes, %llu byte checks after a hook, %llu direct calls\n",
                    (unsigned long long)ns.translates, (unsigned long long)ns.window_walks, (unsigned long long)ns.uncached_watch,
                    (unsigned long long)ns.uncached_image, (unsigned long long)ns.window_flushes, (unsigned long long)ns.rehashes, (unsigned long long)ns.direct_calls);
        if (const char* np = std::getenv("MACKY_X64_NATIVE_PROFILE"))
            ex.PrintNativeProfile(stdout, std::max<size_t>(40, std::strtoull(np, nullptr, 10)));
        // MACKY_X64_NATIVE_DISABLED=1 lists (up to 100) functions the entry check disabled; a comma list of VAs
        // (0x1437ac5bb,...) also says, for each, whether a disabled function contains it.
        if (const char* nd = std::getenv("MACKY_X64_NATIVE_DISABLED")) {
            const auto dis = ex.NativeDisabledFunctions();
            std::printf("[x64_hybrid]   native disabled functions: %zu", dis.size());
            for (size_t i = 0; i < dis.size() && i < 100; ++i)
                std::printf("%s0x%llx..0x%llx", i ? " " : " | ", (unsigned long long)dis[i].first, (unsigned long long)dis[i].second);
            std::printf("%s\n", dis.size() > 100 ? " ..." : "");
            for (const char* q = nd; *q;) {
                char* end = nullptr;
                const uint64_t va = std::strtoull(q, &end, 0);
                if (end == q) break;
                if (va) {
                    auto it = std::find_if(dis.begin(), dis.end(), [&](const auto& d) { return va >= d.first && va < d.second; });
                    if (it == dis.end()) std::printf("[x64_hybrid]   0x%llx: not in a disabled function\n", (unsigned long long)va);
                    else std::printf("[x64_hybrid]   0x%llx: in disabled function 0x%llx..0x%llx\n", (unsigned long long)va,
                                     (unsigned long long)it->first, (unsigned long long)it->second);
                }
                q = *end == ',' ? end + 1 : end;
            }
        }
    }
    // MACKY_X64_SNAPSHOT=<file>: the code the anti-tamper decrypted by the stop (executable ranges whose live
    // bytes differ from the exe), for `macky_recomp --image-snapshot`. Write it outside every repo.
    if (const char* snap_path = std::getenv("MACKY_X64_SNAPSHOT")) {
        macky::ImageSnapshot snap;
        std::string err;
        const bool ok = ex.ChangedCodeSnapshot(pe, snap, err) && macky::WriteImageSnapshot(snap_path, snap, &err);
        size_t bytes = 0;
        for (const auto& rg : snap.ranges) bytes += rg.bytes.size();
        std::printf("[x64_hybrid]   code snapshot %s: %s (%zu ranges, %zu bytes)\n", snap_path, ok ? "written" : err.c_str(),
                    snap.ranges.size(), bytes);
    }
    const macky::X64ExceptionStats exc = macky::X64ExceptionCounters(ex);
    std::printf("[x64_hybrid]   guest exceptions: %llu delivered, %llu NtContinue, %zu distinct (code, rip):",
                static_cast<unsigned long long>(exc.delivered), static_cast<unsigned long long>(exc.nt_continue),
                macky::X64ExceptionTrace(ex).size());
    for (const auto& [code, n] : exc.by_code) std::printf(" 0x%08x x%llu", code, static_cast<unsigned long long>(n));
    std::printf("\n");
    for (const auto& t : macky::X64ExceptionTrace(ex))
        std::printf("[x64_hybrid]   trap rip=0x%llx count=%llu\n", (unsigned long long)t.rip, (unsigned long long)t.count);
    std::printf("[x64_hybrid]   threads=%zu opens=%d\n", stats.threads.size(),
                (int)std::count_if(ex.ImportLog().begin(), ex.ImportLog().end(), [](const macky::X64ImportCall& c) { return c.function == "NtCreateFile"; }));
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

    // A diagnostic run with its own budget (MACKY_X64_AOM_STEPS) stops wherever that budget ends: the asserts below
    // are calibrated to the default budget, and an abort() there only opens a crash dialog on the Mac.
    if (budget_env) {
        std::printf("[x64_hybrid] calibration asserts skipped (MACKY_X64_AOM_STEPS)\n");
        return;
    }

    // __security_init_cookie ran to completion: new cookie and its complement.
    assert(ex.ReadU64(kCookieVa, cookie));
    uint64_t complement = 0;
    assert(ex.ReadU64(kCookieNotVa, complement));
    assert(cookie != kDefaultCookie && cookie != 0);
    assert((cookie >> 48) == 0);
    assert(complement == ~cookie);
    // The per-call import log is off on long D3D12 runs (SetImportLogging(false) above, unless
    // MACKY_X64_IMPORT_LOG): the dispatch counter always runs, the order is checked when logged.
    assert(ex.ImportsDispatched() >= 4);
    if (!ex.ImportLog().empty()) {
        assert(ex.ImportLog().size() >= 4);
        assert(ex.ImportLog()[0].function == "GetSystemTimeAsFileTime");
        assert(ex.ImportLog()[1].function == "GetCurrentThreadId");
        assert(ex.ImportLog()[2].function == "GetCurrentProcessId");
        assert(ex.ImportLog()[3].function == "QueryPerformanceCounter");
    }

    // Startup progress (see the comment above the test).
    assert(ex.TlsCallbacks().size() == 2);
    assert(stats.initterm_e_total == 2 && stats.initterm_e_done == 2);
    assert(stats.initterm_total == 7112 && stats.initterm_done >= 14);
    assert(stats.threads.size() >= 2 && stats.threads[0].start == 0x1425ea460ull);
    // Without the per-call log (MACKY_X64_AOM_D3D12 runs) the import checks below cannot be made: they pass.
    const bool import_logged = !ex.ImportLog().empty();
    auto called = [&](const char* fn) {
        return !import_logged || std::any_of(ex.ImportLog().begin(), ex.ImportLog().end(), [&](const macky::X64ImportCall& c) { return c.function == fn; });
    };
    assert(called("_initterm_e") && called("_initterm") && called("GetFileAttributesW"));
    assert(called("RtlCreateHeap") && called("RtlAllocateHeap")); // resolved through PEB->Ldr
    for (const char* nt : {"NtAllocateVirtualMemory", "NtProtectVirtualMemory", "NtFlushInstructionCache",
                           "NtQuerySystemInformation", "NtCreateSection", "NtMapViewOfSection", "NtUnmapViewOfSection",
                           "NtClose", "NtQueryInformationProcess", "NtReadVirtualMemory", "NtQueryVirtualMemory"}) {
        assert(called(nt)); // direct SYSCALLs from the anti-tamper (logged as "syscall!Nt...")
    }
    uint64_t hook = 0;
    assert(ex.ReadU64(ex.Wow64PrepareForExceptionSlot(), hook) && hook == 0x1438aff29ull);
    X64HybridExecutor::MemoryInfo near_image;
    assert(ex.VirtualQuery(0x147162000ull, near_image) && near_image.state == X64HybridExecutor::kMemCommit &&
           near_image.protect == 0x40 && near_image.region_size == 0x1004000); // the RWX block right after the image
    assert(called("__stdio_common_vswprintf_s") && called("RtlDosPathNameToNtPathName_U"));
    // Steam reachable: the main thread gets past GlobalMemoryStatusEx and the anti-tamper scanner (0x1028) faults (Lote 46).
    const bool steam_up = r.reason == X64StopReason::UnsupportedImport || r.reason == X64StopReason::UnhandledException ||
                          r.reason == X64StopReason::StepLimit ||
                          (r.reason == X64StopReason::Syscall && (r.error.find("NtGetContextThread") != std::string::npos ||
                                                                  r.error.find("NtQuerySystemInformation") != std::string::npos));
    if (stats.initterm_done == 7112) {
        // athens.dat opened twice through \\.\GLOBALROOT, then mapped, then volume/device opens (\??\C:).
        int opens = 0;
        for (const auto& c : ex.ImportLog()) opens += c.function == "NtCreateFile" ? 1 : 0;
        assert((!import_logged || opens == (steam_up ? 636 : 276)) && called("NtCreateSection") && called("NtQueryInformationFile"));
        // The clock check ran with Windows semantics (GetSystemTime, SystemTimeToFileTime,
        // FileTimeToSystemTime), then the section view was mapped.
        assert(called("NtMapViewOfSection") && called("GetSystemTime") && called("SystemTimeToFileTime") &&
               called("FileTimeToSystemTime"));
        // The random family ran (RtlGenRandom, four calls, all from 0x14393c2a1), then the 6 MB view of athens.dat
        // was scanned.
        assert(called("SystemFunction036"));
        // Encrypted functions decrypted on #UD (see the comment above): C000001D only, each taken by the
        // Wow64PrepareForException hook (0x1438aff29), which resumes with NtContinue; no VEH, no SEH.
        // The main thread's traps are the ones below (40 deliveries); the anti-tamper threads (0x1437ba798,
        // 0x1437b6740) start encrypted and decrypt their own code the same way, from their first instruction on.
        const uint64_t ud_total = steam_up ? 102242 : 1438; // Lote 55: 10,399 more (the run goes on past GetConsoleWindow to the 1.5G budget); Lote 54: 19,134 more (the main thread runs the strtok / ctype / towlower stretch to 1.45G steps); Lote 51: 19,033 more (the main thread no longer faults at 0x1425b3dc7 and goes on to the bitmap loader); Lote 50: the main thread now runs on to 1.2G steps with 38,061 more; Lote 46: 11 more; Lote 47: 26 more; Lote 48: the scanner runs ~31M more steps past NtGetContextThread (15,560); Lote 49: 55 more past EnumWindows
        assert(exc.by_code.at(macky::kX64StatusIllegalInstruction) == ud_total);
        // A budget that ends inside a trap's handler leaves that one delivered #UD without its NtContinue yet (Lote 55: 102,241 of 102,242).
        assert((exc.nt_continue == ud_total || (r.reason == X64StopReason::StepLimit && exc.nt_continue + 1 == ud_total)) &&
               exc.veh_handled == 0 && exc.seh_handled == 0);
        const auto trace = macky::X64ExceptionTrace(ex);
        const std::pair<uint64_t, uint64_t> traps[] = {
            {0x14378b92cull, 1}, {0x14378c23cull, 1}, {0x14378c24aull, 1}, {0x14378c24bull, 1}, {0x1437aa394ull, 1}, {0x1437ab5dcull, 1},
            {0x1437ac000ull, 1}, {0x1437bb088ull, 2}, {0x1437bb0bdull, 2}, {0x1437bb0c4ull, 2}, {0x1437bb2c7ull, 2}, {0x1437bb0beull, 2},
            {0x1437ab5d9ull, 1}, {0x14378c23aull, 1}, {0x143783278ull, 1}, {0x143786175ull, 1}, {0x143720fbcull, 1}, {0x143720ff0ull, 1},
            {0x143720ff7ull, 1}, {0x143721008ull, 1}, {0x143721118ull, 1}, {0x14371d308ull, 1}, {0x14371d39cull, 1}, {0x14371d8a0ull, 1},
            {0x1437d72f8ull, 1}, {0x1437d74f9ull, 1}, {0x1437d87e8ull, 1}, {0x1437d8824ull, 1}, {0x1437d8a90ull, 1}, {0x1437d8821ull, 1},
            {0x1437d74fcull, 1}, {0x1437d75a2ull, 1}, {0x1437d76b8ull, 1}, {0x1437d7790ull, 1}, {0x1437d8070ull, 1},
            {0x1437d8224ull, 1}, {0x1437d8330ull, 1}};
        assert(trace.size() >= 88);
        for (const auto& t : trace) {
            if (t.code == macky::kX64StatusIllegalInstruction)
                assert(t.handler == "Wow64PrepareForException 0x1438aff29" && t.outcome.rfind("NtContinue -> ", 0) == 0);
        }
        for (const auto& [rip, count] : traps) { // the main thread's traps, interleaved with the threads' own
            auto it = std::find_if(trace.begin(), trace.end(), [rip = rip](const auto& t) { return t.rip == rip; });
            assert(it != trace.end() && it->count >= count);
        }
        for (uint64_t start : {0x1437ba798ull, 0x1437b6740ull}) // each thread's first instruction is encrypted
            assert(std::any_of(trace.begin(), trace.end(), [start](const auto& t) { return t.rip == start; }));
        assert(called("NtSetInformationThread")); // ThreadHideFromDebugger (class 0x11)
        // NT synchronization objects and threads (see the comment above).
        assert(called("NtCreateEvent") && called("NtSetEvent") && called("NtCreateThreadEx"));
        assert(stats.threads.size() == (steam_up ? 21u : 19u) /* Lote 42: Steam reachable, one more worker */ && stats.threads[8].start == 0x143720914ull && stats.threads[11].start == 0x143720914ull && stats.threads[11].param == 3 && stats.threads[7].start == 0x143753c44ull && stats.threads[4].start == 0x1438ce864ull && stats.threads[4].param == 0x2000059d0ull &&
               stats.threads[5].start == 0x1438646a8ull && (stats.threads[5].param >> 12) == 0x20439cull && /* heap block: the offset in its page varies per run */
               stats.threads[2].start == 0x1437ba798ull && stats.threads[2].param == 0 &&
               stats.threads[3].start == 0x1437b6740ull && stats.threads[3].param == 0x2710);
        // The SSE4.1 variable blends (PBLENDVB, in the STL's vectorized uint64 minimum) run.
        // kernel32!GetLogicalProcessorInformation (initializer 0x140101750, _initterm #29, from 0x14306c355 and
        // 0x14306c371, after GetSystemInfo and LoadLibraryA / GetProcAddress) has a shim (x64_shims_sysinfo.cpp). The UCRT
        // locale family (x64_shims_locale.cpp: _create_locale("C") from 0x14010800d, initializer 0x140108000 = _initterm
        // #827, then _configthreadlocale, setlocale, localeconv...) plus bsearch / qsort, libm, the 64-bit C time family,
        // rand / srand, GetSystemDirectoryW and ntdll!LdrLoadDll (found by the anti-tamper through its name hash
        // 0x50ba7b632688747f, wrapper 0x1438c7670) carry the run through _initterm #2028. iphlpapi (x64_shims_iphlpapi.cpp)
        // answers the anti-tamper's network probe from the Mac's real cards: GetAdaptersInfo (name hash 0x438b8ed4ab6af843,
        // cached at 0x1453fe8c8, wrapper 0x1438c4a0c tail-jumping from 0x1438c4ba8 back into 0x1437d74fc at 0x1437d7544;
        // initializer 0x140113ea4, _initterm #2029 of 7112), then ws2_32!inet_addr (found by name hash 0x6a0d60e7cc4cbcf3 over the
        // loader's exports, cached at 0x1453fe8d8, wrapper 0x1438caa34) on the IP_ADDR_STRING texts, then iphlpapi!SendARP
        // (name hash 0x01e57fd1b2f58e88, cached at 0x1453fe8d0, wrapper 0x1438c8184) from 0x1437d7671 with
        // (inet_addr(text), inet_addr(constant), PULONG mac, PULONG len = 6). Stop: ucrt!_wcsupr_s (rcx = 0x1453f8ee0, the
        // "\\.\GLOBALROOT\Device\Harddisk..." path buffer of the anti-tamper, rdx = 0x410), called from 0x1437917cc
        // (returning to 0x1437917d2, in 0x14379172c), right after GetCurrentProcess (0x14379178b), a
        // __stdio_common_vswprintf_s and wcsrchr: a CRT wide-string function, not network. The previous build stopped on
        // the same call (same function, same initializer #2029); this build makes no new unsupported call before it.
        // The step count depends a little on the host topology and network (the game walks the records), hence the
        // range; measured on the 12-core (8 P + 4 E) development Mac with 1 active Wi-Fi card: 368,591,624 in all,
        // 368,338,661 on the main thread alone (368,338,640 + 21 of the TLS callbacks), 96 #UD (40 on the main thread),
        // 90,378 imports dispatched; ~23 s of wall time for the interpreter run (Release, Apple M4 Pro).
        // Past NtResetWriteWatch (MEM_WRITE_WATCH tracking, NtGet/ResetWriteWatch), FindFirstVolumeW, GetUserNameW and
        // GetComputerNameExW, the UCRT case family, the NT volume opens / FSCTL / storage IOCTLs, GetProductInfo,
        // GetCurrentHwProfileW, NtQuerySystemInformation classes 35, 90 and 103 and NtOpenProcess (the anti-tamper opens its
        // own PID from the `syscall; ret` gadget at 0x4002106f0; it gets a Process object), the run is still in _initterm
        // #2030 (initializer 0x14011aecc). OpenProcessToken (the anti-tamper's hash-resolved wrapper, called from
        // 0x1438c7ff0) now has a shim (process token + SID family: OpenProcessToken, OpenThreadToken, GetTokenInformation,
        // IsValidSid... in x64_shims_crt.cpp); the token handle comes back and ~1.2M steps of the anti-tamper run on.
        // Stop: Syscall 0x2a (NtSetInformationProcess) not implemented, at the `syscall; ret` gadget 0x4002106f0, inside the
        // guest call _initterm made, 466,532,144 steps (466,068,533 on the main thread), 317 #UD (all C000001D, all
        // NtContinue), 92,450 imports dispatched, 11,823 heap blocks. The call: ProcessHandle -1, class 0x28
        // (ProcessInstrumentationCallback), info 0x7f0ffc30, length 0x10. It follows the privilege family
        // (LookupPrivilegeValueW / A, LookupPrivilegeNameW / A, AdjustTokenPrivileges in x64_shims_crt.cpp, exported by the
        // synthetic advapi32): the anti-tamper's hash-resolved LookupPrivilegeValueW (hash 0xdb20957f2fa27a34, wrapper
        // 0x1438c7cd0, from 0x14379051d) and AdjustTokenPrivileges now answer (SeDebugPrivilege = LUID 20, then
        // ERROR_NOT_ALL_ASSIGNED on a non-elevated token). Next wall: NtSetInformationProcess(ProcessInstrumentationCallback).
        // WinMain is not reached (_initterm: 2029/7112).
        // NtSetInformationProcess is now implemented (State::proc in x64_shims_crt.cpp: ProcessInstrumentationCallback and
        // the rest of the family; the call above is answered STATUS_SUCCESS). The run goes on ~2.1M steps, through
        // kernelbase!EnumDisplayMonitors (called from 0x1438c4398, returning to 0x14377b197, inside the encrypted function
        // at 0x14375809c) and stops on an access violation at rip 0 inside the guest call the shim makes to the monitor
        // callback: 468,634,252 steps (468,170,372 on the main thread), 326 #UD (all C000001D, all NtContinue), the AV
        // reaching Wow64PrepareForException (0x1438aff29), whose SEH filter (0x14370ebe4, the C++ exception filter) answers
        // CONTINUE_SEARCH. That AV was a `jmp r8` to 0 in the anti-tamper's hash-resolved wrapper 0x1438c84b0 (called from
        // 0x1437598b5, inside the monitor callback 0x14377b1a4): it walks the loader's export tables for the name hash
        // 0x0dd72603a5ff68b7 (= SetConsoleCtrlHandler), caches the miss as 0 at 0x1453fe878 and tail-jumps to it. The synthetic
        // kernel32 / kernelbase now export SetConsoleCtrlHandler (shim in x64_shims_crt.cpp, handler list, no console), so the
        // callback registers its handler (0x14372131c, TRUE) and the run goes on ~6.3M steps. The export is published at the
        // first EnumDisplayMonitors (x64_shims_monitor_handle.cpp), not at registration, so the AomClockFlag budget (13278379)
        // is unchanged.
        // The version.dll family (x64_shims_version.cpp: GetFileVersionInfoSize[Ex], GetFileVersionInfo[Ex], VerQueryValue, A and W)
        // is implemented. The anti-tamper's call from 0x1438c5688 (returning to 0x1437de3a9, inside the EnumDisplayMonitors
        // callback) asks GetFileVersionInfoSizeW about the name L"PARENT OBFUSCATED", which is no file: it gets 0 and
        // ERROR_FILE_NOT_FOUND, as on Windows, and the run goes on ~14M steps (a new thread, 0x101c, starts at 0x1438646a8).
        // That `call rdi` was kernel32!OpenEventW (name hash 0xfdf4656c5923183c, FNV-1a 64 of the lower-cased name with the
        // basis 0x811c9dc5 and the prime 0x1000193; the arguments are (EVENT_MODIFY_STATE, FALSE, L"DBWIN_BUFFER_READY"), not
        // CreateToolhelp32Snapshot): the OutputDebugString monitor protocol. The thread resolves, through the same walk of the
        // loader's export tables (function 0x1438646a8, cached in globals): OpenEventW, CreateEventW (0xdc3dd944066cbaa0, for
        // DBWIN_BUFFER_READY with (NULL, FALSE, TRUE) and DBWIN_DATA_READY with (NULL, FALSE, FALSE)), OpenFileMappingW
        // (0x886c65c64792a24c, FILE_MAP_READ, L"DBWIN_BUFFER") and CreateFileMappingW (0x48211b58d6e84138); it maps the view
        // with its own NtMapViewOfSection wrapper (0x1438b6004) and waits with NtWaitForMultipleObjects on
        // {DBWIN_DATA_READY, its own event}, so it acts as the debug monitor. The OpenEvent / OpenMutex / OpenSemaphore and
        // CreateFileMapping / OpenFileMapping / MapViewOfFile / UnmapViewOfFile shims (x64_shims_crt.cpp) are exported by the
        // synthetic kernel32 / kernelbase at the first EnumDisplayMonitors (not at registration: the AomClockFlag budget,
        // 13278379, is unchanged). On Windows nobody owns those objects, so the Open* calls fail (ERROR_FILE_NOT_FOUND) and the
        // Create* calls make them; thread 0x101c now runs ~9.8 M steps and blocks.
        // NtQueryVirtualMemory(MemoryWorkingSetExInformation, class 4) and the sibling classes 3 (MemoryRegionInformation) and
        // 6 (MemoryImageInformation) are implemented (x64_shims_crt.cpp; TestQueryVirtualMemoryClasses). The anti-tamper's
        // EnumDisplayMonitors callback (main thread, rip 0x4002106f0) asks class 4 three times, one 16-byte entry each, for the
        // consecutive pages 0x400540000, 0x400541000 and 0x400542000 (the guest heap): they are committed PAGE_READWRITE private
        // memory, so it gets Valid | ShareCount 1 | PAGE_READWRITE. The run goes on ~15 M steps.
        // user32 window queries (GetShellWindow, GetWindowThreadProcessId, IsWindowVisible, GetParent, GetAncestor, GetWindow,
        // CallWindowProcA/W, GetWindowTextA, GetWindowTextLength*, IsWindowEnabled, IsZoomed in x64_shims_user32_windows.cpp).
        // The unhandled access violation (0xC0000005 at rip 0) on thread 0x1020 (start 0x14385c928, the anti-tamper's window
        // scanner) was a `jmp r8` to 0 in the hash-resolved wrapper 0x1438c61c8 (cached at 0x1453fe960, tail-jump at 0x1438c6346):
        // it walks the loader's export tables for the name hash 0x5baf20486d6dc273 = GetShellWindow (user32; the exe does not
        // import it), caches the miss as 0 and jumps to it. Same walk as before (FNV-1a 64 of the lower-cased name, basis
        // 0x811c9dc5, prime 0x1000193). The sibling wrappers of that group resolve GetWindowThreadProcessId (0x1438c71e6),
        // IsWindowVisible, GetParent, GetWindowTextW, GetWindowRect, ShowWindow and GetDesktopWindow, and the input group at
        // 0x143866f3f..0x1438678b7 resolves GetKeyState, GetAsyncKeyState, GetCursorPos, SetCursorPos, SetCapture, ClientToScreen,
        // ScreenToClient, GetClientRect, GetForegroundWindow and CallWindowProcA: all are exported with it. user32's family is
        // published at the first EnumDisplayMonitors (x64_shims_monitor_handle.cpp), not at registration, so the AomClockFlag budget
        // (13278379) is unchanged. The window-scanner calls GetShellWindow (0x1438c6346), then GetWindowThreadProcessId on it
        // (0x1438c734c, returning the shell process: pid 0x0A38, tid 0x0A3C, not the guest) and NtOpenProcess on that pid
        // (STATUS_INVALID_PARAMETER: only the guest and PID 4 exist as processes), then waits on event 0x138.
        // Stop: unsupported import ucrt!mbstowcs_s (api-ms-win-crt-convert-l1-1-0.dll), called from 0x143762809 (returning to
        // 0x14376280f) on the main thread, inside the guest call EnumDisplayMonitors makes to the monitor callback, itself inside
        // the _initterm call: 659,257,230 steps (646,960,297 on the main thread, runnable at the import trampoline), 532 #UD
        // (all C000001D, all NtContinue), 95,768 imports dispatched, 11,973 heap blocks, 8 threads (0x1020 now blocked on its
        // event 0x138 instead of halted). WinMain is not reached (_initterm: 2029/7112, initializer 0x14011aecc).
        // The UCRT convert family (mbstowcs_s, _mbstowcs_s_l, mbstowcs, wcstombs[_s], mbtowc, wctomb[_s], mbrtowc, wcrtomb[_s],
        // mbsrtowcs[_s], wcsrtombs[_s] and the _l twins, in x64_shims_locale.cpp over the CTYPE code page; TestMultibyteConvertFamily)
        // is implemented. The anti-tamper's mbstowcs_s (from 0x143762809, returning to 0x14376280f, in the EnumDisplayMonitors
        // callback, "C" locale) now returns, and the run goes on ~8.1M steps. New stop: Syscall 0x4 (NtCreateFile) at the
        // `syscall; ret` gadget 0x4002106f0, "NT namespace of \device\vmsmb not modelled" (\??\GLOBALROOT\device\vmsmb, the Hyper-V
        // VM-SMB device, probed like the other \.\GLOBALROOT\Device paths), on the main thread inside the same EnumDisplayMonitors
        // callback: 667,334,289 steps (655,037,356 on the main thread, runnable), 532 #UD (all C000001D, all NtContinue), 96,043 imports
        // dispatched, 11,980 heap blocks, 8 threads, NtCreateFile opens = 13. WinMain is not reached (_initterm: 2029/7112).
        // The Hyper-V VM-SMB device is absent, as on a bare-metal Windows (GuestPathMap::FromNt: NAME_NOT_FOUND, whatever the
        // disposition; the other VM/hypervisor/sandbox device names are the same family, TestPaths). The probe is the only
        // device AoM opens in this stretch. The run goes on ~55.4M steps. New stop: Syscall 0x4 (NtCreateFile) at 0x4002106f0,
        // "alternate data stream in \??\GLOBALROOT\Device\HarddiskVolume3\...\AoMRT_s.exe:1 not modelled" (an NTFS stream
        // ":1" of the game's own exe, a different family from the device probes), on the main thread: 722,707,548 steps
        // (710,197,474 on the main thread, runnable), 570 #UD (all C000001D, all NtContinue), 98,706 imports dispatched, 12,021 heap
        // blocks, 8 threads, NtCreateFile opens = 14. WinMain is not reached (_initterm: 2029/7112).
        // NTFS alternate data streams are modelled (GuestPathMap::FromNt, TestNtFileIo): "file::$DATA" is the file itself, a
        // named stream ("file:1", ":Zone.Identifier") never exists on the host: NtCreateFile FILE_OPEN -> STATUS_OBJECT_NAME_NOT_FOUND
        // when the base file exists, STATUS_OBJECT_PATH_NOT_FOUND when its folder does not. AoM probes three streams of its own exe,
        // \??\GLOBALROOT\Device\HarddiskVolume3\...\AoMRT_s.exe:1, :2 and :4 (NtCreateFile opens 14 -> 16 with
        // :2 and :4), all NAME_NOT_FOUND, and goes on ~7.4M steps. New stop: UnhandledException 0xC0000005
        // at rip 0 (a call through a null pointer) on the main thread, inside the EnumDisplayMonitors callback inside _initterm:
        // 730,162,162 steps (717,651,696 on the main thread), 574 #UD (all C000001D, all NtContinue), 99,009 imports dispatched,
        // 12,026 heap blocks, 8 threads, NtCreateFile opens = 16. The last import is _stricmp (0x1438cac4c). WinMain is not
        // reached (_initterm: 2029/7112).
        // The call through null was a failed lookup by plain name, not by hash: from 0x1438b3bc0 the anti-tamper walks the export
        // names of kernel32.dll with a case-insensitive _stricmp (0x1438cac4c) for "BaseGetNamedObjectDirectory" (decoded on the
        // stack by a XOR loop) and calls the result (0x1438b3bcd) with a pointer to a zeroed HANDLE. It is kernelbase's cached
        // handle to \Sessions\1\BaseNamedObjects, used at once as the RootDirectory of an NtCreateMutant (0x1438e20a0, access
        // 0x1f0001). Implemented: BaseGetNamedObjectDirectory (published at the first EnumDisplayMonitors)
        // and OBJECT_ATTRIBUTES.RootDirectory in the Create/Open Event / Semaphore / Mutant services (TestNtSync part 10). The run
        // goes on ~1.8M steps. New stop: UnsupportedImport kernel32.dll!SetHandleInformation (the anti-tamper marks the mutant it
        // just created) at the trampoline 0x7ffe000014b0, on the main thread inside the EnumDisplayMonitors callback inside
        // _initterm: ~728-732M steps in all (the total varies a few million from run to run with the thread schedule; the main
        // thread ~716M), 574 #UD (all C000001D, all NtContinue), 7 threads + main, NtCreateFile opens = 16. WinMain is not reached
        // (_initterm: 2029/7112).
        // SetHandleInformation / GetHandleInformation are implemented (per-handle HANDLE_FLAG_INHERIT / PROTECT_FROM_CLOSE in
        // State::handle_flags, honoured by CloseHandle and NtClose; test_x64_monitor_handle). The anti-tamper's call from
        // 0x143887945 marks the mutant it just created and the run goes on ~1.2M steps. New stop: UnhandledException 0xC0000005
        // at rip 0 (a call through null) on the main thread, inside the EnumDisplayMonitors callback inside _initterm:
        // ~733.2M steps in all (720.7M on the main thread), 581 #UD (all C000001D, all NtContinue) + the AV, 99,039 imports
        // dispatched, 12,030 heap blocks, 7 threads + main, NtCreateFile opens = 16. Same failed lookup by name hash as before:
        // the call at 0x14381bb4f (returning to 0x14381bb54) enters the wrapper 0x1438c7810, which walks the loader's export
        // tables for the FNV-1a 64 hash 0x1056a6a113ccfe83 = ntdll!LdrRegisterDllNotification (its sibling at 0x1438c79df,
        // 0x7aea46fc921ab7be, is LdrUnregisterDllNotification), caches the miss as 0 and jumps to it. Next: those two
        // exports. WinMain is not reached (_initterm: 2029/7112).
        // ntdll!LdrRegisterDllNotification / LdrUnregisterDllNotification are implemented (x64_shims_crt.cpp; TestNtSync part 11):
        // the callback is stored under a non-null cookie and never fired (no LoadLibrary path notifies yet); both are published in
        // ntdll.dll at the first EnumDisplayMonitors (they start with Ldr, so the Nt*/Zw* syscall numbering and the AomClockFlag
        // budget, 13278379, are untouched). The anti-tamper's call from 0x14381bb4f registers its callback and the run goes on
        // ~1.9M steps. New stop: Syscall 0x4 (NtCreateFile) at 0x4002106f0, "DOS device interception00 not modelled"
        // (\??\interception00, the Interception keyboard/mouse-filter driver device, probed like the VM/sandbox devices), on the
        // main thread inside the EnumDisplayMonitors callback inside _initterm: 735,110,464 steps in all (722,591,374 on the main
        // thread), 603 #UD (all C000001D, all NtContinue), 99,363 imports dispatched, 12,050 heap blocks, 7 threads + main,
        // NtCreateFile opens = 17 (the 17th is this one). WinMain is not reached (_initterm: 2029/7112).
        // Absent filter/debugger/cheat driver devices are modelled (x64_paths.cpp IsAbsentVirtualizationDevice: interception<digits>,
        // sice, ntice, syser, dbk*, cedriver*, ...). The anti-tamper enumerates \\??\\interception00 .. interception100 (%02d widens),
        // then probes \\??\\Driver, all NAME_NOT_FOUND; NtCreateFile opens = 275. New stop: Syscall 0x19 (NtQuerySystemInformation) at
        // 0x4002106f0, "SystemInformationClass 11 not modelled" (SystemModuleInformation, the loaded-kernel-modules list), on the main
        // thread inside the EnumDisplayMonitors callback inside _initterm: 754,914,164 steps in all (742,394,290 on the main thread),
        // 620 #UD (all C000001D, all NtContinue), 102,270 imports dispatched, 12,100 heap blocks, 7 threads + main.
        // WinMain is not reached (_initterm: 2029/7112).
        // NtQuerySystemInformation(11) SystemModuleInformation is modelled (25 kernel modules, 296-byte entries; the anti-tamper
        // asks with 1192 bytes, reads NumberOfModules from the partial write and retries with count * 297). The run goes on to
        // kernel32!MultiByteToWideChar (no shim yet), called from 0x1438b56c4, on the main thread inside the EnumDisplayMonitors
        // callback inside _initterm: 757,368,683 steps in all (744,848,809 on the main thread), 620 #UD, 102,316 imports
        // dispatched, 12,102 heap blocks, 7 threads + main. WinMain is not reached (_initterm: 2029/7112).
        // kernel32!MultiByteToWideChar / WideCharToMultiByte are implemented (x64_shims_locale.cpp; Windows semantics: cb/cch -1, size
        // query, ERROR_INSUFFICIENT_BUFFER, MB_ERR_INVALID_CHARS, default char; UTF-8/UTF-7/symbol/SBCS/DBCS). The enumeration then
        // loops over the shell's processes (GetShellWindow x19, NtOpenProcess x19, wcsrchr/_wcsicmp name checks) and the run stops
        // at an unhandled access violation, a call to address 0 (return address 0x1438b1b52, rax 0x7ffdf3f00010, rcx 0x7ffdf1b00000),
        // on the main thread inside the EnumDisplayMonitors callback inside _initterm: 763,105,647 steps in all (750,585,381 on the
        // main thread), 664 #UD (all C000001D, all NtContinue), 103,359 imports dispatched, 12,136 heap blocks, 7 threads + main.
        // WinMain is not reached (_initterm: 2029/7112).
        // dbghelp!ImageNtHeader (with its ImageDirectoryEntryToData[Ex] / ImageRvaToSection / ImageRvaToVa siblings and ntdll's
        // RtlImageNtHeader[Ex] / RtlImageDirectoryEntryToData / RtlImageRvaToSection / RtlImageRvaToVa twins) is implemented
        // (x64_shims_imagehlp.cpp; test_x64_monitor_handle). Cause of the previous stop: the call at 0x1438b1b4d enters the
        // wrapper 0x1438c7350, which walks the loader's export tables for the FNV-1a 64 hash 0xa943136a665deafd = ImageNtHeader
        // (rcx = an image base, 0x7ffdf1b00000; the result's OptionalHeader.AddressOfEntryPoint, +0x28, is read at once),
        // caches the miss as 0 and jumps to it. The exports are published lazily at the first EnumDisplayMonitors in
        // dbghelp.dll / imagehlp.dll / ntdll.dll. The run goes on ~14.7M steps. New stop: UnsupportedImport
        // kernel32.dll!CreateTimerQueue (called from 0x1438dc7ae) at the trampoline 0x7ffe00001240, on the main thread inside the EnumDisplayMonitors
        // callback inside _initterm: 777,846,878 steps in all (765,312,903 on the main thread), 731 #UD (all C000001D, all
        // NtContinue), 104,238 imports dispatched, 12,158 heap blocks, 7 threads + main. WinMain is not reached
        // (_initterm: 2029/7112).
        // kernel32!CreateTimerQueue / CreateTimerQueueTimer / ChangeTimerQueueTimer / DeleteTimerQueueTimer / DeleteTimerQueueEx /
        // DeleteTimerQueue are implemented (x64_shims_crt.cpp; TestTimerQueue). The anti-tamper (0x1438dc7ae) makes one queue and one
        // timer on it: CreateTimerQueueTimer(&timer, queue, callback 0x1437c3304, Parameter 0, DueTime 1 ms, Period 500 ms,
        // Flags 0x10 = WT_EXECUTELONGFUNCTION). The queue's worker (a guest thread 0x1024 started at the private import
        // MackyTimerQueueWorker) runs the callback. The callback opens three threads by CLIENT_ID (NtOpenThread) and asks
        // NtQueryInformationThread class 0 (ThreadBasicInformation) for each, then closes them (modelled now, with ThreadTimes,
        // Win32StartAddress, IsIoPending, HideFromDebugger, BreakOnTermination and IdealProcessorEx); the worker goes back to
        // waiting on its queue (Blocked). New stop: UnsupportedImport ucrt!_seh_filter_exe, called from 0x14370f157 (returns to
        // 0x143babc0a), inside a guest call made by vcruntime140!__C_specific_handler, i.e. an SEH filter of the first access
        // violation (C0000005, 1 delivery) the game takes: 809,428,762 steps in all (796,764,367 on the main thread), 763 #UD
        // (all C000001D, all NtContinue) + that one C0000005, 109,790 imports dispatched, 13,218 heap blocks, 8 threads + main.
        // WinMain is not reached (_initterm: 2029/7112).
        // The access violation was NOT an unhandled filter case but a failed lookup by name hash, again: on the main thread, rip
        // 0x1437e5036 `movups xmm0,[r8]` with r8 = 0 (a read of address 0, ExceptionInformation[0] = 0 read, [1] = 0), inside the
        // anti-tamper's API-prologue check (the routine called from 0x1437e4711): it walks the loader's export tables for the
        // FNV-1a 64 hash 0xf245ce6aaedfae25 = kernel32!ReadProcessMemory (its siblings in the same routine: VirtualProtect,
        // NtSetInformationProcess, NtDuplicateObject, GetLocalTime, GetSystemTime, OutputDebugStringA, all already exported),
        // finds nothing, stores 0 and copies the first 16 bytes of "the function" from address 0. No __try/__except covers it,
        // so __C_specific_handler ran the exe's top-level filter, ucrt!_seh_filter_exe (0x14370f157). Both are implemented now:
        // kernel32!ReadProcessMemory / WriteProcessMemory (x64_shims_crt.cpp; TestProcessMemory), published lazily in kernel32
        // and kernelbase at the first EnumDisplayMonitors, and ucrt!_seh_filter_exe / _seh_filter_dll (EXCEPTION_CONTINUE_SEARCH,
        // no signal handler; TestSehFilter). The run goes on ~49.6M steps, with no access violation any more. New stop:
        // Syscall 0x2a (NtSetInformationProcess) at 0x4002106f0, "NtSetInformationProcess class 15 not modelled"
        // (ProcessWorkingSetWatch), on the main thread inside the EnumDisplayMonitors callback inside _initterm: 859,021,186 steps
        // in all (845,997,610 on the main thread), 811 #UD (all C000001D, all NtContinue), 0 C0000005, 112,079 imports dispatched,
        // 13,231 heap blocks, 8 threads + main. WinMain is not reached (_initterm: 2029/7112).
        // Lote 27: ProcessWorkingSetWatch (class 15, NtSetInformationProcess(-1, 15, NULL, 0), once) and its Ex query are
        // implemented (TestSetInformationProcess), so that call returns STATUS_SUCCESS. The run goes on ~6.5M steps. New
        // stop: UnhandledException, STATUS_ACCESS_VIOLATION (C0000005) at rip 0 on the main thread: a call to a NULL function
        // pointer from the function at 0x1438c4058 (a `mov rax,rsp` prologue), called from 0x143771f65 (return 0x143771f6a,
        // after a memset at 0x143771f4d), the hash-resolved API-pointer pattern again (the export it looks up is missing).
        // 865,519,090 steps in all (852,495,514 on the main thread), 829 #UD (all NtContinue) + 1 C0000005, 166,757
        // imports dispatched, 21,605 heap blocks. _initterm: 2029/7112, still in #2030 (0x14011aecc).
        // Lote 28: the wrapper at 0x1438c4058 resolves user32!EnumDisplayDevicesW (FNV-1a 64 hash 0x27ec59b77a77ed0a; its sibling
        // 0x1438c4236 is EnumDisplayMonitors, 0xec021e23b935c679). The EnumDisplayDevices / EnumDisplaySettings family
        // (A/W, Ex) is implemented (x64_shims_monitor_handle.cpp, test_x64_monitor_handle) and published lazily in user32 at
        // the first EnumDisplayMonitors. The call now returns (user32!EnumDisplayDevicesW, then wcsncpy_s) and the run goes on
        // ~23.5M steps. New stop: UnsupportedImport kernelbase.dll!DeleteFileW, called from 0x1438d0045 (return 0x1438d0048),
        // on the main thread inside _initterm. 889,006,810 steps in all (875,753,398 on the main thread), 891 #UD (all
        // NtContinue), 0 C0000005, 167,672 imports dispatched, 21,650 heap blocks, 9 threads + main (new: 0x1028, start 0x143753c44), _initterm still 2029/7112
        // (#2030, 0x14011aecc).
        // Lote 29: kernel32!DeleteFile / RemoveDirectory / CreateDirectory / MoveFile / MoveFileEx / CopyFile (A/W, x64_files.cpp) are
        // implemented; the host view stays read-only unless X64CrtShimConfig::writable_prefixes lists a prefix (here none).
        // The anti-tamper calls DeleteFileW three times with an empty name (ERROR_PATH_NOT_FOUND) and the run goes on ~9M
        // steps: _initterm 2029 -> 2522/7112 (initializer #2523, 0x14000cd70). New stop: UnsupportedImport
        // kernel32.dll!PowerCreateRequest, called from 0x14000cd95 (return 0x14000cd9b), on the main thread inside _initterm.
        // 897,910,177 steps in all (884,656,765 on the main thread), 933 #UD (all NtContinue), 169,294 imports dispatched,
        // 21,658 heap blocks, 10 threads + main (new: 0x102c, start 0x143720914, created, not yet run).
        // Lote 30: kernel32!PowerCreateRequest / PowerSetRequest / PowerClearRequest / SetThreadExecutionState are implemented
        // (x64_shims_crt.cpp; TestPowerRequest; published lazily in kernel32 and kernelbase at the first EnumDisplayMonitors). The
        // initializer #2523 (0x14000cd70) creates a request and sets it, and the run goes on ~1.2M steps through 145 more
        // initializers: _initterm 2522 -> 2668/7112 (initializer #2669, 0x140047320). New stop: UnsupportedImport
        // msvcp140.dll!?_Random_device@std@@YAIXZ (std::random_device::random_device), called from 0x140047324 (return
        // 0x14004732a), on the main thread inside _initterm. 899,065,284 steps in all (885,512,773 on the main thread),
        // 1,242 #UD (all NtContinue), 182,897 imports dispatched, 21,677 heap blocks, 13 threads + main (new: 0x1030, 0x1034,
        // 0x1038, start 0x143720914, params 1..3, each waiting on its own event; 0x102c now waits on 0x224). WinMain is not reached.
        // Lote 31: msvcp140!?_Random_device@std@@YAIXZ (unsigned int std::_Random_device(void), the std::random_device constructor's
        // helper) is implemented in x64_random.cpp: one 32-bit value per call, in eax, from the same stream as rand_s / RtlGenRandom
        // (real entropy by default, SplitMix64 with X64CrtShimConfig::random_seed). The run goes on ~145K steps through 572 more
        // initializers: _initterm 2668 -> 3240/7112 (initializer #3241, 0x14005cab0). New stop: UnsupportedImport
        // msvcp140.dll!?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z (std::locale::_Init, the C++ locale runtime), called from 0x14005cac2
        // (return 0x14005cac8), on the main thread inside _initterm. 899,210,183 steps in all (885,657,672 on the main thread),
        // 1,242 #UD (all NtContinue), 184,248 imports dispatched, 21,677 heap blocks, 13 threads + main. WinMain is not reached.
        // Lote 32: the msvcp140 std::locale family is implemented (x64_shims_msvcp140_locale.cpp; test_x64_msvcp140_locale): _Init builds
        // the classic locale (_Locimp with the ctype/codecvt/collate/time_get facets, MSVC x64 layout), the guest's locale::id
        // objects are real guest cells (IAT slots patched), _Lockit, _Incref/_Decref, _Getcat, _Locimp_Addfac, collation helpers.
        // AoMRT_s.exe imports 214 msvcp140 symbols (about 40 of them the locale/facet family; the iostream, ppl and xthreads rest is
        // not part of this lot). The run goes on ~265K steps through 869 more initializers: _initterm 3240 -> 4109/7112
        // (initializer #4110, 0x140091650). New stop: UnsupportedImport shell32.dll!CommandLineToArgvW, called from 0x140091664
        // (return 0x14009166a), on the main thread inside _initterm. 899,473,410 steps in all (885,920,899 on the main thread),
        // 1,242 #UD (all NtContinue), 188,741 imports dispatched, 21,691 heap blocks, 13 threads + main. WinMain is not reached.
        // Lote 33: shell32 is implemented (x64_shims_shell32.cpp; test_x64_shell32): CommandLineToArgvW (one heap block, LocalFree-compatible),
        // SHGetKnownFolderPath / SHGetFolderPath{A,W} / SHGetSpecialFolderPath{A,W} over C:\Users\macky, ShellExecute{A,W} (SE_ERR_ACCESSDENIED),
        // and ole32's CoTaskMemAlloc/Realloc/Free. The run goes on through 2,749 more initializers: _initterm 4109 -> 6858/7112
        // (initializer 0x1400f9a90). New stop: UnsupportedImport api-ms-win-core-file-l1-1-0.dll!CreateFileA, called from 0x1400f9b17
        // (return 0x1400f9b1d), on the main thread inside _initterm. 901,434,410 steps in all (887,730,000 on the main thread),
        // 1,352 #UD (all NtContinue), 206,006 imports dispatched, 21,693 heap blocks, 13 threads + main. WinMain is not reached.
        // Lote 34: kernel32 CreateFileA/W, ReadFile, GetFileSize[Ex] and SetFilePointer[Ex] are implemented (x64_shims_crt.cpp,
        // test_x64_createfile). The game opens "steam_appid.txt" (relative, GENERIC_WRITE, OPEN_EXISTING) from 0x1400f9b17: not
        // in the install folder, so ERROR_FILE_NOT_FOUND. The last _initterm initializer (0x1401015a0) returns: _initterm 7112/7112,
        // the CRT calls GetStartupInfoW and _get_narrow_winmain_command_line and enters WinMain. New stop: UnsupportedImport
        // ntdll.dll!RtlGetVersion, called from 0x1401230ca (return 0x1401230cc) inside WinMain after GetModuleHandleW/GetProcAddress.
        // 916,850,560 steps in all (901,003,227 on the main thread), 1,438 #UD (all NtContinue), 213,826 imports dispatched,
        // 21,741 heap blocks, 13 threads + main. WinMain IS reached.
        // Lote 35: the Windows version family is implemented (x64_shims_osversion.cpp; test_x64_osversion): ntdll!RtlGetVersion
        // (276 / 284 bytes), RtlGetNtVersionNumbers, VerSetConditionMask, RtlVerifyVersionInfo, kernel32 VerifyVersionInfo{A,W},
        // GetVersion and GetVersionEx{A,W}, all answering 10.0.19045 (SP 0.0, VER_NT_WORKSTATION, SINGLEUSERTS). WinMain calls
        // RtlGetVersion from 0x1401230ca and goes on through mbstowcs, __stdio_common_vswprintf, GetComputerNameExW and
        // GetModuleFileNameW. New stop: UnsupportedImport bugsplat64.dll!??0MiniDmpSender@@QEAA@PEB_W000K@Z (the crash reporter's
        // constructor), called from 0x1425b2288 (return 0x1425b228e), inside WinMain. 916,855,304 steps in all, 1,438 #UD (all
        // NtContinue), 213,883 imports dispatched, 21,741 heap blocks, 13 threads + main, _initterm 7112/7112.
        // Lote 36: the whole bugsplat64.dll surface AoMRT_s.exe imports is implemented (x64_shims_bugsplat.cpp; test_x64_bugsplat):
        // the MiniDmpSender constructor (returns this; database / app / version / appendix / flags kept per object), the virtual
        // destructor, setFlags, setGuardByteBufferSize, setDefaultUser{Name,Email,Description}, sendAdditionalFile and
        // removeAdditionalFile. Inert: no telemetry, dialog or disk. WinMain goes on through set_terminate, _set_purecall_handler,
        // _set_invalid_parameter_handler, _set_new_handler, signal, _set_abort_behavior and the five bugsplat setters, then
        // CreateSemaphoreW and __stdio_common_vsprintf. New stop: UnsupportedImport winmm.dll!timeBeginPeriod, called from
        // 0x14015811d (return 0x140158123), inside WinMain. 917,031,652 steps in all, 1,438 #UD (all NtContinue), 214,987 imports
        // dispatched, 21,741 heap blocks, 12 threads + main, _initterm 7112/7112.
        // Lote 37: the winmm.dll timer family is implemented (x64_shims_winmm.cpp; test_x64_winmm): AoMRT_s.exe imports only
        // timeBeginPeriod and timeEndPeriod; timeGetTime, timeGetDevCaps and timeGetSystemTime are registered with them (virtual
        // clock). timeBeginPeriod returns from 0x14015811d, then WinMain goes on through WideCharToMultiByte, GetModuleHandleA,
        // SetThreadDescription, GetCurrentThread and SetThreadPriority. New stop: UnsupportedImport oleaut32.dll!#8 (VariantInit,
        // by ordinal), called from 0x14018962c (return 0x140189632), inside WinMain. 917,032,209 steps in all, 1,438 #UD (all
        // NtContinue), 215,014 imports dispatched, 21,741 heap blocks, 12 threads + main, _initterm 7112/7112.
        // Lote 38: the oleaut32.dll BSTR / VARIANT family is implemented (x64_shims_oleaut32.cpp; test_x64_oleaut32): AoMRT_s.exe
        // imports five entries, all by ordinal (#2 SysAllocString, #6 SysFreeString, #7 SysStringLen, #8 VariantInit, #9 VariantClear);
        // they are registered with the rest of the family by name and as "oleaut32.dll!#<ordinal>". VariantInit returns to 0x140189632.
        // New stop: UnsupportedImport api-ms-win-core-com-l1-1-0.dll!CoInitializeEx, called from 0x140189636 (return 0x14018963c),
        // inside WinMain. 917,032,213 steps in all, 1,438 #UD (all NtContinue), 215,015 imports dispatched, 21,741 heap blocks,
        // 12 threads + main, _initterm 7112/7112.
        // Lote 39: the COM family is implemented (x64_shims_com.cpp; test_x64_com), by bare name for ole32, combase and
        // api-ms-win-core-com-l1-1-0/1: CoInitialize(Ex) / CoUninitialize (apartment per thread, STA vs MTA, S_FALSE,
        // RPC_E_CHANGED_MODE), CoGetApartmentType, CoInitializeSecurity (once), CoSetProxyBlanket, CoCreateGuid (v4),
        // StringFromGUID2 / StringFromCLSID / StringFromIID, CLSIDFromString / IIDFromString, CoCreateInstance (factories per
        // CLSID) and CoWaitForMultipleHandles. AoMRT_s.exe asks CoCreateInstance for CLSID_WbemLocator
        // {4590F811-1D3A-11D0-891F-00AA004B2E24} / IID_IWbemLocator {DC12A687-737F-11CF-884D-00AA004B2E24} (context 0x1): it gets
        // REGDB_E_CLASSNOTREG and goes on. WinMain starts five more workers (0x1425ea460, 0x103c..0x104c). New stop:
        // UnsupportedImport steam_api64.dll!SteamAPI_RestartAppIfNecessary, called from 0x1403ddeef (return 0x1403ddef5), inside
        // WinMain. 917,797,860 steps in all, 1,438 #UD (all NtContinue), 215,586 imports dispatched, 21,751 heap blocks,
        // 18 threads + main, _initterm 7112/7112.
        // Lote 40: steam_api64.dll is adapted over the real macky::steam_bridge (x64_shims_steam_api.cpp; test_x64_steam_api): all 12
        // imports (RestartAppIfNecessary, SteamInternal_SteamAPI_Init / ContextInit / CreateInterface / FindOrCreateUserInterface,
        // GetHSteamUser, Shutdown, RunCallbacks, Register/UnregisterCallback, Register/UnregisterCallResult) plus SteamAPI_Init.
        // Nothing is faked: here the launcher is inert (ctest never opens Steam) so RestartAppIfNecessary answers false (could
        // not relaunch) and the game goes on to SteamInternal_SteamAPI_Init, which asks the real steamclient.dylib. With Steam
        // closed on the Mac the bridge reports its honest failure and AoM carries on (a run with Steam open and a license for
        // AppID 1934680 connects for real). Both runs end at the same new stop: UnsupportedImport msvcp140.dll!_Thrd_detach,
        // called from 0x1425ea31f (return 0x1425ea325), inside WinMain on the main thread. 917,814,227 steps in all, 1,438 #UD
        // (all NtContinue), 215,597 imports dispatched, 21,752 heap blocks, 19 threads + main (0x1050 is new), _initterm 7112/7112.
        // Lote 41: the msvcp140 xthreads family is implemented (x64_shims_crt.cpp; section 5b of the
        // x64 guest tests): _Thrd_detach / _Thrd_join take the 16-byte _Thrd_t BY POINTER (x64 ABI, { HANDLE, unsigned id }) and
        // close its handle like CloseHandle, _Xtime_get_ticks, _Cnd_register/unregister/do_broadcast_at_thread_exit. AoMRT_s.exe
        // imports _Thrd_detach, _Thrd_join, _Thrd_id, _Thrd_hardware_concurrency, _Thrd_yield, _Mtx_*, _Cnd_* and
        // _Cnd_do_broadcast_at_thread_exit. WinMain goes on after the Steam failure: it detaches a worker, tears the window
        // down (UnregisterClassW), joins workers, runs the thread-exit broadcast, destroys the MiniDmpSender and calls
        // quick_exit. New stop: ExitRequested (the guest asked to end the process) at rip 0x140123aeb. about 917.9M steps in all (917,925,829-913 between runs),
        // 1,438 #UD (all NtContinue), 7112/7112 _initterm, 19 threads + main (0x1054 is the newest).
        // Lote 42: the typed steam_api64 proxy (x64_steam_api_methods.inc, generated from the SDK headers) marshals the three
        // interfaces AoM asks for right after SteamInternal_SteamAPI_Init: SteamUtils010::GetAppID (vtable slot 9, ISteamUtils),
        // SteamClient021::SetWarningMessageHook (slot 22; the guest hook is forwarded through a host thunk) and
        // SteamUser023::GetSteamID (slot 2; MSVC returns the CSteamID class through a hidden pointer in rdx, Itanium returns
        // it in x0, which used to be handed to the guest as a pointer: the old 0xC0000005). Steam open with a license (the
        // game's AppID in the environment: SteamAppId=1934680) and ctest without it end in different places:
        //  - Steam reachable: WinMain goes on and stops at UnsupportedImport kernel32 SetCurrentDirectoryW (from 0x140158857,
        //    return 0x14015885d), 914,333,691 steps, 22 threads + main (0x1054 and 0x1058 are created, 0x1050 finished).
        //  - Steam closed / no AppID: SteamInternal_SteamAPI_Init fails honestly and the game quick_exit(-1)s at 0x140123aeb.
        // Lote 43: SetCurrentDirectoryW / SetCurrentDirectoryA are implemented (x64_shims_crt.cpp, next to GetCurrentDirectory;
        // test TestCurrentDirectory): the path is resolved through GuestPathMap and, if it is a directory, becomes the
        // directory GetCurrentDirectory reports and the base of every relative name. AoMRT_s.exe passes its own install
        // folder ("c:\program files (x86)\steam\steamapps\common\age of mythology retold\", lower-cased, trailing backslash),
        // so the current directory stays the same folder it started in. With Steam reachable the new stop is
        // UnsupportedImport api-ms-win-crt-filesystem-l1-1-0.dll!_wsplitpath, called from 0x1425a6f0c (return 0x1425a6f12),
        // right after GetModuleFileNameW, 914,334,335 steps, 22 threads + main, _initterm 7112/7112.
        // Lote 44: api-ms-win-crt-filesystem-l1-1-0 is implemented (x64_shims_crt_fs.cpp; test_x64_crt_fs): AoMRT_s.exe imports 23
        // entries (_wsplitpath, _wsplitpath_s, _wfullpath, _wstat64, _wstat64i32, _stat64, _stat64i32, _fstat64, _fstat64i32,
        // _waccess, _waccess_s, _access, _wmkdir, _wrmdir, _wchdir, _wunlink, _unlink, _wremove, remove, _wrename, rename,
        // _chdrive, _lock_file / _unlock_file). _wsplitpath returns to 0x1425a6f12 and WinMain goes on through
        // SHGetKnownFolderPath and CoTaskMemFree. With Steam reachable the new stop is UnsupportedImport
        // api-ms-win-core-file-l1-1-0.dll!GetFileAttributesExW, called from 0x14370d1ab (return 0x14370d1b1), 914,338,271 steps.
        // Lote 45: api-ms-win-core-file-l1-1-0 / l1-2-x / l2-1-0 are implemented (x64_shims_crt.cpp "api-ms-win-core-file" block,
        // helpers in x64_files.cpp; test_x64_core_file): GetFileAttributesEx, FindFirstFile[Ex] / FindNextFile / FindClose,
        // GetFileInformationByHandle[Ex], Get/SetFileTime, GetFileType, GetFinalPathNameByHandle, WriteFile, FlushFileBuffers,
        // SetEndOfFile, SetFileInformationByHandle, Lock/UnlockFile[Ex], SetFileAttributes, GetFullPathName, GetTempPath,
        // GetTempFileName, GetDiskFreeSpace[Ex], GetLogicalDrives; CreateFile may now create / write inside writable_prefixes.
        // After SHGetKnownFolderPath AoM asks GetFileAttributesExW for C:\Users\macky\Games\ (the Saved Games / Games known
        // folder), then walks C:\ -> C:\Users -> C:\Users\macky creating (CreateDirectoryW) Games\Age of Mythology Retold
        // {temp, temp\Logs, temp\RLink, temp\shader_caches\dx12\{shader_cache_meta, _PDB, _ASM, _primary}}, and opens
        // temp\Logs\MythSessionData.txt and MythLog.txt for writing. The test maps C:\Users to a scratch folder (removed at the
        // end) with only C:\Users\macky writable: the install folder and the real home are never written (asserted below).
        // The new stop is UnsupportedImport api-ms-win-core-sysinfo-l1-1-0.dll!GlobalMemoryStatusEx, called from 0x1403a0c72
        // (return 0x1403a0c78), 918,879,639 steps, 22 threads + main, _initterm 7112/7112, 0 crashes.
        // Lote 46: api-ms-win-core-sysinfo-l1-1/2 is complete (x64_shims_sysinfo.cpp; test TestMemoryStatus). AoMRT_s.exe imports 14
        // entries (GetSystemDirectoryW/A, GetLogicalProcessorInformation, GlobalMemoryStatusEx, GetSystemInfo, GetNativeSystemInfo,
        // GetLocalTime, GetSystemTime, GetSystemTimeAsFileTime, GetVersionExA/W, GetComputerNameExW, GetTickCount64,
        // GetPhysicallyInstalledSystemMemory); only GlobalMemoryStatusEx and GetPhysicallyInstalledSystemMemory were missing, plus
        // the legacy GlobalMemoryStatus. They report the Mac's real memory (hw.memsize, host_statistics64, vm.swapusage).
        // With Steam reachable the main thread goes on (OutputDebugStringA, SetFilePointer). Lote 47: PEB.ProcessHeap / ProcessHeaps now
        // point at a valid _HEAP header (Flags = HEAP_GROWABLE, ForceFlags = 0; see TestProcessHeapHeader), so the anti-tamper scanner
        // thread 0x1028 (start 0x143753c44) passes the HEAP.Flags debugger probe at 0x14380e215 and the new stop is a Syscall stop:
        // NtGetContextThread (0xd, no handler) on that thread, ~934.27M steps, 22 threads + main, 1475 #UD, 396 NtCreateFile.
        // Lote 48: NtGetContextThread / NtSetContextThread / GetThreadContext / SetThreadContext are implemented (x64_exceptions.cpp
        // X64GetThreadContext / X64SetThreadContext; test TestThreadContext). Thread 0x1028 asks NtGetContextThread(-2, CONTEXT with
        // ContextFlags 0x100010 = CONTEXT_DEBUG_REGISTERS) once, gets Dr0-Dr3/Dr6/Dr7 = 0, and calls NtSetContextThread(-2, same
        // flags) once. It then runs ~31M steps and calls a NULL pointer (call 0, [rsp] = 0x14384adc0, rcx = 0x143843300): the new
        // stop is UnhandledException 0xC0000005 at rip 0 on thread 0x1028, ~995.9M steps, 22 threads + main, 15,560 #UD (the
        // scanner decrypts far more functions), 396 NtCreateFile. Lote 49: that NULL was user32!EnumWindows: the wrapper at 0x1438c439c
        // (called from 0x14384adbb with the callback 0x143843300 and a context on the stack) walks PEB.Ldr InLoadOrder and every
        // export directory for the FNV-1a hash (64-bit arithmetic, basis 0x811c9dc5, prime 0x1000193, lower-cased name)
        // 0xd2be6263b1398dbd = "enumwindows", caches the result and tail-jumps to it. The image holds ~80 such wrappers, one per API
        // (alphabetical, 0x1438c33a8..0x1438caa63). user32 now exports EnumWindows / EnumChildWindows / EnumThreadWindows and
        // GetClassNameA/W, published lazily at the first EnumDisplayMonitors with the rest of the window family, and implements them
        // (x64_shims_user32_windows.cpp; test TestWindowEnumeration). The callback walks Progman (GetWindowThreadProcessId,
        // IsWindowVisible, GetWindowRect, GetWindowTextW, NtOpenProcess, GetFileVersionInfoSizeW) and then reads GetWindowLongPtrA(0x10020,
        // GWL_STYLE) (hash 0x40d99f84f85ef56c, also published, together with GetLayeredWindowAttributes 0x066adc4512ee3090). The new
        // stop is a Syscall stop on thread 0x1028: NtQuerySystemInformation class 16 (SystemHandleInformation) is not modelled, at
        // ~1,008.19M steps, 20 threads, 15,615 #UD, 396 NtCreateFile. Next: the handle table the scanner walks (it reads it to look for
        // handles to this process).
        // Lote 50: NtQuerySystemInformation class 16 (SystemHandleInformation, 24-byte entries) and 64 (SystemExtendedHandleInformation,
        // 40-byte entries) list the guest's own kernel objects (events, mutants, semaphores, threads, sections, files, tokens, process,
        // directories, power requests) and open registry keys with PID, handle value, NT type index and HANDLE_FLAG_* as OBJ_* attributes
        // (TestSystemHandleInformation). Thread 0x1028 walks the table and goes on (blocked on event 0x170 after ~93M steps); the new
        // stop is the MAIN thread: UnhandledException 0xC0000005 at rip 0x1425b3dc7 (image) after ~1,201.85M steps, 21 threads,
        // 53,676 #UD (0xC000001D) delivered, 556 NtCreateFile, 7112/7112 _initterm. Next: what 0x1425b3dc7 dereferences.
        // Lote 51: the 0xC0000005 at 0x1425b3dc7 (mov [rax-0x18], esi in the string reader at 0x1425b3cb0) was a NULL from VirtualAlloc:
        // the game's allocator (0x14300401c) reserves ~4 GiB of big blocks (up to 1.5 GiB each) it never frees and the 4 GiB arena ran out,
        // so a 64 KiB commit failed, 0x1425af750 returned NULL, +0x18, write at [0]. The arena is now 64 GiB, backed lazily (a big
        // reserve or release swaps host pages for fresh ones instead of writing zeros; TestVirtualAllocBeyondFourGiB). The main thread then
        // registers its window class (gdi32 GetStockObject(BLACK_BRUSH), LoadIconW, LoadCursorW, RegisterClassExW) and loads a bitmap:
        // GetDC, CreatePalette, SelectPalette, RealizePalette (gdi32 stock objects and palettes, TestGdiStockObjectsAndPalettes in
        // test_x64_user32_windows). New stop: UnsupportedImport gdi32.dll!CreateDIBitmap, called from 0x1425ee9c1 (returns to 0x1425ee9c7) on the
        // MAIN thread after ~1,309.4M steps, 21 threads, 556 NtCreateFile. Next: a GDI bitmap model (CreateDIBitmap, CreateCompatibleDC,
        // SelectObject, GetObject, DeleteDC, ...).
        // Lote 52: gdi32 is a real object / DC registry now (x64_shims_gdi32.cpp; TestGdiBitmapsAndDcs in test_x64_user32_windows):
        // bitmaps, DIB sections (pixels in the guest heap, *ppvBits), memory DCs, SelectObject / GetObject / DeleteObject, GetDIBits,
        // SetDIBits, BitBlt / StretchBlt / PatBlt with ROP3, GetDeviceCaps, text state and approximate font metrics. CreateDIBitmap
        // (0x1425ee9c1) returns a bitmap; the main thread ReleaseDC's, InvalidateRect's and calls ShowWindow on its window
        // (CreateWindowExW of "MythRetold", hwnd 0x30010, was reached) and the WndProc, inside that guest call, asks
        // imm32.dll!ImmGetDefaultIMEWnd (called from 0x1401553d5, returns to 0x1401553db). New stop: UnsupportedImport
        // imm32.dll!ImmGetDefaultIMEWnd after ~1,309.41M steps, 21 threads, 72,709 #UD, 556 NtCreateFile, 7112/7112 _initterm.
        // Next: the imm32 family (ImmGetDefaultIMEWnd, ImmAssociateContext, ...) for the IME window of the top-level window.
        // Lote 53: imm32 is a module of its own now (x64_shims_imm32.cpp; test_x64_imm32): per-thread default input context, the
        // per-window association (ImmAssociateContext(hwnd, NULL) turns the IME off and gives the previous HIMC back), open /
        // conversion status, composition / candidate windows and the "US layout, no IME" answers. The game's WndProc (ShowWindow) goes
        // through ImmGetDefaultIMEWnd, ImmGetContext, ImmAssociateContext, ImmReleaseContext, ImmIsIME and the start-up
        // ImmDisableTextFrameService (resolved by name, not in the IAT; ImmLockIMC / ImmLockIMCC / Unlock* are also strings of the
        // exe). New stop: UnsupportedImport api-ms-win-crt-string-l1-1-0.dll!strtok, called from 0x142585889 (returns to 0x14258588f)
        // after ~1,309.49M steps, 21 threads, 72,709 #UD, 556 NtCreateFile, 7112/7112 _initterm. Next: ucrt strtok (and the
        // string-tokenizing family: strtok_s, wcstok, ...).
        // Lote 54: the string imports of the exe that were missing are in (x64_shims_crt.cpp): strtok / strtok_s / wcstok / _wcstok /
        // wcstok_s (continuation per guest thread, in X64 shim state keyed by the guest thread id; wcstok is the exported two-argument
        // form), wcsspn, wcspbrk, strcoll, wcscoll (TestStrtokFamily, TestSpnPbrkColl, TestStrtokPerThread in test_x64_hybrid). The main
        // thread goes on through strtok, atof, GetComputerNameW, ___lc_codepage_func, AreFileApisANSI, iswalpha / isspace / isalpha /
        // isalnum / toupper and a long towlower loop (0x140852a7c), RtlSizeHeap, GetModuleHandleExW, and then EnterCriticalSection
        // (0x1430058ac) / LeaveCriticalSection (0x143005bbd). New stop: UnhandledException 0xC0000005 at rip 0 (a CALL through a NULL
        // pointer) on the MAIN thread after ~1,449.7M steps, 21 threads, 91,843 #UD (0xC000001D) delivered, 636 NtCreateFile,
        // 7112/7112 _initterm. Next: find the caller of NULL (return address on the main stack) - a missing dynamic export / COM vtable slot.
        // Lote 55: the AV at rip 0 was a miss of the anti-tamper's name-hash walk, again. The main thread, in the function at
        // 0x1437ec960, calls the wrapper 0x1438c4ed0 (from 0x1437ec9c7, returning to 0x1437ec9cc) which resolves kernel32!GetConsoleWindow
        // (FNV-1a, 64-bit state, seed 0x811c9dc5, prime 0x1000193, lowercased: 0xb7e62d30110fc1b0) over the loader's export tables,
        // caches the miss as 0 at 0x1453fe8f0 and tail-jumps to it (`jmp r8`, rip 0, [rsp] = 0x1437ec9cc). The console family is in
        // (x64_shims_console.cpp, test_x64_console): the process is a GUI one without a console, so GetConsoleWindow gives NULL (the
        // caller then takes its no-console branch) and the calls that need a console fail with ERROR_INVALID_HANDLE. Published at the
        // first EnumDisplayMonitors with SetConsoleCtrlHandler (x64_shims_monitor_handle.cpp), so the startup export tables and the
        // AomClockFlag budget do not change. New state: no wall within the 1.5G budget: StepLimit at 1,500,000,000 steps, the main thread
        // (0x1004) in a tight loop at 0x14378d3ed..0x14378d3fb (an anti-tamper scan), 21 threads, 102,242 #UD, 636 NtCreateFile,
        // 7112/7112 _initterm. With MACKY_X64_AOM_STEPS=4000000000 it is still running (22 threads, 542,101 #UD, 1,676 NtCreateFile,
        // main thread in the 0x140165c10..0x140165c3f loop): the next wall is beyond 4G steps. Next: raise the budget (or native mode,
        // MACKY_X64_NATIVE) and find where the main thread leaves the scan loops.
        const bool steam_connected = steam_up;
        assert(called("SteamAPI_RestartAppIfNecessary") && called("SteamInternal_SteamAPI_Init"));
        if (steam_connected) {
            assert(r.reason == X64StopReason::StepLimit && r.steps == 1500000000ull && r.rip != 0);
            assert(called("GetConsoleWindow") && !called("GetConsoleMode")); // NULL answer: the caller's no-console branch
            assert(called("strtok") && called("atof") && called("GetComputerNameW") && called("AreFileApisANSI") && called("iswalpha") &&
                   called("isspace") && called("isalpha") && called("isalnum") && called("toupper"));
            assert(called("ImmGetDefaultIMEWnd") && called("ImmGetContext") && called("ImmAssociateContext") && called("ImmDisableTextFrameService"));
            assert(called("GetStockObject") && called("CreatePalette") && called("GetDC") && called("SelectPalette") && called("RealizePalette"));
            assert(called("CreateDIBitmap") && called("ReleaseDC") && called("InvalidateRect") && called("CreateWindowExW") && called("ShowWindow"));
            assert(called("LoadIconW") && called("LoadCursorW") && called("RegisterClassExW") && called("GlobalReAlloc"));
            // Lote 49: the window scanner's EnumWindows -> callback path ran on thread 0x1028.
            assert(called("EnumWindows") && called("GetWindowTextW") && called("GetWindowRect") && called("GetWindowLongPtrA"));
            assert(called("GlobalMemoryStatusEx") && called("OutputDebugStringA") && called("SetFilePointer") && called("_localtime64") && called("asctime"));
            assert(called("GetFileAttributesExW") && called("CreateDirectoryW") && called("CreateFileW"));
            {   // the profile was built under the scratch folder; the install folder got nothing
                namespace fs = std::filesystem;
                const fs::path logs = fs::path(profile.dir) / "Users" / "macky" / "Games" / "Age of Mythology Retold" / "temp" / "Logs";
                assert(fs::is_directory(logs) && fs::exists(logs / "MythSessionData.txt"));
                assert(fs::is_directory(logs.parent_path() / "shader_caches" / "dx12" / "shader_cache_primary"));
                for (const char* f : {"MythSessionData.txt", "MythLog.txt", "Games", "temp"})
                    assert(!fs::exists(fs::path(path).parent_path() / f));
            }
            assert(called("_wsplitpath") && called("SHGetKnownFolderPath") && called("CoTaskMemFree"));
            assert(called("SetCurrentDirectoryW") && called("GetModuleFileNameW"));
            assert(called("SteamInternal_ContextInit") && called("SteamInternal_FindOrCreateUserInterface") && called("SteamInternal_CreateInterface"));
            assert(called("macky_steam_proxy_slot_009") && called("macky_steam_proxy_slot_022") && called("macky_steam_proxy_slot_002"));
            assert(called("_Thrd_detach"));
        } else {
            // Without Steam, older builds quick_exit(-1) after SteamInternal_SteamAPI_Init; newer builds
            // proceed into concrt140.dll!??0_Timer (which is only loaded as a guest DLL when running the
            // full game). Accept either clean stop once _initterm and Steam init have been reached.
            if (r.reason == X64StopReason::ExitRequested) {
                assert(r.exit_code == 0xFFFFFFFFull);
                assert(called("_Thrd_detach") && called("_Thrd_join") && called("_Cnd_do_broadcast_at_thread_exit") && called("quick_exit"));
            } else {
                assert(r.reason == X64StopReason::UnsupportedImport &&
                       r.import_dll == "concrt140.dll");
            }
        }
        assert(called("CoInitializeEx") && called("CoInitializeSecurity") && called("CoCreateInstance"));
        assert(called("#8") || called("VariantInit"));
        assert(called("timeBeginPeriod") && called("SetThreadPriority") && called("SetThreadDescription"));
        assert(called("??0MiniDmpSender@@QEAA@PEB_W000K@Z") && called("?setFlags@MiniDmpSender@@QEAA_NK@Z") &&
               called("?setGuardByteBufferSize@MiniDmpSender@@QEAAHH@Z") && called("?setDefaultUserName@MiniDmpSender@@QEAAXPEB_W@Z") &&
               called("?setDefaultUserEmail@MiniDmpSender@@QEAAXPEB_W@Z") && called("?setDefaultUserDescription@MiniDmpSender@@QEAAXPEB_W@Z"));
        assert(called("RtlGetVersion") && called("GetModuleFileNameW") && called("GetComputerNameExW"));
        assert(called("CreateFileA") && called("GetStartupInfoW") && called("_get_narrow_winmain_command_line") && called("GetModuleHandleW"));
        assert(called("CommandLineToArgvW"));
        assert(called("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z") && called("??0_Lockit@std@@QEAA@H@Z") && called("??1_Lockit@std@@QEAA@XZ") &&
               called("?_Incref@facet@locale@std@@UEAAXXZ")); // implemented (x64_shims_msvcp140_locale.cpp)
        assert(called("?_Random_device@std@@YAIXZ")); // implemented (x64_random.cpp), called from 0x140047324
        assert(called("PowerCreateRequest") && called("PowerSetRequest") && !called("PowerClearRequest") && !called("SetThreadExecutionState"));
        assert(called("DeleteFileW")); // implemented (x64_files.cpp): the anti-tamper only probes it with empty names (ERROR_PATH_NOT_FOUND)
        assert(called("EnumDisplayDevicesW"));
        assert(!called("ReadProcessMemory")); // only its first 16 bytes are read, never called
        assert(called("CreateTimerQueue") && called("CreateTimerQueueTimer") && called("ImageNtHeader"));
        assert(called("MultiByteToWideChar"));
        assert(called("NtQuerySystemInformation"));
        assert(called("SetHandleInformation"));
        assert(called("LdrRegisterDllNotification") && !called("LdrUnregisterDllNotification"));
        assert(called("BaseGetNamedObjectDirectory") && called("NtCreateMutant"));
        assert(called("mbstowcs_s"));
        assert(called("GetShellWindow") && called("GetWindowThreadProcessId"));
        assert(called("NtSetInformationProcess") && called("EnumDisplayMonitors") && called("SetConsoleCtrlHandler"));
        assert(called("OpenProcessToken") && !called("GetTokenInformation"));
        assert(called("OpenEventW") && called("CreateEventW") && called("OpenFileMappingW") && called("CreateFileMappingW"));
        assert(called("LookupPrivilegeValueW") && called("AdjustTokenPrivileges"));
        assert(called("NtOpenProcess"));
        assert(stats.current_initializer == 0x1401015a0);
        assert(stats.initterm_done == 7112 && stats.initterm_total == 7112);
        assert(r.steps > 910000000ull && r.steps <= 1500000000ull); // every thread (Lote 55: the budget itself ends the run)
        // The CRT locale calls the game made: _create_locale("C") from 0x14010800d, and the thread-locale setup.
        assert(called("_create_locale") && called("_configthreadlocale") && called("LdrLoadDll"));
        assert(called("GetLogicalProcessorInformation"));
        assert(called("GetAdaptersInfo") && called("inet_addr") && called("SendARP"));
        assert(called("_wcsupr_s") && called("GetLastError"));
        assert(called("NtFsControlFile") && called("NtDeviceIoControlFile") && called("LoadLibraryW"));
        assert(called("FindFirstVolumeW") && called("GetUserNameW") && called("GetComputerNameExW"));
        // Threads: the main thread's own path is 448,370,316 steps; the four secondary threads add theirs (448,833,927 in
        // all, 280 #UD). The two workers (0x1425ea460) wait for work on their events (228 and 156 steps); the anti-tamper
        // threads poll and reset events, then wait: 0x1437ba798 on event 0x124 (216,643 steps), 0x1437b6740 on 0x120
        // (246,605 steps).
        const auto threads = ex.Threads();
        std::printf("[x64_hybrid]   virtual clock at the stop: %llu us\n", static_cast<unsigned long long>(ex.VirtualNow()));
        assert(threads.size() == (steam_connected ? 23u : 21u)); /* Lote 50: 0x105c (start 0x14388fc74) */ // Lote 41: a seventh worker (0x1054) after _Thrd_detach. Lote 40: a sixth worker (0x1050, start 0x1425ea460) after SteamInternal_SteamAPI_Init. Lote 39: five more workers (0x103c..0x104c, start 0x1425ea460) after CoInitializeEx. (Lote 30: 0x102c is joined by 0x1030, 0x1034 and 0x1038, all start 0x143720914 with params 0..3, each waiting on its own event) // the timer queue's worker (0x1024, halted in its callback) + main + 2 workers + 2 anti-tamper threads + 3 created by the anti-tamper (0x1018, 0x101c, 0x1020) + 0x1028 (start 0x143753c44, param 0x1453f4660, created once EnumDisplayDevicesW returns; waits on event 0x170)
        assert(threads[0]->steps > 835000000ull && threads[0]->steps <= r.steps);
        if (!steam_connected) for (size_t i = 1; i + 1 < threads.size(); ++i) assert(threads[i]->state == ((i == 10 || (i >= 14 && i <= 18)) ? macky::X64Thread::State::Finished : i == 9 ? macky::X64Thread::State::Runnable : macky::X64Thread::State::Blocked)); // Lote 33: 0x102c has finished; Lote 34: 0x1028 is runnable (past _initterm it no longer waits on 0x170)
        assert(threads[9]->id == 0x1028 && threads[9]->start == 0x143753c44ull);
        assert(threads[10]->id == 0x102c && threads[10]->start == 0x143720914ull && threads[10]->state == macky::X64Thread::State::Finished);
        assert(threads[13]->id == 0x1038 && threads[13]->start == 0x143720914ull && threads[13]->param == 3);
        assert(threads[8]->id == 0x1024 && threads[8]->state == macky::X64Thread::State::Blocked); // the timer queue's worker, back to waiting
        assert(threads[7]->id == 0x1020 && threads[7]->wait_what.find("0x138") != std::string::npos); // the window scanner waits on its event
        assert(threads[6]->id == 0x101c && threads[6]->start == 0x1438646a8ull && threads[7]->start == 0x14385c928ull);
        assert(threads[6]->wait_what.find("DBWIN_DATA_READY") != std::string::npos); // the debug-monitor thread waits on its events
        assert(called("GetFileVersionInfoSizeW") && !called("GetFileVersionInfoW") && !called("VerQueryValueW"));
        assert(threads[1]->steps == 228 && threads[2]->steps == 156 && threads[3]->steps >= 216000 && threads[4]->steps >= 246000);
        assert((threads[3]->wait_what.find("0x124") != std::string::npos || (steam_connected && threads[3]->wait_what.find("0x138") != std::string::npos)) && /* Lote 51: with Steam the main thread runs ~110M steps further (bitmap loader) and 0x1010 waits on 0x138 as well; */ /* Lote 34: 0x1010 waits on its own event 0x124 again (it shared 0x138 with the window scanner in Lote 30); Lote 49: with Steam reachable the scanner's EnumWindows pass runs on and 0x1010 is back on 0x138 */ threads[4]->wait_what.find("0x120") != std::string::npos &&
               threads[5]->wait_what.find("NtWaitForMultipleObjects") != std::string::npos);
    }
}


// kernel32!SetConsoleCtrlHandler: no console, but a handler list with Windows' return codes. (Its export from the synthetic
// kernel32 / kernelbase, published by the first EnumDisplayMonitors, is checked in test_x64_monitor_handle.)
void TestConsoleCtrlHandler() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args) & 0xFFFFFFFFull;
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    const uint64_t h1 = 0x14372131c, h2 = 0x143721400;

    assert(call("SetConsoleCtrlHandler", {h1, 1}) == 1 && last_error() == 0);   // add
    assert(call("SetConsoleCtrlHandler", {h1, 1}) == 1);                        // adding twice is accepted
    assert(call("SetConsoleCtrlHandler", {h2, 0}) == 0 && last_error() == 87);  // remove: never added
    assert(call("SetConsoleCtrlHandler", {h1, 0}) == 1 && last_error() == 0);   // remove: added
    assert(call("SetConsoleCtrlHandler", {h1, 0}) == 0 && last_error() == 87);  // ... and only once
    assert(call("SetConsoleCtrlHandler", {0, 1}) == 1 && last_error() == 0);    // NULL, TRUE: ignore Ctrl+C
    assert(call("SetConsoleCtrlHandler", {0, 0}) == 1);                         // NULL, FALSE: restore

    std::cout << "[x64_hybrid] SetConsoleCtrlHandler: add / remove / NULL OK" << std::endl;
}

// kernel32!ReadProcessMemory / WriteProcessMemory, called from the guest: the current process only (pseudo handle or an opened
// Process object), copies up to the first bad byte and reports ERROR_PARTIAL_COPY with the count stored. (Their export from
// the synthetic kernel32 / kernelbase, published by the first EnumDisplayMonitors, is checked in test_x64_monitor_handle.)
void TestProcessMemory() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c); // 0x10000..0x12000 mapped: kCode page, kData page, nothing after
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args) & 0xFFFFFFFFull;
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    const uint64_t self = ~0ull, src = kData + 0x100, dst = kData + 0x400, count_p = kData + 0x800;
    uint8_t pattern[32];
    for (int i = 0; i < 32; ++i) pattern[i] = static_cast<uint8_t>(0xA0 + i);
    assert(ex.WriteMem(src, pattern, sizeof(pattern)));

    // Full copy, count stored; the count pointer is optional.
    assert(ex.WriteU64(count_p, 0xFFFF));
    assert(call("ReadProcessMemory", {self, src, dst, 32, count_p}) == 1);
    uint8_t got[32] = {};
    assert(ex.ReadMem(dst, got, 32) && std::memcmp(got, pattern, 32) == 0);
    uint64_t n = 0;
    assert(ex.ReadU64(count_p, n) && n == 32);
    assert(call("ReadProcessMemory", {self, src, dst + 0x100, 8, 0}) == 1);
    assert(call("ReadProcessMemory", {self, src, dst, 0, count_p}) == 1 && ex.ReadU64(count_p, n) && n == 0); // size 0 succeeds

    // The anti-tamper's case: the first 16 bytes of an "API function" (an import trampoline is readable code).
    const uint64_t fn = ex.AddImportTrampoline("kernel32.dll", "VirtualProtect");
    assert(call("ReadProcessMemory", {self, fn, dst, 16, count_p}) == 1 && ex.ReadU64(count_p, n) && n == 16);

    // Partial copy: 16 readable bytes, then the end of the mapping -> FALSE, ERROR_PARTIAL_COPY (299), count 16, bytes copied.
    assert(ex.WriteU64(count_p, 0));
    assert(call("ReadProcessMemory", {self, 0x12000 - 16, dst, 32, count_p}) == 0 && last_error() == 299);
    assert(ex.ReadU64(count_p, n) && n == 16);
    // Nothing readable at all (address 0): FALSE, 299, count 0, destination untouched.
    uint8_t before[16], after[16];
    assert(ex.ReadMem(dst + 0x200, before, 16));
    assert(call("ReadProcessMemory", {self, 0, dst + 0x200, 16, count_p}) == 0 && last_error() == 299);
    assert(ex.ReadU64(count_p, n) && n == 0 && ex.ReadMem(dst + 0x200, after, 16) && std::memcmp(before, after, 16) == 0);
    // Unwritable destination: ERROR_NOACCESS (998).
    assert(call("ReadProcessMemory", {self, src, 0x70000000, 8, count_p}) == 0 && last_error() == 998);

    // A handle that is not this process: ERROR_INVALID_HANDLE (6), nothing copied.
    assert(call("ReadProcessMemory", {0x7777, src, dst, 8, count_p}) == 0 && last_error() == 6);
    assert(call("WriteProcessMemory", {0x7777, dst, src, 8, count_p}) == 0 && last_error() == 6);
    // A Process object opened with OpenProcess(GetCurrentProcessId) is this process.
    const uint64_t proc = call("OpenProcess", {0x1F0FFF, 0, E::kGuestProcessId});
    assert(proc != 0);
    assert(call("ReadProcessMemory", {proc, src, dst + 0x300, 4, count_p}) == 1);
    // A closed handle is invalid again.
    assert(call("CloseHandle", {proc}) == 1);
    assert(call("ReadProcessMemory", {proc, src, dst, 4, count_p}) == 0 && last_error() == 6);

    // WriteProcessMemory: full copy; read-only protection is not an obstacle (Windows changes it for the copy).
    uint8_t patch[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    assert(ex.WriteMem(dst + 0x500, patch, 8));
    assert(call("WriteProcessMemory", {self, dst + 0x600, dst + 0x500, 8, count_p}) == 1);
    assert(ex.ReadMem(dst + 0x600, got, 8) && std::memcmp(got, patch, 8) == 0 && ex.ReadU64(count_p, n) && n == 8);
    assert(call("WriteProcessMemory", {self, dst + 0x610, dst + 0x500, 8, 0}) == 1);
    // Partial write at the end of the mapping, unreadable source, zero size.
    assert(call("WriteProcessMemory", {self, 0x12000 - 4, dst + 0x500, 8, count_p}) == 0 && last_error() == 299);
    assert(ex.ReadU64(count_p, n) && n == 4 && ex.ReadMem(0x12000 - 4, got, 4) && std::memcmp(got, patch, 4) == 0);
    assert(call("WriteProcessMemory", {self, dst, 0, 8, count_p}) == 0 && last_error() == 998);
    assert(call("WriteProcessMemory", {self, dst, src, 0, count_p}) == 1 && ex.ReadU64(count_p, n) && n == 0);

    std::cout << "[x64_hybrid] ReadProcessMemory / WriteProcessMemory: full, partial, handles OK" << std::endl;
}

// kernel32!PowerCreateRequest / PowerSetRequest / PowerClearRequest / SetThreadExecutionState (AoMRT_s.exe's initializer #2523
// at 0x14000cd70 creates a request with a REASON_CONTEXT).
void TestPowerRequest() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call64 = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) { return call64("kernel32.dll", fn, args) & 0xFFFFFFFFull; };
    auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    const uint64_t ctx = kData + 0x100, flags_p = kData + 0x200, kInvalid = ~0ull;
    auto make_ctx = [&](uint32_t version, uint32_t flags) { assert(ex.WriteU32(ctx, version) && ex.WriteU32(ctx + 4, flags)); };

    // Valid contexts: flags 0, 1 (simple string), 2 (detailed string); each makes its own handle (also via kernelbase).
    make_ctx(0, 1);
    const uint64_t h1 = call64("kernel32.dll", "PowerCreateRequest", {ctx});
    assert(h1 != 0 && h1 != kInvalid);
    make_ctx(0, 2);
    const uint64_t h2 = call64("kernelbase.dll", "PowerCreateRequest", {ctx});
    assert(h2 != 0 && h2 != kInvalid && h2 != h1);
    make_ctx(0, 0);
    const uint64_t h3 = call64("kernel32.dll", "PowerCreateRequest", {ctx});
    assert(h3 != 0 && h3 != kInvalid);
    // Invalid: NULL context, unreadable context, wrong version, unknown flags.
    assert(call64("kernel32.dll", "PowerCreateRequest", {0}) == kInvalid && last_error() == 87);
    assert(call64("kernel32.dll", "PowerCreateRequest", {0x70000000}) == kInvalid && last_error() == 87);
    make_ctx(1, 1);
    assert(call64("kernel32.dll", "PowerCreateRequest", {ctx}) == kInvalid && last_error() == 87);
    make_ctx(0, 3);
    assert(call64("kernel32.dll", "PowerCreateRequest", {ctx}) == kInvalid && last_error() == 87);

    // Counting per request type: set twice, clear twice, the third clear is ERROR_INVALID_PARAMETER.
    for (uint64_t t = 0; t < 4; ++t) {
        assert(call("PowerSetRequest", {h1, t}) == 1);
        assert(call("PowerSetRequest", {h1, t}) == 1);
        assert(call("PowerClearRequest", {h1, t}) == 1);
    }
    for (uint64_t t = 0; t < 4; ++t) {
        assert(call("PowerClearRequest", {h1, t}) == 1);
        assert(call("PowerClearRequest", {h1, t}) == 0 && last_error() == 87);
    }
    // Types are independent, and so are objects.
    assert(call("PowerSetRequest", {h1, 1}) == 1);
    assert(call("PowerClearRequest", {h1, 0}) == 0 && last_error() == 87);
    assert(call("PowerClearRequest", {h2, 1}) == 0 && last_error() == 87);
    assert(call("PowerClearRequest", {h1, 1}) == 1);
    // RequestType out of range (checked with a valid handle), invalid handles (NULL, unknown, another object kind).
    assert(call("PowerSetRequest", {h1, 4}) == 0 && last_error() == 87);
    assert(call("PowerSetRequest", {h1, 0xFFFFFFFF}) == 0 && last_error() == 87);
    assert(call("PowerClearRequest", {h1, 4}) == 0 && last_error() == 87);
    assert(call("PowerSetRequest", {0, 0}) == 0 && last_error() == 6);
    assert(call("PowerSetRequest", {0x7777, 0}) == 0 && last_error() == 6);
    assert(call("PowerClearRequest", {kInvalid, 0}) == 0 && last_error() == 6);
    const uint64_t ev = call64("kernel32.dll", "CreateEventW", {0, 1, 0, 0});
    assert(ev != 0 && call("PowerSetRequest", {ev, 0}) == 0 && last_error() == 6);
    assert(call("PowerClearRequest", {ev, 0}) == 0 && last_error() == 6);

    // The handle behaves as any handle: SetHandleInformation / GetHandleInformation, PROTECT_FROM_CLOSE, CloseHandle.
    assert(call("SetHandleInformation", {h2, 3, 3}) == 1);
    assert(call("GetHandleInformation", {h2, flags_p}) == 1);
    uint32_t fl = 0;
    assert(ex.ReadU32(flags_p, fl) && fl == 3);
    assert(call("CloseHandle", {h2}) == 0 && last_error() == 6); // protected
    assert(call("PowerSetRequest", {h2, 0}) == 1);
    assert(call("SetHandleInformation", {h2, 2, 0}) == 1);
    assert(call("CloseHandle", {h2}) == 1);
    // Closed: every operation is ERROR_INVALID_HANDLE, a second close too; the other objects are untouched.
    assert(call("PowerSetRequest", {h2, 0}) == 0 && last_error() == 6);
    assert(call("PowerClearRequest", {h2, 0}) == 0 && last_error() == 6);
    assert(call("CloseHandle", {h2}) == 0 && last_error() == 6);
    assert(call("PowerSetRequest", {h1, 0}) == 1 && call("CloseHandle", {h1}) == 1 && call("CloseHandle", {h3}) == 1);
    assert(call("PowerSetRequest", {h1, 0}) == 0 && last_error() == 6);

    // SetThreadExecutionState: the first call sees ES_CONTINUOUS; kept only with ES_CONTINUOUS; unknown bits are an error.
    constexpr uint64_t kCont = 0x80000000u;
    assert(call("SetThreadExecutionState", {kCont | 0x1 | 0x2}) == kCont);          // keeps SYSTEM | DISPLAY
    assert(call("SetThreadExecutionState", {0x1}) == (kCont | 0x3));                // one-shot: not kept
    assert(call("SetThreadExecutionState", {0}) == (kCont | 0x3));                  // 0 only reads the state
    assert(call("SetThreadExecutionState", {kCont | 0x4 | 0x40}) == (kCont | 0x3));
    assert(call("SetThreadExecutionState", {kCont}) == (kCont | 0x44));
    assert(call("SetThreadExecutionState", {kCont}) == kCont);
    assert(call("SetThreadExecutionState", {0x80}) == 0 && last_error() == 87);
    assert(call("SetThreadExecutionState", {kCont | 0x8}) == 0 && last_error() == 87);
    assert(call("SetThreadExecutionState", {0}) == kCont);                          // the failed calls changed nothing
    assert(call64("kernelbase.dll", "SetThreadExecutionState", {kCont | 0x2}) == kCont);

    std::cout << "[x64_hybrid] PowerCreateRequest / PowerSetRequest / PowerClearRequest / SetThreadExecutionState OK" << std::endl;
}

// ucrt!_seh_filter_exe / _seh_filter_dll (the CRT's last-level SEH filters): no signal handler installed -> EXCEPTION_CONTINUE_SEARCH.
void TestSehFilter() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    for (const char* fn : {"_seh_filter_exe", "_seh_filter_dll"}) {
        for (const char* dll : {"api-ms-win-crt-runtime-l1-1-0.dll", "ucrtbase.dll"}) {
            auto call = [&](std::initializer_list<uint64_t> args) {
                const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args) & 0xFFFFFFFFull;
                assert(!ex.GuestCallFailed());
                return r;
            };
            assert(call({0xC0000005, kData}) == 0);                     // access violation, SIGSEGV with SIG_DFL
            assert(call({0xC000008E, kData}) == 0);                     // float divide by zero (SIGFPE)
            assert(call({0xC000001D, kData}) == 0);                     // illegal instruction (SIGILL)
            assert(call({0xE06D7363, 0}) == 0);                         // a C++ exception, NULL pointers: still no filter
        }
    }
    // signal() keeps no table here, so it still reports SIG_DFL (0) as the previous handler and the filters stay at 0.
    assert((ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "signal"), {11, 0x14370f157}) & 0xFFFFFFFFull) == 0);
    assert((ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_exe"), {0xC0000005, kData}) & 0xFFFFFFFFull) == 0);
    std::cout << "[x64_hybrid] _seh_filter_exe / _seh_filter_dll: EXCEPTION_CONTINUE_SEARCH OK" << std::endl;
}

// kernel32!OpenEvent / OpenMutex / OpenSemaphore (A and W) and the paging-file mapping family (CreateFileMapping,
// OpenFileMapping, MapViewOfFile[Ex], UnmapViewOfFile), called from the guest. (Their export from the synthetic kernel32 /
// kernelbase, published by the first EnumDisplayMonitors, is checked in test_x64_monitor_handle.)
void TestOpenNamedObjectsAndMappings() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    uint64_t next = kData + 0x100;
    auto put_w = [&](const std::u16string& s) { const uint64_t va = next; next += 2 * s.size() + 16; assert(ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1))); return va; };
    auto put_a = [&](const std::string& s) { const uint64_t va = next; next += s.size() + 16; assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); return va; };
    const uint64_t kNone = 0;

    const uint64_t buf_ready = put_w(u"DBWIN_BUFFER_READY"), data_ready = put_w(u"DBWIN_DATA_READY"), buf = put_w(u"DBWIN_BUFFER");
    const uint64_t ev_a = put_a("Local\\evt_a"), mtx = put_w(u"Global\\mtx"), sem = put_w(u"sem_one");

    // ---- OpenEvent: what AoMRT_s.exe asks first; nothing exists, so ERROR_FILE_NOT_FOUND and a NULL handle ----
    assert(call("OpenEventW", {2, 0, buf_ready}) == 0 && last_error() == 2);
    assert(call("OpenEventA", {2, 0, ev_a}) == 0 && last_error() == 2);
    assert(call("OpenEventW", {2, 0, kNone}) == 0 && last_error() == 87);            // NULL name
    assert(call("OpenEventW", {2, 0, put_w(u"")}) == 0 && last_error() == 87);       // empty name
    assert(call("OpenMutexW", {0x1F0001, 0, mtx}) == 0 && last_error() == 2);
    assert(call("OpenSemaphoreW", {0x1F0003, 0, sem}) == 0 && last_error() == 2);

    // ---- the creator makes them (the anti-tamper's fallback), then Open* finds them ----
    const uint64_t ev = call("CreateEventW", {0, 0, 1, buf_ready});                  // auto-reset, signaled
    assert(ev != 0 && last_error() == 0);
    const uint64_t ev_other_name = call("CreateEventW", {0, 1, 0, data_ready});      // manual-reset, not signaled
    assert(ev_other_name != 0 && ev_other_name != ev);
    const uint64_t opened = call("OpenEventW", {2, 0, buf_ready});
    assert(opened != 0 && opened != ev && last_error() == 0);                        // a new handle to the same object
    assert(call("OpenEventW", {0x1F0003, 1, buf_ready}) != 0);
    assert(call("OpenEventA", {2, 0, put_a("DBWIN_BUFFER_READY")}) != 0);            // the ANSI form sees the same name
    assert(call("OpenEventW", {2, 0, put_w(u"Local\\DBWIN_BUFFER_READY")}) != 0);    // "Local\" is the session directory
    assert(call("OpenEventW", {2, 0, put_w(u"Global\\DBWIN_BUFFER_READY")}) == 0 && last_error() == 2); // another directory
    // Same object: signaled through the opened handle, consumed through the creator's (auto-reset). The creator's initial
    // state was signaled: one wait succeeds, the next times out; after SetEvent through the opened handle, it succeeds.
    assert(call("WaitForSingleObject", {ev, 0}) == 0);
    assert(call("WaitForSingleObject", {ev, 0}) == 0x102);
    assert(call("SetEvent", {opened}) == 1);
    assert(call("WaitForSingleObject", {ev, 0}) == 0);
    // A name another kind of object holds: ERROR_INVALID_HANDLE.
    assert(call("OpenMutexW", {0x1F0001, 0, buf_ready}) == 0 && last_error() == 6);
    assert(call("OpenSemaphoreW", {0x1F0003, 0, buf_ready}) == 0 && last_error() == 6);
    assert(call("OpenFileMappingW", {4, 0, buf_ready}) == 0 && last_error() == 6);
    // CloseHandle: every handle closes on its own, the object lives while one is open, the name goes with the last.
    assert(call("CloseHandle", {opened}) == 1);
    assert(call("CloseHandle", {opened}) == 0 && last_error() == 6);                 // already closed
    const uint64_t again = call("OpenEventW", {2, 0, buf_ready});
    assert(again != 0);
    assert(call("CloseHandle", {ev}) == 1);
    assert(call("OpenEventW", {2, 0, buf_ready}) != 0);                              // `again` keeps the name alive
    assert(call("CloseHandle", {again}) == 1);

    // ---- mutex and semaphore ----
    const uint64_t m = call("CreateMutexW", {0, 0, mtx});
    assert(m != 0);
    const uint64_t m2 = call("OpenMutexW", {0x1F0001, 0, mtx});
    assert(m2 != 0 && m2 != m);
    assert(call("OpenMutexA", {0x1F0001, 0, put_a("Global\\mtx")}) != 0);
    assert(call("OpenEventW", {2, 0, mtx}) == 0 && last_error() == 6);
    assert(call("WaitForSingleObject", {m2, 0}) == 0);                               // not owned: acquired through the opened handle
    assert(call("ReleaseMutex", {m}) == 1);                                          // the same object: this thread owns it
    const uint64_t s1 = call("CreateSemaphoreW", {0, 1, 3, sem});
    assert(s1 != 0);
    const uint64_t s2 = call("OpenSemaphoreW", {0x1F0003, 0, sem});
    assert(s2 != 0 && s2 != s1);
    assert(call("OpenSemaphoreA", {0x1F0003, 0, put_a("sem_one")}) != 0);
    assert(call("WaitForSingleObject", {s2, 0}) == 0);                               // the shared count (1) is consumed...
    assert(call("WaitForSingleObject", {s1, 0}) == 0x102);                           // ... for both handles

    // ---- file mappings ----
    const uint64_t kInvalid = ~0ull;
    const uint64_t map_name = buf;
    assert(call("OpenFileMappingW", {4, 0, map_name}) == 0 && last_error() == 2);    // the anti-tamper's first try
    assert(call("OpenFileMappingA", {4, 0, put_a("DBWIN_BUFFER")}) == 0 && last_error() == 2);
    assert(call("OpenFileMappingW", {4, 0, kNone}) == 0 && last_error() == 87);
    // CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, name)
    assert(call("CreateFileMappingW", {kInvalid, 0, 0x04, 0, 0, map_name}) == 0 && last_error() == 87); // size 0 and no file
    assert(call("CreateFileMappingW", {kInvalid, 0, 0x10 /* PAGE_EXECUTE */, 0, 4096, map_name}) == 0 && last_error() == 87);
    assert(call("CreateFileMappingW", {kInvalid, 0, 0x04 | 0x1000000 /* SEC_IMAGE-like */, 0, 4096, map_name}) == 0 && last_error() == 87);
    const uint64_t fm = call("CreateFileMappingW", {kInvalid, 0, 0x04, 0, 4096, map_name});
    assert(fm != 0 && fm != kInvalid && last_error() == 0);
    // The same name again: a new handle to the existing mapping, ERROR_ALREADY_EXISTS (the size of the first one stays).
    const uint64_t fm2 = call("CreateFileMappingW", {kInvalid, 0, 0x04, 0, 8192, map_name});
    assert(fm2 != 0 && fm2 != fm && last_error() == 183);
    const uint64_t fm_open = call("OpenFileMappingW", {4 /* FILE_MAP_READ */, 0, map_name});
    assert(fm_open != 0 && last_error() == 0);
    assert(call("CreateFileMappingA", {kInvalid, 0, 0x02, 0, 4096, put_a("anon_ro")}) != 0);
    assert(call("OpenFileMappingW", {2 /* FILE_MAP_WRITE */, 0, put_w(u"anon_ro")}) == 0 && last_error() == 5); // read-only mapping
    assert(call("OpenFileMappingA", {4, 0, put_a("anon_ro")}) != 0);
    assert(call("CreateFileMappingW", {kInvalid, 0, 0x04, 0, 4096, buf_ready}) == 0 && last_error() == 6); // an event's name
    assert(call("CreateEventW", {0, 0, 0, map_name}) == 0 && last_error() == 6);     // ... and the reverse
    // Unnamed mapping.
    const uint64_t anon = call("CreateFileMappingW", {kInvalid, 0, 0x04, 0, 4096, kNone});
    assert(anon != 0 && call("OpenFileMappingW", {4, 0, put_w(u"")}) == 0 && last_error() == 87);

    // MapViewOfFile: bytes written through a view are there for the next one (after UnmapViewOfFile).
    const uint64_t view = call("MapViewOfFile", {fm, 2 /* FILE_MAP_WRITE */, 0, 0, 0});
    assert(view != 0 && last_error() == 0);
    uint32_t v = 0;
    assert(ex.ReadU32(view, v) && v == 0);                                            // zero-filled
    assert(ex.WriteU32(view + 0x10, 0xCAFEBABEu));
    assert(call("UnmapViewOfFile", {view + 8}) == 0 && last_error() == 487);          // not a base address
    assert(call("UnmapViewOfFile", {view}) == 1 && last_error() == 0);
    assert(call("UnmapViewOfFile", {view}) == 0 && last_error() == 487);              // already unmapped
    const uint64_t view2 = call("MapViewOfFile", {fm_open, 4 /* FILE_MAP_READ */, 0, 0, 0}); // through the opened handle
    assert(view2 != 0 && ex.ReadU32(view2 + 0x10, v) && v == 0xCAFEBABEu);
    assert(call("UnmapViewOfFile", {view2}) == 1);
    assert(call("MapViewOfFile", {fm, 4, 0, 0, 8192}) == 0 && last_error() == 87);    // bigger than the mapping
    assert(call("MapViewOfFile", {0x4444, 4, 0, 0, 0}) == 0 && last_error() == 6);    // not a handle
    assert(call("MapViewOfFile", {ev_other_name, 4, 0, 0, 0}) == 0 && last_error() == 6); // not a mapping
    const uint64_t ro = call("OpenFileMappingA", {4, 0, put_a("anon_ro")});
    assert(call("MapViewOfFile", {ro, 2, 0, 0, 0}) == 0 && last_error() == 5);        // write view of a read-only mapping
    const uint64_t part = call("MapViewOfFileEx", {fm, 4, 0, 0, 0x20, 0});            // partial view, no base address
    assert(part != 0 && ex.ReadU32(part + 0x10, v) && v == 0xCAFEBABEu);
    assert(call("UnmapViewOfFile", {part}) == 1);
    // CloseHandle on every mapping handle; the name goes with the last one.
    assert(call("CloseHandle", {fm}) == 1 && call("CloseHandle", {fm2}) == 1);
    assert(call("OpenFileMappingW", {4, 0, map_name}) != 0);                           // fm_open still holds it
    assert(call("CloseHandle", {fm_open}) == 1);
    assert(call("CloseHandle", {anon}) == 1);

    std::cout << "[x64_hybrid] OpenEvent / OpenMutex / OpenSemaphore and file mappings OK" << std::endl;
}

// GetLogicalProcessorInformation[Ex] and the processor-count APIs, called from the guest, against a synthetic
// hybrid CPU (2 P cores sharing an L2 + 2 E cores sharing another, no SMT) and against the real host.
void TestCpuTopology() {
    using E = X64HybridExecutor;
    auto run = [](const macky::X64CpuTopology* synth) {
        E ex;
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        if (synth) macky::RegisterX64SysinfoShims(ex, *synth); // overrides the host reading
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
            return ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        };
        auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
        const uint64_t kLen = kData, kBuf = kData + 0x100;

        // Legacy: size query (NULL buffer), small buffer, full buffer.
        ex.WriteU32(kLen, 0);
        assert(call("GetLogicalProcessorInformation", {0, kLen}) == 0 && last_error() == 122);
        uint32_t need = 0;
        assert(ex.ReadU32(kLen, need) && need % 32 == 0 && need > 0);
        ex.WriteU32(kLen, 32);
        assert(call("GetLogicalProcessorInformation", {kBuf, kLen}) == 0 && last_error() == 122);
        uint32_t again = 0;
        assert(ex.ReadU32(kLen, again) && again == need);
        ex.WriteU32(kLen, need + 64);
        assert(call("GetLogicalProcessorInformation", {kBuf, kLen}) == 1);
        assert(ex.ReadU32(kLen, again) && again == need);
        uint32_t cores = 0, numa = 0, pkg = 0, l1 = 0, l2 = 0, smt = 0;
        uint64_t union_mask = 0, core_mask = 0;
        for (uint32_t o = 0; o < need; o += 32) {
            uint64_t mask = 0;
            uint32_t rel = 0;
            uint8_t lvl = 0, b16 = 0;
            ex.ReadU64(kBuf + o, mask);
            ex.ReadU32(kBuf + o + 8, rel);
            ex.ReadMem(kBuf + o + 16, &b16, 1);
            lvl = b16;
            if (rel == 0) { ++cores; smt += b16; core_mask |= mask; }
            else if (rel == 1) ++numa;
            else if (rel == 3) { ++pkg; union_mask = mask; }
            else if (rel == 2) { if (lvl == 1) ++l1; if (lvl == 2) ++l2; }
        }
        assert(numa == 1 && pkg == 1 && core_mask == union_mask && l1 == 2 * cores);

        // Ex: size per relationship, then walk by Size.
        uint32_t ex_need[5] = {};
        for (uint32_t rel : {0u, 1u, 2u, 3u, 4u}) {
            ex.WriteU32(kLen, 0);
            assert(call("GetLogicalProcessorInformationEx", {rel, 0, kLen}) == 0 && last_error() == 122);
            assert(ex.ReadU32(kLen, ex_need[rel]) && ex_need[rel] > 0);
        }
        assert(ex_need[0] == 48 * cores && ex_need[1] == 48 && ex_need[3] == 48 && ex_need[4] == 80);
        ex.WriteU32(kLen, 0);
        assert(call("GetLogicalProcessorInformationEx", {7777, kBuf, kLen}) == 0 && last_error() == 87);
        ex.WriteU32(kLen, ex_need[0] - 1);
        assert(call("GetLogicalProcessorInformationEx", {0, kBuf, kLen}) == 0 && last_error() == 122);
        ex.WriteU32(kLen, 0x3000);
        assert(call("GetLogicalProcessorInformationEx", {0xFFFF, kBuf, kLen}) == 1);
        uint32_t total = 0;
        assert(ex.ReadU32(kLen, total));
        uint32_t ex_cores = 0, ex_caches = 0, ex_groups = 0;
        uint8_t max_eff = 0, min_eff = 255;
        uint64_t ex_core_mask = 0;
        for (uint32_t o = 0; o < total;) {
            uint32_t rel = 0, size = 0;
            ex.ReadU32(kBuf + o, rel);
            ex.ReadU32(kBuf + o + 4, size);
            assert(size >= 48 && o + size <= total);
            if (rel == 0) {
                uint8_t eff = 0;
                uint64_t m = 0;
                ex.ReadMem(kBuf + o + 9, &eff, 1);
                ex.ReadU64(kBuf + o + 32, m);
                max_eff = std::max(max_eff, eff);
                min_eff = std::min(min_eff, eff);
                ex_core_mask |= m;
                ++ex_cores;
            } else if (rel == 2) ++ex_caches;
            else if (rel == 4) ++ex_groups;
            o += size;
        }
        assert(ex_cores == cores && ex_core_mask == core_mask && ex_groups == 1 && ex_caches == l1 + l2 + 0u);
        (void)smt;

        // Counts agree with the topology and with GetSystemInfo.
        const uint32_t lps = static_cast<uint32_t>(__builtin_popcountll(core_mask));
        assert(call("GetActiveProcessorCount", {0xFFFF}) == lps && call("GetMaximumProcessorCount", {0}) == lps);
        assert(call("GetActiveProcessorCount", {1}) == 0);
        assert(call("GetActiveProcessorGroupCount", {}) == 1);
        assert(call("GetNumaHighestNodeNumber", {kLen}) == 1);
        uint32_t hi = 9;
        assert(ex.ReadU32(kLen, hi) && hi == 0);
        assert(call("GetSystemInfo", {kBuf}) == call("GetSystemInfo", {kBuf}));
        uint32_t sys_n = 0;
        assert(ex.ReadU32(kBuf + 32, sys_n));
        return std::make_tuple(lps, cores, min_eff, max_eff, sys_n, l2);
    };

    macky::X64CpuTopology synth;
    synth.line_size = 128;
    synth.levels.push_back({2, 1, 192 * 1024, 128 * 1024, 16u << 20, 2, 0});
    synth.levels.push_back({2, 1, 128 * 1024, 64 * 1024, 4u << 20, 2, 0});
    auto [lps, cores, lo, hi, sys_n, l2] = run(&synth);
    (void)sys_n;
    assert(lps == 4 && cores == 4 && lo == 0 && hi == 1 && l2 == 2);

    // Real host: same logical count as GetSystemInfo (which uses sysconf).
    auto [hl, hc, hlo, hhi, hsys, hl2] = run(nullptr);
    std::printf("[x64_hybrid]   host CPU: %u logical, %u cores, efficiency classes %u..%u, %u L2 clusters\n", hl, hc,
                hlo, hhi, hl2);
    assert(hl == std::min<uint32_t>(64, hsys) && hl >= hc && hc >= 1);
    std::cout << "[x64_hybrid] GetLogicalProcessorInformation[Ex] and processor counts OK" << std::endl;
}

// GlobalMemoryStatusEx / GlobalMemoryStatus / GetPhysicallyInstalledSystemMemory called from the guest (real host numbers).
void TestMemoryStatus() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        return ex.CallGuest(ex.AddImportTrampoline("api-ms-win-core-sysinfo-l1-1-0.dll", fn), args);
    };
    auto last_error = [&]() { uint32_t v = 0; ex.ReadU32(E::kTebVa + 0x68, v); return v; };
    const uint64_t kBuf = kData + 0x200;
    auto q = [&](uint64_t off) { uint64_t v = 0; ex.ReadU64(kBuf + off, v); return v; };

    ex.WriteU32(kBuf, 64);
    assert(call("GlobalMemoryStatusEx", {kBuf}) == 1);
    uint32_t len = 0, load = 999;
    ex.ReadU32(kBuf, len);
    ex.ReadU32(kBuf + 4, load);
    assert(len == 64 && load <= 100);
    const uint64_t total = q(0x08), avail = q(0x10);
    assert(total >= (1ull << 30) && total % 4096 == 0);
    assert(avail > 0 && avail <= total);
    assert(q(0x18) >= total && q(0x20) <= q(0x18) && q(0x20) >= avail);
    assert(q(0x28) == 0x00007FFFFFFE0000ull && q(0x30) <= q(0x28) && q(0x30) > 0);
    assert(q(0x38) == 0);
    // the percentage is the used fraction of the physical memory
    assert(load == static_cast<uint32_t>((total - avail) * 100 / total));

    // dwLength != 64 and NULL: FALSE + ERROR_INVALID_PARAMETER, buffer untouched
    for (uint32_t bad : {0u, 32u, 56u, 63u, 65u, 128u}) {
        ex.WriteU32(kBuf, bad);
        ex.WriteU32(E::kTebVa + 0x68, 0);
        assert(call("GlobalMemoryStatusEx", {kBuf}) == 0 && last_error() == 87);
        uint32_t still = 0;
        ex.ReadU32(kBuf, still);
        assert(still == bad);
    }
    ex.WriteU32(E::kTebVa + 0x68, 0);
    assert(call("GlobalMemoryStatusEx", {0}) == 0 && last_error() == 87);

    // GlobalMemoryStatus: legacy 56-byte layout, same invariants
    call("GlobalMemoryStatus", {kBuf});
    ex.ReadU32(kBuf, len);
    assert(len == 56 && q(8) >= (1ull << 30) && q(16) <= q(8) && q(0x28) == 0x00007FFFFFFE0000ull);
    call("GlobalMemoryStatus", {0}); // NULL: no-op, no crash

    // GetPhysicallyInstalledSystemMemory: kilobytes, consistent with ullTotalPhys
    ex.WriteU64(kBuf, 0);
    assert(call("GetPhysicallyInstalledSystemMemory", {kBuf}) == 1);
    assert(q(0) * 1024 == total);
    ex.WriteU32(E::kTebVa + 0x68, 0);
    assert(call("GetPhysicallyInstalledSystemMemory", {0}) == 0 && last_error() == 87);
    std::printf("[x64_hybrid]   host memory: %llu MiB total, %llu MiB available, load %u%%\n",
                static_cast<unsigned long long>(total >> 20), static_cast<unsigned long long>(avail >> 20), load);
    std::cout << "[x64_hybrid] GlobalMemoryStatus[Ex] and GetPhysicallyInstalledSystemMemory OK" << std::endl;
}

// iphlpapi (GetAdaptersInfo / GetAdaptersAddresses / GetIpForwardTable) called from the guest, against a synthetic
// set of cards (known MACs and IPs, so the privacy checks can search for them) and against the real host (shape only).
macky::X64NetworkSource SyntheticNetwork() {
    macky::X64NetworkSource s;
    macky::X64NetAdapter eth;
    eth.bsd_name = "en5"; eth.friendly = "USB 10/100/1000 LAN"; eth.index = 9; eth.if_type = 6;
    eth.mac = {0x00, 0xE0, 0x4C, 0xAA, 0xBB, 0xCC}; eth.up = true;
    eth.v4.push_back({{10, 20, 30, 40}, {255, 255, 0, 0}});
    eth.v4.push_back({{10, 21, 30, 41}, {255, 255, 0, 0}});
    macky::X64NetAdapter tb;
    tb.bsd_name = "bridge0"; tb.friendly = "Thunderbolt Bridge"; tb.index = 12; tb.if_type = 6;
    tb.mac = {0x36, 0x77, 0x11, 0x22, 0x33, 0x44}; tb.up = false;
    macky::X64NetAdapter wifi;
    wifi.bsd_name = "en0"; wifi.friendly = "Wi-Fi"; wifi.index = 6; wifi.if_type = 71;
    wifi.mac = {0x3C, 0x22, 0xFB, 0x12, 0x34, 0x56}; wifi.up = true; wifi.dhcp = true;
    wifi.v4.push_back({{192, 168, 7, 23}, {255, 255, 255, 0}});
    wifi.gateway4 = std::array<uint8_t, 4>{192, 168, 7, 1};
    s.adapters = {eth, tb, wifi}; // deliberately out of index order
    return s;
}

void TestIpHelper() {
    using E = X64HybridExecutor;
    const std::array<uint8_t, 16> salt = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    constexpr uint64_t kBuf = 0x20000, kLen = 0x1F000;

    struct Rig {
        E ex;
        std::vector<std::string> log;
    };
    auto make = [&](std::unique_ptr<Rig>& rig, macky::X64IpHelperOptions o) {
        rig = std::make_unique<Rig>();
        Code c;
        c.Emit({0xC3});
        Setup(rig->ex, c);
        assert(rig->ex.MapRegion(0x1F000, 0x20000, "net"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(rig->ex, cfg);
        Rig* r = rig.get();
        o.log = [r](const std::string& l) { r->log.push_back(l); };
        macky::RegisterX64IpHelperShims(rig->ex, std::move(o)); // overrides the default registration
        assert(rig->ex.Run(kCode, 0).reason == X64StopReason::Returned);
    };
    auto call = [](Rig& r, const char* fn, std::initializer_list<uint64_t> args) {
        return r.ex.CallGuest(r.ex.AddImportTrampoline("iphlpapi.dll", fn), args);
    };
    auto rd32 = [](Rig& r, uint64_t va) { uint32_t v = 0; r.ex.ReadU32(va, v); return v; };
    auto rd64 = [](Rig& r, uint64_t va) { uint64_t v = 0; r.ex.ReadU64(va, v); return v; };
    auto rdstr = [](Rig& r, uint64_t va, size_t n) { return r.ex.ReadCString(va, n); };

    macky::X64IpHelperOptions o;
    o.source = SyntheticNetwork();
    o.salt = salt;
    std::unique_ptr<Rig> rig;
    make(rig, o);
    Rig& r = *rig;

    // ---- GetAdaptersInfo: size query, small buffer, full buffer, list walk --------------------------------
    r.ex.WriteU32(kLen, 0);
    assert(call(r, "GetAdaptersInfo", {0, kLen}) == 111);
    const uint32_t need = rd32(r, kLen);
    assert(need == 2 * 704 + 48); // two active cards (the down bridge is omitted, like Windows) + one chained address
    r.ex.WriteU32(kLen, 704);
    assert(call(r, "GetAdaptersInfo", {kBuf, kLen}) == 111 && rd32(r, kLen) == need);
    assert(call(r, "GetAdaptersInfo", {kBuf, 0}) == 87);
    r.ex.WriteU32(kLen, need + 16);
    assert(call(r, "GetAdaptersInfo", {kBuf, kLen}) == 0 && rd32(r, kLen) == need);

    std::vector<std::string> names;
    std::vector<uint32_t> indexes;
    uint64_t p = kBuf;
    int count = 0;
    while (p) {
        ++count;
        assert(p >= kBuf && p + 704 <= kBuf + need);
        const uint64_t next = rd64(r, p);
        assert(next == 0 || (next > p && next + 704 <= kBuf + need));
        const std::string name = rdstr(r, p + 12, 260);
        assert(name.size() == 38 && name.front() == '{' && name.back() == '}' && name[9] == '-' && name[14] == '-' && name[19] == '-' && name[24] == '-');
        names.push_back(name);
        const uint32_t addr_len = rd32(r, p + 404), idx = rd32(r, p + 416), type = rd32(r, p + 420);
        assert(addr_len == 6 && idx == rd32(r, p + 8));
        indexes.push_back(idx);
        uint8_t mac[6];
        r.ex.ReadMem(p + 408, mac, 6);
        if (idx == 6) {
            assert(type == 71 && rd32(r, p + 424) == 1 && mac[0] == 0x3C && mac[5] == 0x56);
            assert(rdstr(r, p + 440 + 8, 16) == "192.168.7.23" && rdstr(r, p + 440 + 24, 16) == "255.255.255.0");
            assert(rd64(r, p + 440) == 0 && rdstr(r, p + 488 + 8, 16) == "192.168.7.1");
            assert(rdstr(r, p + 272, 132) == "Wi-Fi");
        } else {
            assert(idx == 9 && type == 6 && mac[0] == 0x00 && mac[5] == 0xCC);
            const uint64_t second = rd64(r, p + 440); // chained inside the guest buffer
            assert(second >= kBuf && second + 48 <= kBuf + need && second > kBuf + 2 * 704 - 1);
            assert(rdstr(r, p + 440 + 8, 16) == "10.20.30.40" && rdstr(r, second + 8, 16) == "10.21.30.41" && rd64(r, second) == 0);
            assert(rdstr(r, p + 488 + 8, 16).empty()); // no gateway
        }
        p = next;
    }
    assert(count == 2 && indexes[0] == 6 && indexes[1] == 9); // stable, by interface index
    assert(names[0] != names[1]);

    // Stable GUID between two calls, and a different salt gives a different GUID (not reversible to the MAC).
    r.ex.WriteU32(kLen, need + 16);
    assert(call(r, "GetAdaptersInfo", {kBuf + 0x4000, kLen}) == 0);
    assert(rdstr(r, kBuf + 0x4000 + 12, 260) == names[0]);
    {
        macky::X64IpHelperOptions o2 = o;
        o2.salt = std::array<uint8_t, 16>{9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
        std::unique_ptr<Rig> rig2;
        make(rig2, o2);
        rig2->ex.WriteU32(kLen, need + 16);
        assert(call(*rig2, "GetAdaptersInfo", {kBuf, kLen}) == 0);
        assert(rdstr(*rig2, kBuf + 12, 260) != names[0]);
        // Same salt, different executor: same GUID.
        std::unique_ptr<Rig> rig3;
        make(rig3, o);
        rig3->ex.WriteU32(kLen, need + 16);
        assert(call(*rig3, "GetAdaptersInfo", {kBuf, kLen}) == 0 && rdstr(*rig3, kBuf + 12, 260) == names[0]);
    }

    // ---- ERROR_NO_DATA with no active card -------------------------------------------------------------
    {
        macky::X64IpHelperOptions o2 = o;
        o2.source->adapters.clear();
        std::unique_ptr<Rig> rig2;
        make(rig2, o2);
        rig2->ex.WriteU32(kLen, 4096);
        assert(call(*rig2, "GetAdaptersInfo", {kBuf, kLen}) == 232);
    }

    // ---- GetAdaptersAddresses: every card (the down one too), 448-byte records ----------------------------
    r.ex.WriteU32(kLen, 0);
    assert(call(r, "GetAdaptersAddresses", {0, 0x80, 0, 0, kLen}) == 111);
    const uint32_t gneed = rd32(r, kLen);
    assert(gneed >= 3 * 448);
    r.ex.WriteU32(kLen, gneed);
    assert(call(r, "GetAdaptersAddresses", {0, 0x80, 0, kBuf, kLen}) == 0);
    p = kBuf;
    count = 0;
    bool saw_down = false, saw_gw = false;
    while (p) {
        ++count;
        assert(rd32(r, p) == 448 && p + 448 <= kBuf + gneed);
        const uint32_t idx = rd32(r, p + 4), oper = rd32(r, p + 104);
        assert(rd32(r, p + 88) == 6 && (idx == 6 || idx == 9 || idx == 12));
        const uint64_t nm = rd64(r, p + 16);
        assert(nm >= kBuf && nm < kBuf + gneed);
        if (idx == 6) {
            assert(rdstr(r, nm, 64) == names[0] && oper == 1 && rd32(r, p + 100) == 71);
            const uint64_t fr = rd64(r, p + 72);
            assert(fr >= kBuf && fr < kBuf + gneed);
            uint16_t w[6] = {};
            r.ex.ReadMem(fr, w, sizeof w);
            assert(w[0] == 'W' && w[1] == 'i' && w[2] == '-' && w[3] == 'F' && w[4] == 'i' && w[5] == 0);
            const uint64_t ua = rd64(r, p + 24);
            assert(ua && rd32(r, ua) == 64 && rd32(r, ua + 56 - 0) % 256 == 24);
            uint16_t fam = 0;
            r.ex.ReadMem(rd64(r, ua + 16), &fam, 2);
            assert(fam == 2);
            const uint64_t gw = rd64(r, p + 208);
            saw_gw = gw != 0;
        }
        if (idx == 12) { saw_down = oper == 2; assert(rd64(r, p + 24) == 0); }
        p = rd64(r, p + 8);
    }
    assert(count == 3 && saw_down && saw_gw);
    r.ex.WriteU32(kLen, gneed);
    assert(call(r, "GetAdaptersAddresses", {7, 0, 0, kBuf, kLen}) == 87); // bad family

    // ---- GetIpForwardTable ---------------------------------------------------------------------------
    r.ex.WriteU32(kLen, 0);
    assert(call(r, "GetIpForwardTable", {0, kLen, 1}) == 122);
    const uint32_t fneed = rd32(r, kLen);
    r.ex.WriteU32(kLen, fneed);
    assert(call(r, "GetIpForwardTable", {kBuf, kLen, 1}) == 0);
    const uint32_t rows = rd32(r, kBuf);
    assert(fneed == 4 + rows * 56 && rows == 4); // 3 connected networks + 1 default
    assert(rd32(r, kBuf + 4) == 0 && rd32(r, kBuf + 4 + 12) == 0x0107A8C0 /* 192.168.7.1 on the wire */ && rd32(r, kBuf + 4 + 16) == 6);

    // ---- the routing dump of a Mac behind a full-tunnel VPN: the primary default is the tunnel's, on-link and without a
    // gateway; the Wi-Fi's own default is interface-scoped. AoM reads "a 0.0.0.0/0 row exists" as "online" (0x140162040).
    {
        std::vector<char> dump;
        auto route = [&](int flags, uint16_t ifidx, std::array<uint8_t, 4> dst, std::optional<std::array<uint8_t, 4>> gw, uint8_t mask0) {
            rt_msghdr h{};
            sockaddr_in d{}, g{}, m{};
            sockaddr_dl link{};
            d.sin_len = g.sin_len = m.sin_len = sizeof(sockaddr_in);
            d.sin_family = g.sin_family = AF_INET;
            std::memcpy(&d.sin_addr, dst.data(), 4);
            if (gw) std::memcpy(&g.sin_addr, gw->data(), 4);
            std::memcpy(&m.sin_addr, &mask0, 1);
            link.sdl_len = sizeof link; link.sdl_family = AF_LINK; link.sdl_index = ifidx;
            const size_t gl = gw ? sizeof g : sizeof link;
            h.rtm_msglen = static_cast<u_short>(sizeof h + sizeof d + gl + sizeof m);
            h.rtm_version = RTM_VERSION; h.rtm_index = ifidx; h.rtm_flags = RTF_UP | flags;
            h.rtm_addrs = RTA_DST | RTA_GATEWAY | RTA_NETMASK;
            auto add = [&](const void* p, size_t n) { dump.insert(dump.end(), static_cast<const char*>(p), static_cast<const char*>(p) + n); };
            add(&h, sizeof h); add(&d, sizeof d);
            if (gw) add(&g, sizeof g); else add(&link, sizeof link);
            add(&m, sizeof m);
        };
        const std::array<uint8_t, 4> any = {0, 0, 0, 0}, gwip = {192, 168, 7, 1};
        auto defaults = [&](bool with_card_route) {
            dump.clear();
            route(RTF_STATIC | RTF_CLONING, 30, any, std::nullopt, 0);
            if (with_card_route) route(RTF_GATEWAY | RTF_STATIC | RTF_IFSCOPE, 6, any, gwip, 0);
            route(RTF_GATEWAY | RTF_STATIC, 6, {10, 0, 0, 0}, gwip, 255); // not a default
            macky::X64IpHelperOptions vo;
            vo.source = SyntheticNetwork();
            for (auto& a : vo.source->adapters) a.gateway4.reset();
            macky::ApplyDefaultRoutes(*vo.source, macky::ParseDefaultRoutes(dump.data(), dump.size()));
            vo.salt = salt;
            std::unique_ptr<Rig> v;
            make(v, vo);
            v->ex.WriteU32(kLen, 0x1000);
            assert(call(*v, "GetIpForwardTable", {kBuf, kLen, 1}) == 0);
            std::vector<std::array<uint32_t, 3>> d; // next hop, interface, metric
            for (uint32_t i = 0; i < rd32(*v, kBuf); ++i) {
                const uint64_t row = kBuf + 4 + i * 56;
                if (rd32(*v, row) == 0 && rd32(*v, row + 4) == 0) d.push_back({rd32(*v, row + 12), rd32(*v, row + 16), rd32(*v, row + 36)});
            }
            return d;
        };
        const auto both = defaults(true);
        assert(both.size() == 2);
        assert(both[0][0] == 0x0107A8C0 && both[0][1] == 6);  // the card's gateway first
        assert(both[1][0] == 0 && both[1][1] == 30 && both[1][2] < both[0][2]); // the tunnel, on-link and preferred
        const auto only_tunnel = defaults(false); // a VPN that removes the card's default
        assert(only_tunnel.size() == 1 && only_tunnel[0][0] == 0 && only_tunnel[0][1] == 30);
        assert(macky::ParseDefaultRoutes(dump.data(), sizeof(rt_msghdr) + 8).empty()); // cut short
        std::printf("[x64_hybrid] iphlpapi: default routes behind a VPN OK\n");
    }

    // ---- privacy: the one log line has no MAC, IP or GUID --------------------------------------------------
    assert(r.log.size() == 1);
    const std::string& line = r.log[0];
    assert(line.find("2 network card") != std::string::npos && line.find("wifi") != std::string::npos && line.find("ethernet") != std::string::npos);
    for (const char* secret : {"12:34:56", "34:56", "bb:cc", "aa:bb:cc", "AA:BB:CC", "192.168.7", "7.23", "10.20.30", "30.40", "{", names[0].c_str(), names[1].c_str()})
        assert(line.find(secret) == std::string::npos);
    assert(line.find("oui=3c:22:fb:xx:xx:xx") != std::string::npos && line.find("ip=192.168.x.x") != std::string::npos);

    // ---- the real host: shape only --------------------------------------------------------------------
    {
        const std::string salt_path = (std::filesystem::temp_directory_path() / ("macky_iphlp_salt_" + std::to_string(getpid()))).string();
        macky::X64IpHelperOptions real;
        real.salt_path = salt_path;
        std::unique_ptr<Rig> rg;
        make(rg, real);
        rg->ex.WriteU32(kLen, 0);
        const uint64_t rc = call(*rg, "GetAdaptersInfo", {0, kLen});
        assert(rc == 111 || rc == 232);
        if (rc == 111) {
            const uint32_t n = rd32(*rg, kLen);
            assert(n >= 704 && n < 0x10000);
            rg->ex.WriteU32(kLen, n);
            assert(call(*rg, "GetAdaptersInfo", {kBuf, kLen}) == 0);
            uint64_t q = kBuf;
            uint32_t cards = 0;
            while (q) {
                ++cards;
                assert(q + 704 <= kBuf + n && rd32(*rg, q + 404) == 6 && rd32(*rg, q + 416) != 0);
                const uint32_t t = rd32(*rg, q + 420);
                assert(t == 6 || t == 71);
                q = rd64(*rg, q);
            }
            assert(cards >= 1 && rg->log.size() == 1);
            std::printf("[x64_hybrid] iphlpapi on this Mac: %s\n", rg->log[0].c_str());
        }
        struct stat sb{};
        assert(stat(salt_path.c_str(), &sb) == 0 && (sb.st_mode & 0777) == 0600);
        std::filesystem::remove(salt_path);
    }
}

} // namespace

// UCRT locales and kernel32 NLS queries (x64_shims_locale.cpp), called from the guest against a synthetic user
// locale (es-CO) so the answers do not depend on the Mac running the test.
namespace loc {

void TestLocale() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const macky::X64UserLocale user = macky::ResolveUserLocale("es_CO");
    assert(user.name == "es-CO" && user.lcid == 0x240A && user.ansi_cp == 1252 && user.oem_cp == 850 && user.exact);
    macky::RegisterX64LocaleShims(ex, user); // overrides the host reading
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto uc = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("api-ms-win-crt-locale-l1-1-0.dll", fn, args); };
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("kernel32.dll", fn, args); };
    uint64_t cursor = kData + 0x800;
    auto put = [&](const std::string& s) { const uint64_t va = cursor; ex.WriteMem(va, s.c_str(), s.size() + 1); cursor += (s.size() + 16) & ~7ull; return va; };
    auto putw = [&](const std::u16string& s) { const uint64_t va = cursor; ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1)); cursor += (2 * s.size() + 18) & ~7ull; return va; };
    auto cstr = [&](uint64_t va) { return va ? ex.ReadCString(va, 256) : std::string("<null>"); };
    auto u32 = [&](uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; };
    auto u64 = [&](uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; };
    auto wstr = [&](uint64_t va) { std::string s; for (uint16_t ch = 0; ex.ReadMem(va, &ch, 2) && ch; va += 2) s.push_back(static_cast<char>(ch)); return s; };
    auto errno_now = [&]() { return u32(call("ucrtbase.dll", "_errno", {})); };
    auto dbl = [&]() { double d; std::memcpy(&d, ex.Cpu().ymm[0], 8); return d; };
    auto lconv_str = [&](uint64_t lc, int slot) { return cstr(u64(lc + 8 * slot)); };
    // lconv through a __crt_locale_pointers: locinfo -> lconv (+48)
    auto lconv_of = [&](uint64_t loc) { return u64(u64(loc) + 48); };
    const uint64_t kEnd = kData + 0x7F0;
    constexpr uint64_t kLcAll = 0, kLcNumeric = 4;

    // ---- the CRT starts in "C" ----
    assert(cstr(uc("setlocale", {kLcAll, 0})) == "C");
    uint64_t lc = uc("localeconv", {});
    assert(lc != 0 && lconv_str(lc, 0) == "." && lconv_str(lc, 1).empty() && lconv_str(lc, 2).empty());
    uint8_t frac = 0;
    ex.ReadMem(lc + 81, &frac, 1);
    assert(frac == 127); // frac_digits = CHAR_MAX in "C"
    assert(uc("___lc_codepage_func", {}) == 0 && uc("___mb_cur_max_func", {}) == 1 && uc("___lc_collate_cp_func", {}) == 0);
    assert(wstr(u64(uc("___lc_locale_name_func", {}) + 8 * 2)) == "C");
    assert(call("api-ms-win-crt-string-l1-1-0.dll", "isalpha", {0xE9}) == 0 && call("api-ms-win-crt-string-l1-1-0.dll", "isalpha", {'q'}) != 0);

    // ---- _create_locale / _free_locale ----
    const uint64_t c_loc = uc("_create_locale", {kLcAll, put("C")});
    assert(c_loc && lconv_str(lconv_of(c_loc), 0) == ".");
    assert(u32(u64(c_loc) + 4) == 0 && u32(u64(c_loc) + 20) == 1); // lc_codepage 0, mb_cur_max 1
    ex.WriteU64(kEnd, 0);
    ex.WriteMem(kData + 0x600, "1,5", 4);
    call("api-ms-win-crt-convert-l1-1-0.dll", "_strtod_l", {kData + 0x600, kEnd, c_loc});
    assert(dbl() == 1.0 && u64(kEnd) == kData + 0x601); // "C": the comma ends the number
    const uint64_t cur = uc("_get_current_locale", {});
    assert(u64(cur) == u64(c_loc)); // the same interned "C" locinfo
    uc("_free_locale", {cur});
    uc("_free_locale", {c_loc});

    const uint64_t de = uc("_create_locale", {kLcAll, put("de-DE")});
    assert(de);
    assert(lconv_str(lconv_of(de), 0) == "," && lconv_str(lconv_of(de), 1) == "." && lconv_str(lconv_of(de), 2) == "\x03");
    assert(lconv_str(lconv_of(de), 4).find("\xE2") == std::string::npos && lconv_str(lconv_of(de), 4) == "\x80"); // euro in cp 1252
    assert(u32(u64(de) + 4) == 1252 && u32(u64(de) + 20) == 1);
    assert(wstr(u64(u64(de) + 104 + 8 * 4)) == "de-DE");
    call("api-ms-win-crt-convert-l1-1-0.dll", "_strtod_l", {kData + 0x600, kEnd, de});
    assert(dbl() == 1.5 && u64(kEnd) == kData + 0x603); // "1,5" with the German decimal comma
    ex.WriteMem(kData + 0x610, "1.5x", 5);
    call("api-ms-win-crt-convert-l1-1-0.dll", "_strtod_l", {kData + 0x610, kEnd, de});
    assert(dbl() == 1.0 && u64(kEnd) == kData + 0x611);
    ex.WriteMem(kData + 0x620, "  -12abc", 9);
    assert(call("api-ms-win-crt-convert-l1-1-0.dll", "_strtoi64_l", {kData + 0x620, kEnd, 10, de}) == static_cast<uint64_t>(-12));
    assert(u64(kEnd) == kData + 0x625);
    uc("_free_locale", {de});

    assert(uc("_create_locale", {kLcAll, put("xx-YY")}) == 0);
    assert(uc("_wcreate_locale", {kLcAll, putw(u"Klingon_Qo'noS")}) == 0);
    assert(uc("_create_locale", {99, put("C")}) == 0 && errno_now() == 22);
    const uint64_t utf8 = uc("_create_locale", {kLcAll, put("es-CO.utf8")});
    assert(utf8 && u32(u64(utf8) + 4) == 65001 && u32(u64(utf8) + 20) == 4);
    const uint64_t wide = uc("_wcreate_locale", {kLcAll, putw(u"Spanish_Colombia.1252")});
    assert(wide && wstr(u64(u64(wide) + 104 + 8 * 1)) == "es-CO" && lconv_str(lconv_of(wide), 0) == ",");
    assert(uc("_create_locale", {kLcAll, put("es-CO.99999")}) == 0);

    // ---- setlocale: query, bad names, "" = the user's locale, per category ----
    assert(cstr(uc("setlocale", {kLcAll, put("bogus")})) == "<null>" && cstr(uc("setlocale", {kLcAll, 0})) == "C");
    assert(uc("setlocale", {7, 0}) == 0 && errno_now() == 22);
    assert(cstr(uc("setlocale", {kLcAll, put("")})) == "Spanish_Colombia.1252");
    lc = uc("localeconv", {});
    assert(lconv_str(lc, 0) == "," && lconv_str(lc, 1) == "." && lconv_str(lc, 3) == "COP " && lconv_str(lc, 4) == "$");
    assert(uc("___lc_codepage_func", {}) == 1252 && uc("___mb_cur_max_func", {}) == 1);
    assert(wstr(u64(uc("___lc_locale_name_func", {}) + 8 * 4)) == "es-CO");
    auto ctype = [&](const char* fn, uint64_t ch) { return call("api-ms-win-crt-string-l1-1-0.dll", fn, {ch}); };
    assert(ctype("isalpha", 0xE9) != 0 && ctype("isupper", 0xC9) != 0 && ctype("islower", 0xE9) != 0 && ctype("isalpha", 0xD7) == 0);
    assert(ctype("toupper", 0xE9) == 0xC9 && ctype("tolower", 0xC9) == 0xE9 && ctype("toupper", 'a') == 'A');
    assert(ctype("towupper", 0x00E9) == 0x00C9 && ctype("towlower", 0x0416) == 0x0436); // non-"C": Unicode mapping
    // strtod follows LC_NUMERIC: "1,5" parses fully, "1.5" stops at the point.
    call("api-ms-win-crt-convert-l1-1-0.dll", "strtod", {kData + 0x600, kEnd});
    assert(dbl() == 1.5 && u64(kEnd) == kData + 0x603);
    assert(cstr(uc("setlocale", {kLcNumeric, put("C")})) == "C");
    assert(cstr(uc("setlocale", {kLcAll, 0})) ==
           "LC_COLLATE=Spanish_Colombia.1252;LC_CTYPE=Spanish_Colombia.1252;LC_MONETARY=Spanish_Colombia.1252;"
           "LC_NUMERIC=C;LC_TIME=Spanish_Colombia.1252");
    lc = uc("localeconv", {});
    assert(lconv_str(lc, 0) == "." && lconv_str(lc, 4) == "$"); // numeric back to "C", money still es-CO
    // The composite name is accepted back by setlocale.
    const uint64_t mixed = uc("setlocale", {kLcAll, 0});
    assert(cstr(uc("setlocale", {kLcAll, put("C")})) == "C");
    assert(cstr(uc("setlocale", {kLcAll, put(cstr(mixed))})).find("LC_NUMERIC=C") != std::string::npos);
    assert(cstr(uc("setlocale", {kLcAll, put("en-US")})) == "en-US" && lconv_str(uc("localeconv", {}), 0) == ".");
    assert(wstr(uc("_wsetlocale", {kLcAll, putw(u"fr-FR")})) == "fr-FR" && lconv_str(uc("localeconv", {}), 0) == ",");
    assert(cstr(uc("setlocale", {kLcAll, put("C")})) == "C");

    // ---- _configthreadlocale: per guest thread (state keyed by the TEB thread id) ----
    assert(static_cast<int32_t>(uc("_configthreadlocale", {0})) == 2);  // disabled by default
    assert(static_cast<int32_t>(uc("_configthreadlocale", {1})) == 2);  // returns the previous state
    assert(static_cast<int32_t>(uc("_configthreadlocale", {0})) == 1);
    assert(cstr(uc("setlocale", {kLcAll, put("de-DE")})) == "de-DE"); // goes to this thread's own locale
    assert(lconv_str(uc("localeconv", {}), 0) == ",");
    assert(static_cast<int32_t>(uc("_configthreadlocale", {2})) == 1); // back to the global locale, which is still "C"
    assert(lconv_str(uc("localeconv", {}), 0) == "." && cstr(uc("setlocale", {kLcAll, 0})) == "C");
    uc("_configthreadlocale", {1});
    assert(lconv_str(uc("localeconv", {}), 0) == ","); // the thread's own locale was kept
    uc("_configthreadlocale", {2});
    assert(static_cast<int32_t>(uc("_configthreadlocale", {77})) == -1 && errno_now() == 22);
    {   // The state belongs to the guest thread (TEB.ClientId.UniqueThread), whatever host thread runs it.
        uint64_t main_tid = 0;
        ex.ReadU64(E::kTebVa + 0x48, main_tid);
        uc("_configthreadlocale", {1});
        assert(cstr(uc("setlocale", {kLcAll, put("de-DE")})) == "de-DE" && lconv_str(uc("localeconv", {}), 0) == ",");
        ex.WriteU64(E::kTebVa + 0x48, 0x2222); // "another guest thread"
        assert(lconv_str(uc("localeconv", {}), 0) == "." && cstr(uc("setlocale", {kLcAll, 0})) == "C");
        assert(static_cast<int32_t>(uc("_configthreadlocale", {0})) == 2);
        ex.WriteU64(E::kTebVa + 0x48, main_tid);
        assert(lconv_str(uc("localeconv", {}), 0) == "," && static_cast<int32_t>(uc("_configthreadlocale", {0})) == 1);
        uc("_configthreadlocale", {2});
        assert(cstr(uc("setlocale", {kLcAll, 0})) == "C");
    }
    assert(k32("AreFileApisANSI", {}) == 1 && k32("IsDBCSLeadByteEx", {1252, 0x81}) == 0);
    {   // iswalpha ... (Unicode tables, not the locale)
        auto w = [&](const char* fn, uint64_t ch) { return call("api-ms-win-crt-string-l1-1-0.dll", fn, {ch}) != 0; };
        assert(w("iswalpha", 0xE9) && w("iswalpha", 'q') && !w("iswalpha", '7') && w("iswdigit", '7') && !w("iswdigit", 0x0663));
        assert(w("iswspace", ' ') && w("iswupper", 0xC9) && w("iswlower", 0xE9) && w("iswpunct", '$') && w("iswxdigit", 'f'));
        assert(w("iswalnum", '7') && w("iswprint", ' ') && !w("iswgraph", ' ') && w("iswcntrl", 7) && w("iswblank", '\t'));
    }

    // ---- kernel32: user default locale (es-CO here) ----
    const uint64_t kBuf = kData + 0x300;
    ex.WriteU32(E::kTebVa + 0x68, 0);
    assert(k32("GetUserDefaultLocaleName", {kBuf, 85}) == 6 && wstr(kBuf) == "es-CO");
    assert(k32("GetUserDefaultLocaleName", {kBuf, 3}) == 0 && u32(E::kTebVa + 0x68) == 122);
    assert(k32("GetSystemDefaultLocaleName", {kBuf, 85}) == 6);
    assert(k32("GetUserDefaultLCID", {}) == 0x240A && k32("GetThreadLocale", {}) == 0x240A);
    assert(k32("GetUserDefaultUILanguage", {}) == 0x240A && k32("GetACP", {}) == 1252 && k32("GetOEMCP", {}) == 850);
    assert(k32("GetLocaleInfoEx", {0, 0x5C, kBuf, 85}) == 6 && wstr(kBuf) == "es-CO");   // LOCALE_SNAME
    assert(k32("GetLocaleInfoEx", {0, 0x5C, 0, 0}) == 6);                                // size query
    assert(k32("GetLocaleInfoEx", {0, 0x0E, kBuf, 85}) == 2 && wstr(kBuf) == ",");       // LOCALE_SDECIMAL
    assert(k32("GetLocaleInfoEx", {0, 0x0F, kBuf, 85}) == 2 && wstr(kBuf) == ".");       // LOCALE_STHOUSAND
    assert(k32("GetLocaleInfoEx", {0, 0x1004, kBuf, 85}) == 5 && wstr(kBuf) == "1252");  // IDEFAULTANSICODEPAGE as text
    assert(k32("GetLocaleInfoEx", {0, 0x1004 | 0x20000000, kBuf, 2}) == 2 && u32(kBuf) == 1252); // as DWORD
    assert(k32("GetLocaleInfoEx", {0, 0x0B | 0x20000000, kBuf, 2}) == 2 && u32(kBuf) == 850);    // IDEFAULTCODEPAGE (OEM)
    assert(k32("GetLocaleInfoEx", {0, 0x5C, kBuf, 3}) == 0 && u32(E::kTebVa + 0x68) == 122);
    assert(k32("GetLocaleInfoEx", {0, 0x7FFF, kBuf, 85}) == 0 && u32(E::kTebVa + 0x68) == 1004);
    {   // ---- kernel32: MultiByteToWideChar / WideCharToMultiByte ----
        constexpr uint64_t kNls = 0x7A000000;
        assert(ex.MapRegion(kNls, 0x1000, "nls"));
        const uint64_t in = kNls, out = kNls + 0x200, used_va = kNls + 0x400, defc = kNls + 0x410;
        auto err = [&]() { return u32(E::kTebVa + 0x68); };
        auto setb = [&](uint64_t va, const std::string& s) { ex.WriteMem(va, s.data(), s.size()); };
        auto setw = [&](uint64_t va, const std::u16string& s) { ex.WriteMem(va, s.data(), 2 * s.size()); };
        auto w_at = [&](uint64_t va, size_t i) { uint16_t v = 0; ex.ReadMem(va + 2 * i, &v, 2); return v; };
        auto b_at = [&](uint64_t va, size_t i) { uint8_t v = 0; ex.ReadMem(va + i, &v, 1); return v; };
        const uint64_t m1 = 0xFFFFFFFFull; // -1 as a 32-bit int argument
        // CP_ACP (es-CO: 1252), cb = -1 includes the NUL, size query, explicit cb without NUL
        setb(in, std::string("ab\xE9\0", 4));
        ex.WriteU32(E::kTebVa + 0x68, 0);
        assert(k32("MultiByteToWideChar", {0, 0, in, m1, 0, 0}) == 4 && err() == 0);
        assert(k32("MultiByteToWideChar", {0, 0, in, m1, out, 16}) == 4);
        assert(w_at(out, 0) == 'a' && w_at(out, 1) == 'b' && w_at(out, 2) == 0xE9 && w_at(out, 3) == 0);
        assert(k32("MultiByteToWideChar", {0, 0, in, 3, out, 16}) == 3); // no NUL written
        setw(out, u"zzzz");
        assert(k32("MultiByteToWideChar", {1, 0, in, 2, out, 16}) == 2 && w_at(out, 2) == 'z'); // CP_OEMCP (850), CP_ACP: no NUL
        assert(k32("MultiByteToWideChar", {3, 0, in, 2, out, 16}) == 2);                         // CP_THREAD_ACP
        // cp1252 specials
        setb(in, std::string("\x80\x99\x81", 3));
        assert(k32("MultiByteToWideChar", {1252, 0, in, 3, out, 16}) == 3 && w_at(out, 0) == 0x20AC && w_at(out, 1) == 0x2122 && w_at(out, 2) == 0x81);
        // Latin-1 (28591)
        setb(in, std::string("\xE9\xFF", 2));
        assert(k32("MultiByteToWideChar", {28591, 0, in, 2, out, 16}) == 2 && w_at(out, 0) == 0xE9 && w_at(out, 1) == 0xFF);
        // UTF-8: 2/3/4-byte sequences (surrogate pair for U+1F600)
        setb(in, "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
        assert(k32("MultiByteToWideChar", {65001, 0, in, 10, out, 16}) == 5);
        assert(w_at(out, 1) == 0xE9 && w_at(out, 2) == 0x20AC && w_at(out, 3) == 0xD83D && w_at(out, 4) == 0xDE00);
        // invalid UTF-8: replaced by U+FFFD, or failed by MB_ERR_INVALID_CHARS
        setb(in, std::string("a\xFF" "b\0", 4));
        assert(k32("MultiByteToWideChar", {65001, 0, in, m1, out, 16}) == 4 && w_at(out, 1) == 0xFFFD && w_at(out, 2) == 'b');
        ex.WriteU32(E::kTebVa + 0x68, 0);
        assert(k32("MultiByteToWideChar", {65001, 8, in, m1, out, 16}) == 0 && err() == 1113);
        assert(k32("MultiByteToWideChar", {65001, 1, in, m1, out, 16}) == 0 && err() == 1004); // flags not valid for UTF-8
        // UTF-7 and symbol
        setb(in, "a+AOk-");
        assert(k32("MultiByteToWideChar", {65000, 0, in, 6, out, 16}) == 2 && w_at(out, 1) == 0xE9);
        setb(in, "A\x41");
        assert(k32("MultiByteToWideChar", {42, 0, in, 2, out, 16}) == 2 && w_at(out, 0) == 0xF041);
        // errors
        assert(k32("MultiByteToWideChar", {1252, 0, in, 0, out, 16}) == 0 && err() == 87);   // cb = 0
        assert(k32("MultiByteToWideChar", {1252, 0, 0, 2, out, 16}) == 0 && err() == 87);    // null source
        assert(k32("MultiByteToWideChar", {1252, 0, in, 2, 0, 4}) == 0 && err() == 87);      // null dest with cch > 0
        assert(k32("MultiByteToWideChar", {1252, 0, in, 2, in, 4}) == 0 && err() == 87);     // same buffer
        assert(k32("MultiByteToWideChar", {1252, 0, in, m1 - 1, out, 4}) == 0 && err() == 87); // cb = -2
        assert(k32("MultiByteToWideChar", {12345, 0, in, 2, out, 16}) == 0 && err() == 87);  // unknown code page
        assert(k32("MultiByteToWideChar", {1252, 0x100, in, 2, out, 16}) == 0 && err() == 1004);
        setb(in, "abcdef");
        setw(out, u"ZZZZZZ");
        assert(k32("MultiByteToWideChar", {1252, 0, in, 6, out, 3}) == 0 && err() == 122); // short buffer
        assert(w_at(out, 2) == 'c' && w_at(out, 3) == 'Z');                                  // wrote what fit, nothing beyond

        // ---- WideCharToMultiByte ----
        setw(in, std::u16string(u"aé€\0", 4));
        ex.WriteU32(E::kTebVa + 0x68, 0);
        assert(k32("WideCharToMultiByte", {65001, 0, in, m1, 0, 0, 0, 0}) == 7 && err() == 0);   // a(1) é(2) €(3) NUL(1)
        assert(k32("WideCharToMultiByte", {65001, 0, in, m1, out, 16, 0, 0}) == 7);
        assert(b_at(out, 1) == 0xC3 && b_at(out, 2) == 0xA9 && b_at(out, 3) == 0xE2 && b_at(out, 6) == 0);
        assert(k32("WideCharToMultiByte", {65001, 0, in, 2, out, 16, 0, 0}) == 3);                // no NUL
        // CP_ACP (1252): € -> 0x80, é -> 0xE9
        assert(k32("WideCharToMultiByte", {0, 0, in, 3, out, 16, 0, 0}) == 3 && b_at(out, 1) == 0xE9 && b_at(out, 2) == 0x80);
        // unmappable character, default char and used flag
        setw(in, u"a中b");
        ex.WriteU32(used_va, 77);
        assert(k32("WideCharToMultiByte", {1252, 0, in, 3, out, 16, 0, used_va}) == 3 && b_at(out, 1) == '?' && u32(used_va) == 1);
        setb(defc, "#");
        assert(k32("WideCharToMultiByte", {1252, 0, in, 3, out, 16, defc, used_va}) == 3 && b_at(out, 1) == '#' && u32(used_va) == 1);
        setw(in, u"abc");
        assert(k32("WideCharToMultiByte", {1252, 0, in, 3, out, 16, defc, used_va}) == 3 && u32(used_va) == 0); // reset to FALSE
        // UTF-8 with a default char / used flag: invalid parameter
        assert(k32("WideCharToMultiByte", {65001, 0, in, 3, out, 16, defc, 0}) == 0 && err() == 87);
        assert(k32("WideCharToMultiByte", {65001, 0, in, 3, out, 16, 0, used_va}) == 0 && err() == 87);
        // lone surrogate: U+FFFD in UTF-8, failure with WC_ERR_INVALID_CHARS
        setw(in, std::u16string(u"a\xD800" u"b", 3));
        assert(k32("WideCharToMultiByte", {65001, 0, in, 3, out, 16, 0, 0}) == 5 && b_at(out, 1) == 0xEF && b_at(out, 2) == 0xBF && b_at(out, 3) == 0xBD);
        assert(k32("WideCharToMultiByte", {65001, 0x80, in, 3, out, 16, 0, 0}) == 0 && err() == 1113);
        assert(k32("WideCharToMultiByte", {1252, 0x80, in, 3, out, 16, 0, 0}) == 0 && err() == 1004); // WC_ERR_INVALID_CHARS is UTF-8 only
        // UTF-7 round trip, symbol
        setw(in, u"aé");
        assert(k32("WideCharToMultiByte", {65000, 0, in, 2, out, 16, 0, 0}) == 6 && b_at(out, 1) == '+' && b_at(out, 5) == '-');
        // errors
        setw(in, u"abcdef");
        assert(k32("WideCharToMultiByte", {1252, 0, in, 0, out, 16, 0, 0}) == 0 && err() == 87);  // cch = 0
        assert(k32("WideCharToMultiByte", {1252, 0, 0, 2, out, 16, 0, 0}) == 0 && err() == 87);   // null source
        assert(k32("WideCharToMultiByte", {1252, 0, in, 2, 0, 4, 0, 0}) == 0 && err() == 87);     // null dest with cb > 0
        assert(k32("WideCharToMultiByte", {1252, 0, in, 2, in, 4, 0, 0}) == 0 && err() == 87);
        assert(k32("WideCharToMultiByte", {1252, 0, in, m1 - 1, out, 4, 0, 0}) == 0 && err() == 87);
        ex.WriteMem(out, "ZZZZZZZZ", 8);
        assert(k32("WideCharToMultiByte", {65001, 0, in, 6, out, 3, 0, 0}) == 0 && err() == 122);   // short buffer
        assert(b_at(out, 2) == 'c' && b_at(out, 3) == 'Z');
    }
    assert(k32("GetLocaleInfoEx", {putw(u"en-US"), 0x0E, kBuf, 85}) == 2 && wstr(kBuf) == ".");
    assert(k32("GetLocaleInfoEx", {putw(u"en-us"), 0x59, kBuf, 85}) == 3 && wstr(kBuf) == "en");
    assert(k32("GetLocaleInfoEx", {putw(u"xx-YY"), 0x0E, kBuf, 85}) == 0 && u32(E::kTebVa + 0x68) == 87);
    assert(k32("GetLocaleInfoEx", {putw(u""), 0x0E, kBuf, 85}) == 2 && wstr(kBuf) == "."); // invariant
    assert(k32("GetLocaleInfoW", {0x0400, 0x5A, kBuf, 85}) == 3 && wstr(kBuf) == "CO");    // LOCALE_USER_DEFAULT
    assert(k32("GetLocaleInfoW", {0x0407, 0x0E, kBuf, 85}) == 2 && wstr(kBuf) == ",");
    assert(k32("GetLocaleInfoA", {0x0409, 0x0E, kBuf, 85}) == 2 && cstr(kBuf) == ".");
    assert(k32("GetLocaleInfoA", {0x0409, 0x14, kBuf, 85}) == 2 && cstr(kBuf) == "$");
    assert(k32("GetLocaleInfoA", {0x0C0A, 0x14, kBuf, 85}) == 2 && cstr(kBuf) == "\x80"); // es-ES euro in ANSI 1252
    assert(k32("GetLocaleInfoW", {0x1234, 0x0E, kBuf, 85}) == 0 && u32(E::kTebVa + 0x68) == 87);
    assert(k32("LCIDToLocaleName", {0x0409, kBuf, 85, 0}) == 6 && wstr(kBuf) == "en-US");
    // GetUserPreferredUILanguages: size query, short buffer, double-null list, identifier form
    ex.WriteU32(kBuf + 200, 0);
    assert(k32("GetUserPreferredUILanguages", {8, kBuf + 204, 0, kBuf + 200}) == 1 && u32(kBuf + 200) == 7 && u32(kBuf + 204) == 1);
    ex.WriteU32(kBuf + 200, 6);
    assert(k32("GetUserPreferredUILanguages", {8, kBuf + 204, kBuf, kBuf + 200}) == 0 && u32(E::kTebVa + 0x68) == 122 && u32(kBuf + 200) == 7);
    ex.WriteU32(kBuf + 8, 0xFFFFFFFF); ex.WriteU32(kBuf + 12, 0xFFFFFFFF);
    assert(k32("GetUserPreferredUILanguages", {0, kBuf + 204, kBuf, kBuf + 200}) == 1 && wstr(kBuf) == "es-CO" && (u32(kBuf + 10) == 0));
    assert(k32("GetUserPreferredUILanguages", {4, kBuf + 204, kBuf, kBuf + 200}) == 1 && wstr(kBuf) == "240A");
    assert(k32("GetUserPreferredUILanguages", {12, kBuf + 204, kBuf, kBuf + 200}) == 0 && u32(E::kTebVa + 0x68) == 87);
    assert(k32("QueryUnbiasedInterruptTime", {kBuf}) == 1 && k32("QueryUnbiasedInterruptTime", {0}) == 0);
    assert(k32("LocaleNameToLCID", {putw(u"es-CO"), 0}) == 0x240A && k32("LocaleNameToLCID", {putw(u"es-xx"), 0}) == 0);
    assert(k32("IsValidLocaleName", {putw(u"de-DE")}) == 1 && k32("IsValidLocaleName", {putw(u"zz")}) == 0);
    assert(k32("IsValidCodePage", {1252}) == 1 && k32("IsValidCodePage", {65001}) == 1 &&
           k32("IsValidCodePage", {437}) == 1 && k32("IsValidCodePage", {0}) == 0 && k32("IsValidCodePage", {12345}) == 0);
    // GetCPInfo: CPINFO { MaxCharSize, DefaultChar[2], LeadByte[12] }
    {
        auto b8 = [&](uint64_t va) { uint8_t v = 0; ex.ReadMem(va, &v, 1); return v; };
        ex.WriteMem(kBuf, std::string(20, '\x55').data(), 20);
        assert(k32("GetCPInfo", {1252, kBuf}) == 1 && u32(kBuf) == 1 && b8(kBuf + 4) == '?' && b8(kBuf + 5) == 0 && b8(kBuf + 6) == 0);
        assert(k32("GetCPInfo", {0, kBuf}) == 1 && u32(kBuf) == 1); // CP_ACP of es-CO: 1252
        assert(k32("GetCPInfo", {932, kBuf}) == 1 && u32(kBuf) == 2 && b8(kBuf + 6) == 0x81 && b8(kBuf + 7) == 0x9F &&
               b8(kBuf + 8) == 0xE0 && b8(kBuf + 9) == 0xFC && b8(kBuf + 10) == 0);
        assert(k32("GetCPInfo", {65001, kBuf}) == 1 && u32(kBuf) == 4 && b8(kBuf + 6) == 0);
        assert(k32("GetCPInfo", {12345, kBuf}) == 0 && u32(E::kTebVa + 0x68) == 87);
        assert(k32("GetCPInfo", {1252, 0}) == 0 && u32(E::kTebVa + 0x68) == 87);
    }
    // LCMapString{W,A,Ex}
    {
        const uint64_t src = putw(u"abc\u00e9");
        assert(k32("LCMapStringW", {0x0409, 0x200, src, ~0ull, kBuf, 16}) == 5 && wstr(kBuf) == "ABC\xC9"); // LCMAP_UPPERCASE, with NUL
        assert(k32("LCMapStringW", {0x0409, 0x200, src, ~0ull, 0, 0}) == 5);                                 // size query
        assert(k32("LCMapStringW", {0x0409, 0x200, src, 4, kBuf, 3}) == 0 && u32(E::kTebVa + 0x68) == 122);   // short buffer
        assert(k32("LCMapStringW", {0x0409, 0, src, 4, kBuf, 16}) == 0 && u32(E::kTebVa + 0x68) == 1004);      // no mapping flag
        assert(k32("LCMapStringW", {0x0409, 0x300, src, 4, kBuf, 16}) == 0 && u32(E::kTebVa + 0x68) == 1004);  // upper + lower
        const uint64_t srca = put("ABC\xC9");
        assert(k32("LCMapStringA", {0x0409, 0x100, srca, 4, kBuf, 16}) == 4 && cstr(kBuf).substr(0, 4) == "abc\xE9"); // ACP 1252
        assert(k32("LCMapStringEx", {putw(u"en-US"), 0x100, src, ~0ull, kBuf, 16, 0, 0, 0}) == 5 && wstr(kBuf) == "abc\xE9");
        const uint64_t key_n = k32("LCMapStringEx", {putw(u"en-US"), 0x400, src, ~0ull, 0, 0, 0, 0, 0}); // LCMAP_SORTKEY
        assert(key_n > 0 && k32("LCMapStringEx", {putw(u"en-US"), 0x400, src, ~0ull, kBuf, 64, 0, 0, 0}) == key_n);
    }

    // ---- mapping of macOS identifiers ----
    auto mapped = [](const char* id) { return macky::ResolveUserLocale(id); };
    assert(mapped("en_US").lcid == 0x0409 && mapped("en_US").oem_cp == 437 && mapped("en_US").exact);
    assert(mapped("pt_BR@calendar=gregorian").name == "pt-BR" && mapped("ja_JP").ansi_cp == 932);
    assert(mapped("zh-Hant_TW").name == "zh-TW" && mapped("ru-RU").ansi_cp == 1251);
    assert(mapped("en_CO").name == "en-US" && !mapped("en_CO").exact); // no such Windows locale: same language
    assert(mapped("es-419").name == "es-ES" && !mapped("es-419").exact);
    assert(mapped("xx_YY").name == "en-US" && !mapped("xx_YY").exact);
    std::cout << "[x64_hybrid] UCRT locales and kernel32 GetLocaleInfoEx OK" << std::endl;
}

// The user locale of the x64 guest follows macky::SetGuestLcid (the game language), not the macOS region: with no
// explicit locale given, every query (kernel32 + setlocale(LC_ALL, "")) answers for the guest LCID. Nothing here
// reads the Mac's preferences, so the result is the same on any machine.
void TestGuestLcid() {
    using E = X64HybridExecutor;
    struct Case { uint32_t guest, lcid; const char* name; uint32_t acp, oem; const char* crt; bool exact; };
    const Case cases[] = {
        {0x0C0A, 0x0C0A, "es-ES", 1252, 850, "Spanish_Spain.1252", true},
        {0x0409, 0x0409, "en-US", 1252, 437, "English_United States.1252", true},
        {0x0419, 0x0419, "ru-RU", 1251, 866, "Russian_Russia.1251", true},
        {0x1C0A, 0x0C0A, "es-ES", 1252, 850, "Spanish_Spain.1252", false}, // sublanguage without a row: the language's first
    };
    for (const Case& k : cases) {
        macky::SetGuestLcid(k.guest);
        const macky::X64UserLocale u = macky::GuestUserLocale();
        assert(u.name == k.name && u.lcid == k.lcid && u.ansi_cp == k.acp && u.oem_cp == k.oem && u.exact == k.exact);
        assert(u.host.find("guest LCID") == 0);

        E ex;
        Code c;
        c.Emit({0xC3});
        Setup(ex, c);
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg); // registers the locale shims with the default (guest) locale
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
            const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
            assert(!ex.GuestCallFailed());
            return r;
        };
        auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("kernel32.dll", fn, args); };
        auto wstr = [&](uint64_t va) { std::string r; for (uint16_t ch = 0; ex.ReadMem(va, &ch, 2) && ch; va += 2) r.push_back(static_cast<char>(ch)); return r; };
        const uint64_t kBuf = kData + 0x300;
        const uint32_t langid = k.lcid & 0xFFFF;

        assert(k32("GetUserDefaultLCID", {}) == k.lcid && k32("GetSystemDefaultLCID", {}) == k.lcid && k32("GetThreadLocale", {}) == k.lcid);
        assert(k32("GetUserDefaultUILanguage", {}) == langid && k32("GetSystemDefaultUILanguage", {}) == langid);
        assert(k32("GetUserDefaultLangID", {}) == langid && k32("GetSystemDefaultLangID", {}) == langid);
        assert(k32("GetACP", {}) == k.acp && k32("GetOEMCP", {}) == k.oem);
        const size_t n = std::strlen(k.name) + 1;
        assert(k32("GetUserDefaultLocaleName", {kBuf, 85}) == n && wstr(kBuf) == k.name);
        assert(k32("GetSystemDefaultLocaleName", {kBuf, 85}) == n && wstr(kBuf) == k.name);
        assert(k32("GetLocaleInfoEx", {0, 0x5C, kBuf, 85}) == n && wstr(kBuf) == k.name);          // LOCALE_NAME_USER_DEFAULT, SNAME
        assert(k32("GetLocaleInfoEx", {0, 0x1004 | 0x20000000, kBuf, 2}) == 2 && k32("GetLocaleInfoW", {0, 0x1004 | 0x20000000, kBuf, 2}) == 2);
        uint32_t v = 0;
        ex.ReadU32(kBuf, v);
        assert(v == k.acp);
        assert(k32("GetLocaleInfoEx", {0, 0x0B | 0x20000000, kBuf, 2}) == 2);
        ex.ReadU32(kBuf, v);
        assert(v == k.oem);

        // setlocale(LC_ALL, "") resolves to the same locale; the CRT itself still starts in "C".
        auto cstr = [&](uint64_t va) { return va ? ex.ReadCString(va, 256) : std::string("<null>"); };
        const uint64_t empty = kData + 0x800;
        ex.WriteU32(empty, 0);
        assert(cstr(call("api-ms-win-crt-locale-l1-1-0.dll", "setlocale", {0, 0})) == "C");
        assert(cstr(call("api-ms-win-crt-locale-l1-1-0.dll", "setlocale", {0, empty})) == k.crt);
    }
    macky::SetGuestLcid(macky::kDefaultGuestLcid);
    std::cout << "[x64_hybrid] user locale follows SetGuestLcid OK" << std::endl;
}

// The small CRT / system shims that travel with the locale family (bsearch, qsort, libm, 64-bit time, rand,
// GetSystemDirectoryW, LdrLoadDll), called from the guest. The clock is pinned to 2026-12-06 15:04:05 UTC.
void TestCrtUtilities() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    // int cmp(const int* a, const int* b): mov eax,[rcx]; sub eax,[rdx]; ret   (at kCode + 0x100)
    c.b.resize(0x100, 0xCC);
    c.Emit({0x8B, 0x01, 0x2B, 0x02, 0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    macky::RegisterX64LocaleShims(ex, macky::ResolveUserLocale("es_CO"));
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    ex.SetFileTimeOrigin(134410430450000000ull);
    const uint64_t cmp = kCode + 0x100;
    auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto util = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("api-ms-win-crt-utility-l1-1-0.dll", fn, args); };
    auto tm_ = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("api-ms-win-crt-time-l1-1-0.dll", fn, args); };
    auto math = [&](const char* fn) { return call("api-ms-win-crt-math-l1-1-0.dll", fn, {}); };
    auto i32 = [&](uint64_t va, int n) { std::vector<int32_t> v(n); ex.ReadMem(va, v.data(), 4 * n); return v; };
    auto dbl = [&]() { double d; std::memcpy(&d, ex.Cpu().ymm[0], 8); return d; };
    auto setd = [&](int reg, double d) { std::memset(ex.Cpu().ymm[reg], 0, 32); std::memcpy(ex.Cpu().ymm[reg], &d, 8); };
    auto cstr = [&](uint64_t va) { return ex.ReadCString(va, 256); };

    // qsort + bsearch through the guest comparator.
    const int32_t data[8] = {42, -7, 19, 0, 19, 100, -30, 5};
    ex.WriteMem(kData, data, sizeof(data));
    util("qsort", {kData, 8, 4, cmp});
    assert((i32(kData, 8) == std::vector<int32_t>{-30, -7, 0, 5, 19, 19, 42, 100}));
    ex.WriteU32(kData + 0x100, 42);
    assert(util("bsearch", {kData + 0x100, kData, 8, 4, cmp}) == kData + 24);
    ex.WriteU32(kData + 0x100, 43);
    assert(util("bsearch", {kData + 0x100, kData, 8, 4, cmp}) == 0);

    // libm: arguments in XMM0 / XMM1, result in XMM0.
    setd(0, 0.5);
    math("sin");
    assert(std::fabs(dbl() - std::sin(0.5)) < 1e-15);
    setd(0, 2.0); setd(1, 10.0);
    math("pow");
    assert(dbl() == 1024.0);
    setd(0, 7.25);
    math("floor");
    assert(dbl() == 7.0);
    setd(0, -1.0);
    assert(call("api-ms-win-crt-math-l1-1-0.dll", "_dsign", {}) == 0x8000);

    // rand / srand: the UCRT's LCG (srand(1) at start; first values 41, 18467, 6334).
    assert(call("api-ms-win-crt-utility-l1-1-0.dll", "rand", {}) == 41 && util("rand", {}) == 18467 && util("rand", {}) == 6334);
    util("srand", {1});
    assert(util("rand", {}) == 41);

    // time: pinned clock, UTC fields, round trips, asctime, strftime in "C" then es-CO.
    constexpr uint64_t kT = 1796569445ull; // 2026-12-06 15:04:05 UTC, a Sunday
    assert(tm_("_time64", {0}) == kT);
    ex.WriteU64(kData + 0x200, kT);
    const uint64_t g = tm_("_gmtime64", {kData + 0x200});
    assert(g != 0 && (i32(g, 9) == std::vector<int32_t>{5, 4, 15, 6, 11, 126, 0, 339, 0}));
    assert(tm_("_gmtime64_s", {kData + 0x240, kData + 0x200}) == 0 && (i32(kData + 0x240, 9) == i32(g, 9)));
    ex.WriteU64(kData + 0x208, static_cast<uint64_t>(-5));
    assert(tm_("_gmtime64", {kData + 0x208}) == 0);
    assert(tm_("_mkgmtime64", {g}) == kT);
    const uint64_t loc_tm = tm_("_localtime64", {kData + 0x200});
    assert(loc_tm != 0 && loc_tm != g);
    assert(tm_("_mktime64", {loc_tm}) == kT); // local fields back to the same instant (the host's zone)
    // Normalization: Jan 32 -> Feb 1.
    const int32_t odd[9] = {0, 0, 12, 32, 0, 126, 0, 0, 0};
    ex.WriteMem(kData + 0x280, odd, sizeof(odd));
    const uint64_t mk = tm_("_mkgmtime64", {kData + 0x280});
    assert(mk != static_cast<uint64_t>(-1) && (i32(kData + 0x280, 9)[3] == 1 && i32(kData + 0x280, 9)[4] == 1));
    assert(cstr(tm_("asctime", {g})) == "Sun Dec  6 15:04:05 2026\n");
    ex.WriteMem(kData + 0x300, "%d/%m/%Y %H:%M:%S %j %p", 24);
    auto locale = [&](const char* name) { ex.WriteMem(kData + 0x3C0, name, std::strlen(name) + 1); return call("api-ms-win-crt-locale-l1-1-0.dll", "setlocale", {0, kData + 0x3C0}); };
    assert(call("api-ms-win-crt-time-l1-1-0.dll", "strftime", {kData + 0x400, 64, kData + 0x300, g}) == 26);
    assert(cstr(kData + 0x400) == "06/12/2026 15:04:05 340 PM");
    ex.WriteMem(kData + 0x340, "%A %d de %B de %Y|%x|%X", 24);
    assert(cstr(locale("es-CO")) == "es-CO");
    const uint64_t n = call("api-ms-win-crt-time-l1-1-0.dll", "strftime", {kData + 0x400, 128, kData + 0x340, g});
    assert(n > 0 && cstr(kData + 0x400) == "domingo 06 de diciembre de 2026|6/12/2026|3:04:05 p. m.");
    assert(call("api-ms-win-crt-time-l1-1-0.dll", "strftime", {kData + 0x400, 8, kData + 0x340, g}) == 0); // buffer too small
    ex.WriteMem(kData + 0x380, "%Q", 3);
    assert(call("api-ms-win-crt-time-l1-1-0.dll", "strftime", {kData + 0x400, 64, kData + 0x380, g}) == 0);
    locale("C");

    // GetSystemDirectoryW / GetWindowsDirectoryA: size query, exact fit, and the NUL accounting.
    constexpr uint64_t kBuf = kData + 0x500;
    assert(call("kernel32.dll", "GetSystemDirectoryW", {0, 0}) == 20 && call("kernel32.dll", "GetSystemDirectoryW", {kBuf, 19}) == 20);
    assert(call("kernel32.dll", "GetSystemDirectoryW", {kBuf, 20}) == 19);
    std::u16string w(19, u'\0');
    ex.ReadMem(kBuf, w.data(), 38);
    assert(w == u"C:\\Windows\\System32");
    assert(call("kernel32.dll", "GetWindowsDirectoryA", {kBuf, 260}) == 10 && cstr(kBuf) == "C:\\Windows");

    // ntdll!LdrLoadDll: a DLL the loader view knows loads, an unknown one is STATUS_DLL_NOT_FOUND.
    auto ldr = [&](const std::u16string& name) {
        const uint64_t str = kData + 0x600, chars = kData + 0x620;
        ex.WriteMem(chars, name.c_str(), 2 * (name.size() + 1));
        ex.WriteU64(str, static_cast<uint64_t>(2 * name.size()) | (static_cast<uint64_t>(2 * name.size() + 2) << 16));
        ex.WriteU64(str + 8, chars);
        ex.WriteU64(kData + 0x700, 0);
        const uint64_t status = call("ntdll.dll", "LdrLoadDll", {0, 0, str, kData + 0x700});
        uint64_t h = 0;
        ex.ReadU64(kData + 0x700, h);
        return std::make_pair(static_cast<uint32_t>(status), h);
    };
    const auto k = ldr(u"Kernel32.dll");
    assert(k.first == 0 && k.second == ex.LoaderModuleBase("kernel32.dll") && k.second != 0);
    const auto nt = ldr(u"C:\\Windows\\System32\\ntdll.dll");
    const auto nf = ldr(u"nonexistent.dll");
    assert(nt.first == 0 && nf.first == 0xC0000135u);
    std::cout << "[x64_hybrid] bsearch / qsort, libm, 64-bit time, rand, system directories, LdrLoadDll OK" << std::endl;
}

void TestStringCaseFamily() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-string-l1-1-0.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto write_c = [&](uint64_t va, const std::string& s, bool nul = true) {
        ex.WriteMem(va, s.data(), s.size() + (nul ? 1 : 0));
    };
    auto write_w = [&](uint64_t va, const std::u16string& s, bool nul = true) {
        ex.WriteMem(va, s.data(), (s.size() + (nul ? 1 : 0)) * 2);
    };
    auto read_w = [&](uint64_t va) {
        std::u16string out;
        for (uint16_t ch = 0; ex.ReadMem(va, &ch, 2) && ch; va += 2) out.push_back(static_cast<char16_t>(ch));
        return out;
    };

    const uint64_t buf = kData + 0x200;

    // Wide happy paths
    write_w(buf, u"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume3\\AoM");
    assert(call("_wcsupr_s", {buf, 64}) == 0);
    assert(read_w(buf) == u"\\\\.\\GLOBALROOT\\DEVICE\\HARDDISKVOLUME3\\AOM");

    assert(call("_wcslwr_s", {buf, 64}) == 0);
    assert(read_w(buf) == u"\\\\.\\globalroot\\device\\harddiskvolume3\\aom");

    assert(call("_wcsupr", {buf}) == buf);
    assert(read_w(buf) == u"\\\\.\\GLOBALROOT\\DEVICE\\HARDDISKVOLUME3\\AOM");

    assert(call("_wcslwr", {buf}) == buf);
    assert(read_w(buf) == u"\\\\.\\globalroot\\device\\harddiskvolume3\\aom");

    assert(call("_wcsupr_s_l", {buf, 64, 0}) == 0);
    assert(read_w(buf) == u"\\\\.\\GLOBALROOT\\DEVICE\\HARDDISKVOLUME3\\AOM");

    // Wide error paths (EINVAL = 22)
    assert(call("_wcsupr_s", {0, 16}) == 22);
    assert(call("_wcsupr_s", {buf, 0}) == 22);
    assert(call("_wcsupr", {0}) == 0);
    assert(call("_wcslwr", {0}) == 0);
    write_w(buf, u"abcd", false); // no NUL within 4 elements
    assert(call("_wcsupr_s", {buf, 4}) == 22);
    uint16_t first_w = 1;
    assert(ex.ReadMem(buf, &first_w, 2) && first_w == 0);

    // Narrow happy paths
    write_c(buf, "AoM_Retold.exe");
    assert(call("_strupr_s", {buf, 32}) == 0);
    assert(ex.ReadCString(buf, 32) == "AOM_RETOLD.EXE");

    assert(call("_strlwr_s", {buf, 32}) == 0);
    assert(ex.ReadCString(buf, 32) == "aom_retold.exe");

    assert(call("_strupr", {buf}) == buf);
    assert(ex.ReadCString(buf, 32) == "AOM_RETOLD.EXE");

    assert(call("_strlwr", {buf}) == buf);
    assert(ex.ReadCString(buf, 32) == "aom_retold.exe");

    assert(call("_strupr_s_l", {buf, 32, 0}) == 0);
    assert(ex.ReadCString(buf, 32) == "AOM_RETOLD.EXE");

    // Narrow error paths (EINVAL = 22)
    assert(call("_strupr_s", {0, 16}) == 22);
    assert(call("_strlwr_s", {buf, 0}) == 22);
    assert(call("_strupr", {0}) == 0);
    assert(call("_strlwr", {0}) == 0);
    write_c(buf, "abcd", false);
    assert(call("_strlwr_s", {buf, 4}) == 22);
    uint8_t first_c = 1;
    assert(ex.ReadMem(buf, &first_c, 1) && first_c == 0);

    std::cout << "[x64_hybrid] UCRT string case family OK" << std::endl;
}

// UCRT convert family (api-ms-win-crt-convert-l1-1-0 / ucrtbase): mbstowcs_s and its sisters over the CTYPE code page
// ("C", 1252, UTF-8, 932), with UCRT's return codes (STRUNCATE 80, EINVAL 22, ERANGE 34, EILSEQ 42) and errno.
void TestMultibyteConvertFamily() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    macky::RegisterX64LocaleShims(ex, macky::ResolveUserLocale("es_CO"));
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-convert-l1-1-0.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto call32 = [&](const char* fn, std::initializer_list<uint64_t> args) { return static_cast<int32_t>(call(fn, args)); };
    auto setloc = [&](const char* name) {
        ex.WriteMem(kData + 0x40, name, std::strlen(name) + 1);
        assert(ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-locale-l1-1-0.dll", "setlocale"), {0, kData + 0x40}) != 0);
    };
    auto errno_va = [&]() { return ex.CallGuest(ex.AddImportTrampoline("ucrtbase.dll", "_errno"), {}); };
    auto get_errno = [&]() { uint32_t v = 0; ex.ReadU32(errno_va(), v); return static_cast<int>(v); };
    auto set_errno = [&](int v) { ex.WriteU32(errno_va(), static_cast<uint32_t>(v)); };
    auto write_c = [&](uint64_t va, const std::string& s) { ex.WriteMem(va, s.c_str(), s.size() + 1); };
    auto write_w = [&](uint64_t va, const std::u16string& s) { ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1)); };
    auto read_w = [&](uint64_t va, size_t max = 64) {
        std::u16string out;
        for (uint16_t ch = 0; out.size() < max && ex.ReadMem(va, &ch, 2) && ch; va += 2) out.push_back(static_cast<char16_t>(ch));
        return out;
    };
    auto w1 = [&](uint64_t va) { return read_w(va, 1); }; // one unit (the buffer may hold older data after it)
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; };
    auto fill = [&](uint64_t va, size_t bytes, uint8_t v) { std::vector<uint8_t> f(bytes, v); ex.WriteMem(va, f.data(), bytes); };
    constexpr uint64_t kTrunc = ~0ull;
    const uint64_t ret = kData + 0x100, src = kData + 0x200, dst = kData + 0x400;

    // ---- "C" locale (the CRT's startup state): bytes map one to one ----
    write_c(src, "AoM Retold");
    fill(dst, 128, 0xEE);
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 0);
    assert(rd64(ret) == 11 && read_w(dst) == u"AoM Retold");
    // size query
    ex.WriteU64(ret, 99);
    assert(call32("mbstowcs_s", {ret, 0, 0, src, kTrunc}) == 0 && rd64(ret) == 11);
    // _TRUNCATE -> STRUNCATE: "AoM" + NUL, count 4
    fill(dst, 128, 0xEE);
    assert(call32("mbstowcs_s", {ret, dst, 4, src, kTrunc}) == 80);
    assert(rd64(ret) == 4 && read_w(dst) == u"AoM");
    // exact fit with _TRUNCATE is not a truncation
    assert(call32("mbstowcs_s", {ret, dst, 11, src, kTrunc}) == 0 && rd64(ret) == 11 && read_w(dst) == u"AoM Retold");
    // buffer too small without _TRUNCATE -> ERANGE, dst[0] = 0, errno ERANGE
    fill(dst, 128, 0xEE);
    set_errno(0);
    assert(call32("mbstowcs_s", {ret, dst, 4, src, 10}) == 34);
    assert(rd64(ret) == 0 && read_w(dst).empty() && get_errno() == 34);
    // count smaller than the string: converts count chars + NUL
    assert(call32("mbstowcs_s", {ret, dst, 16, src, 3}) == 0 && rd64(ret) == 4 && read_w(dst) == u"AoM");
    assert(call32("mbstowcs_s", {ret, dst, 16, src, 0}) == 0 && rd64(ret) == 1 && read_w(dst).empty());
    // invalid parameters -> EINVAL
    set_errno(0);
    assert(call32("mbstowcs_s", {ret, dst, 16, 0, kTrunc}) == 22 && get_errno() == 22 && rd64(ret) == 0 && read_w(dst).empty());
    assert(call32("mbstowcs_s", {ret, 0, 16, src, kTrunc}) == 22);
    assert(call32("mbstowcs_s", {ret, dst, 0, src, kTrunc}) == 22);
    assert(call32("mbstowcs_s", {0, dst, 16, src, kTrunc}) == 0 && read_w(dst) == u"AoM Retold"); // pReturnValue may be NULL
    // _l twin with a NULL locale = the current one
    assert(call32("_mbstowcs_s_l", {ret, dst, 16, src, kTrunc, 0}) == 0 && rd64(ret) == 11);
    // high bytes are their own wchar_t in "C"; wide values above 0xFF do not convert
    write_c(src, "\xE9\xFF");
    assert(call32("mbstowcs_s", {ret, dst, 8, src, kTrunc}) == 0 && read_w(dst) == u"\u00E9\u00FF");
    write_w(src, u"a\u00E9");
    assert(call32("wcstombs_s", {ret, dst, 8, src, kTrunc}) == 0 && rd64(ret) == 3 && ex.ReadCString(dst, 8) == "a\xE9");
    write_w(src, u"a\u20AC");
    set_errno(0);
    assert(call32("wcstombs_s", {ret, dst, 8, src, kTrunc}) == 42 && get_errno() == 42 && rd64(ret) == 0 && ex.ReadCString(dst, 8).empty());

    // ---- wcstombs_s ----
    write_w(src, u"Retold");
    fill(dst, 128, 0xEE);
    assert(call32("wcstombs_s", {ret, dst, 16, src, kTrunc}) == 0 && rd64(ret) == 7 && ex.ReadCString(dst, 16) == "Retold");
    ex.WriteU64(ret, 99);
    assert(call32("wcstombs_s", {ret, 0, 0, src, kTrunc}) == 0 && rd64(ret) == 7);
    assert(call32("wcstombs_s", {ret, dst, 4, src, kTrunc}) == 80 && rd64(ret) == 4 && ex.ReadCString(dst, 16) == "Ret");
    set_errno(0);
    assert(call32("wcstombs_s", {ret, dst, 4, src, 6}) == 34 && get_errno() == 34 && ex.ReadCString(dst, 16).empty());
    assert(call32("wcstombs_s", {ret, dst, 16, src, 2}) == 0 && rd64(ret) == 3 && ex.ReadCString(dst, 16) == "Re");
    assert(call32("wcstombs_s", {ret, dst, 16, 0, kTrunc}) == 22 && call32("wcstombs_s", {ret, 0, 4, src, kTrunc}) == 22);
    assert(call32("_wcstombs_s_l", {ret, dst, 16, src, kTrunc, 0}) == 0 && ex.ReadCString(dst, 16) == "Retold");

    // ---- non-_s: mbstowcs / wcstombs (and _l) ----
    write_c(src, "hello");
    fill(dst, 64, 0xEE);
    assert(call("mbstowcs", {dst, src, 16}) == 5 && read_w(dst) == u"hello");
    assert(call("mbstowcs", {0, src, 0}) == 5);
    fill(dst, 64, 0xEE);
    assert(call("mbstowcs", {dst, src, 3}) == 3);
    uint16_t u3 = 0;
    ex.ReadMem(dst + 6, &u3, 2);
    assert(u3 == 0xEEEE); // no NUL when len is reached
    assert(call("_mbstowcs_l", {dst, src, 16, 0}) == 5);
    assert(call("mbstowcs", {dst, 0, 16}) == kTrunc && get_errno() == 22);
    write_w(src, u"world");
    assert(call("wcstombs", {dst, src, 16}) == 5 && ex.ReadCString(dst, 16) == "world");
    assert(call("wcstombs", {0, src, 0}) == 5 && call("_wcstombs_l", {dst, src, 3, 0}) == 3);
    write_w(src, u"\u20AC");
    set_errno(0);
    assert(call("wcstombs", {dst, src, 16}) == kTrunc && get_errno() == 42);

    // ---- mbtowc / wctomb (C locale) ----
    write_c(src, "Zx");
    assert(call32("mbtowc", {dst, src, 2}) == 1 && w1(dst) == u"Z");
    assert(call32("mbtowc", {dst, 0, 2}) == 0 && call32("mbtowc", {dst, src, 0}) == 0);
    write_c(src, "");
    assert(call32("mbtowc", {dst, src, 1}) == 0);
    assert(call32("_mbtowc_l", {dst, src + 0, 1, 0}) == 0);
    fill(dst, 16, 0);
    assert(call32("wctomb", {dst, 'Q'}) == 1 && ex.ReadCString(dst, 4) == "Q");
    assert(call32("wctomb", {0, 'Q'}) == 0);
    set_errno(0);
    assert(call32("wctomb", {dst, 0x20AC}) == -1 && get_errno() == 42);
    assert(call32("_wctomb_l", {dst, 'R', 0}) == 1);
    ex.WriteU32(kData + 0x300, 0xABCD);
    assert(call32("wctomb_s", {kData + 0x300, dst, 4, 'S'}) == 0 && ex.ReadCString(dst, 4) == "S");
    uint32_t pr = 0;
    ex.ReadU32(kData + 0x300, pr);
    assert(pr == 1);
    assert(call32("wctomb_s", {kData + 0x300, 0, 0, 'S'}) == 0);
    ex.ReadU32(kData + 0x300, pr);
    assert(pr == 0);
    assert(call32("wctomb_s", {kData + 0x300, 0, 4, 'S'}) == 22 && call32("wctomb_s", {kData + 0x300, dst, 0, 'S'}) == 22);
    assert(call32("wctomb_s", {kData + 0x300, dst, 4, 0x20AC}) == 42);
    ex.ReadU32(kData + 0x300, pr);
    assert(pr == 0xFFFFFFFFu);
    assert(call32("_wctomb_s_l", {kData + 0x300, dst, 4, 'T', 0}) == 0);

    // ---- Windows-1252 ----
    setloc(".1252");
    write_w(src, u"\u20AC \u00E9\u00F1");
    assert(call32("wcstombs_s", {ret, dst, 16, src, kTrunc}) == 0 && rd64(ret) == 5 && ex.ReadCString(dst, 16) == "\x80 \xE9\xF1");
    write_c(src, "\x80 \xE9\xF1");
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 0 && read_w(dst) == u"\u20AC \u00E9\u00F1");
    write_w(src, u"\u4E2D"); // not in 1252: no best-fit '?', EILSEQ
    assert(call32("wcstombs_s", {ret, dst, 16, src, kTrunc}) == 42);
    write_c(src, "\x81"); // undefined byte
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 42);
    fill(dst, 16, 0);
    assert(call32("wctomb", {dst, 0x20AC}) == 1 && ex.ReadCString(dst, 4) == "\x80");
    assert(call32("mbtowc", {dst, src + 0x0, 1}) == -1);
    write_c(src, "\xE9");
    assert(call32("mbtowc", {dst, src, 1}) == 1 && w1(dst) == u"\u00E9");

    // ---- UTF-8 ----
    setloc(".65001");
    const std::u16string mix = u"a\u00E9\u20AC\U0001F600";
    const std::string mix8 = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";
    write_c(src, mix8);
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 0 && rd64(ret) == 6 && read_w(dst) == mix);
    assert(call32("mbstowcs_s", {ret, 0, 0, src, kTrunc}) == 0 && rd64(ret) == 6);
    // truncation never splits the surrogate pair
    fill(dst, 64, 0xEE);
    assert(call32("mbstowcs_s", {ret, dst, 5, src, kTrunc}) == 80 && rd64(ret) == 4 && read_w(dst) == u"a\u00E9\u20AC");
    write_w(src, mix);
    assert(call32("wcstombs_s", {ret, dst, 32, src, kTrunc}) == 0 && rd64(ret) == mix8.size() + 1 && ex.ReadCString(dst, 32) == mix8);
    assert(call32("wcstombs_s", {ret, 0, 0, src, kTrunc}) == 0 && rd64(ret) == mix8.size() + 1);
    // bytes: "a" + 2 + 3 = 6 fit in 7 (with NUL), the 4-byte emoji does not -> STRUNCATE, whole characters only
    assert(call32("wcstombs_s", {ret, dst, 8, src, kTrunc}) == 80 && rd64(ret) == 7 && ex.ReadCString(dst, 8) == mix8.substr(0, 6));
    assert(call32("wcstombs_s", {ret, dst, 4, src, 100}) == 34);
    write_w(src, u"\xD83D"); // lone high surrogate
    assert(call32("wcstombs_s", {ret, dst, 8, src, kTrunc}) == 42);
    write_c(src, "\xC3\x28"); // invalid sequence
    assert(call32("mbstowcs_s", {ret, dst, 8, src, kTrunc}) == 42);
    write_c(src, "\xC0\xAF"); // overlong
    assert(call32("mbstowcs_s", {ret, dst, 8, src, kTrunc}) == 42);
    write_c(src, "\xE2\x82"); // truncated at the NUL
    assert(call32("mbstowcs_s", {ret, dst, 8, src, kTrunc}) == 42);
    // mbtowc / wctomb
    write_c(src, "\xE2\x82\xAC");
    assert(call32("mbtowc", {dst, src, 3}) == 3 && w1(dst) == u"\u20AC");
    assert(call32("mbtowc", {dst, src, 2}) == -1); // incomplete: UCRT's mbtowc has no "need more" result
    fill(dst, 16, 0);
    assert(call32("wctomb", {dst, 0x20AC}) == 3 && ex.ReadCString(dst, 8) == "\xE2\x82\xAC");
    assert(call32("wctomb_s", {kData + 0x300, dst, 2, 0x20AC}) == 34);
    assert(call32("wctomb_s", {kData + 0x300, dst, 3, 0x20AC}) == 0);
    ex.ReadU32(kData + 0x300, pr);
    assert(pr == 3);
    assert(call32("wctomb", {dst, 0xD800}) == -1);

    // ---- restartable: mbrtowc / wcrtomb (UTF-8) ----
    const uint64_t ps = kData + 0x600;
    fill(ps, 8, 0);
    write_c(src, "\xE2\x82\xAC");
    assert(call("mbrtowc", {dst, src, 1, ps}) == kTrunc - 1); // (size_t)-2: incomplete
    assert(call("mbrtowc", {dst, src + 1, 2, ps}) == 2 && w1(dst) == u"\u20AC");
    write_c(src, "\xF0\x9F\x98\x80");
    fill(ps, 8, 0);
    assert(call("mbrtowc", {dst, src, 4, ps}) == 4 && w1(dst) == std::u16string(u"\U0001F600").substr(0, 1));
    assert(call("mbrtowc", {dst, src, 4, ps}) == kTrunc - 2 && w1(dst) == std::u16string(u"\U0001F600").substr(1, 1)); // (size_t)-3: pending low half
    write_c(src, "A");
    assert(call("mbrtowc", {dst, src, 1, ps}) == 1 && w1(dst) == u"A");
    write_c(src, "");
    assert(call("mbrtowc", {dst, src, 1, ps}) == 0);
    assert(call("mbrtowc", {dst, src, 0, ps}) == kTrunc - 1);
    write_c(src, "\xC3\x28");
    set_errno(0);
    assert(call("mbrtowc", {dst, src, 2, ps}) == kTrunc && get_errno() == 42);
    assert(call("mbrtowc", {0, 0, 0, 0}) == 0); // s == NULL resets the (internal) state
    // wcrtomb
    fill(ps, 8, 0);
    assert(call("wcrtomb", {dst, 0x20AC, ps}) == 3 && ex.ReadCString(dst, 8) == "\xE2\x82\xAC");
    assert(call("wcrtomb", {dst, 0xD83D, ps}) == 0);
    assert(call("wcrtomb", {dst, 0xDE00, ps}) == 4 && ex.ReadCString(dst, 8) == "\xF0\x9F\x98\x80");
    assert(call("wcrtomb", {dst, 0xDE00, ps}) == kTrunc); // lone low surrogate
    assert(call("wcrtomb", {0, 'x', ps}) == 1);
    assert(call("wcrtomb", {dst, 'x', 0}) == 1);
    ex.WriteU64(ret, 99);
    fill(dst, 16, 0);
    assert(call32("wcrtomb_s", {ret, dst, 8, 0xE9, ps}) == 0 && rd64(ret) == 2 && ex.ReadCString(dst, 8) == "\xC3\xA9");
    assert(call32("wcrtomb_s", {ret, dst, 1, 0xE9, ps}) == 34);
    assert(call32("wcrtomb_s", {ret, 0, 4, 0xE9, ps}) == 22);

    // ---- string forms: mbsrtowcs / wcsrtombs (+ _s) ----
    const uint64_t pp = kData + 0x640;
    write_c(src, "pointer");
    ex.WriteU64(pp, src);
    assert(call("mbsrtowcs", {dst, pp, 3, 0}) == 3 && rd64(pp) == src + 3 && read_w(dst, 3) == u"poi");
    assert(call("mbsrtowcs", {dst, pp, 16, 0}) == 4 && rd64(pp) == 0 && read_w(dst) == u"nter"); // reached the NUL: *src = NULL
    ex.WriteU64(pp, src);
    assert(call("mbsrtowcs", {0, pp, 0, 0}) == 7 && rd64(pp) == src); // a size query leaves *src alone
    ex.WriteU64(pp, src);
    assert(call32("mbsrtowcs_s", {ret, dst, 16, pp, kTrunc, 0}) == 0 && rd64(ret) == 8 && rd64(pp) == 0 && read_w(dst) == u"pointer");
    ex.WriteU64(pp, src);
    assert(call32("mbsrtowcs_s", {ret, dst, 4, pp, kTrunc, 0}) == 80 && rd64(ret) == 4 && rd64(pp) == src + 3 && read_w(dst) == u"poi");
    write_w(src, u"wide");
    ex.WriteU64(pp, src);
    assert(call("wcsrtombs", {dst, pp, 16, 0}) == 4 && rd64(pp) == 0 && ex.ReadCString(dst, 8) == "wide");
    ex.WriteU64(pp, src);
    assert(call("wcsrtombs", {0, pp, 0, 0}) == 4 && rd64(pp) == src);
    assert(call32("wcsrtombs_s", {ret, dst, 3, pp, kTrunc, 0}) == 80 && rd64(ret) == 3 && rd64(pp) == src + 4 && ex.ReadCString(dst, 8) == "wi");
    assert(call32("wcsrtombs_s", {ret, dst, 16, 0, kTrunc, 0}) == 22);

    // ---- Shift-JIS (double byte) ----
    setloc(".932");
    write_c(src, "A\x82\xA0\xB1"); // 'A', HIRAGANA A (82 A0), half-width KATAKANA KO (B1)
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 0 && read_w(dst) == u"A\u3042\uFF71");
    write_w(src, u"A\u3042");
    assert(call32("wcstombs_s", {ret, dst, 16, src, kTrunc}) == 0 && rd64(ret) == 4 && ex.ReadCString(dst, 8) == "A\x82\xA0");
    assert(call32("wcstombs_s", {ret, dst, 3, src, kTrunc}) == 80 && ex.ReadCString(dst, 8) == "A"); // a double-byte char never splits
    write_c(src, "\x82");
    assert(call32("mbstowcs_s", {ret, dst, 16, src, kTrunc}) == 42); // lead byte at the NUL

    std::cout << "[x64_hybrid] UCRT multibyte <-> wide convert family OK" << std::endl;
}

void TestNtVolumeAndIoctl() {
    using E = X64HybridExecutor;
    E ex;
    // Build a tiny helper at kCode:
    //   kCode + 0x00: ret (init)
    //   kCode + 0x10: mov r10, rcx; syscall; ret  (raw NT syscall trampoline; eax set by caller? Better: put eax in r11? No, use ntdll Zw* exports!)
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    // Resolve synthetic ntdll Nt* stubs directly (the same stubs AoM uses).
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    assert(ntdll != 0);
    const uint64_t nt_create = FindExport(ex, ntdll, "NtCreateFile");
    const uint64_t nt_close = FindExport(ex, ntdll, "NtClose");
    const uint64_t nt_qvol = FindExport(ex, ntdll, "NtQueryVolumeInformationFile");
    const uint64_t nt_fsctl = FindExport(ex, ntdll, "NtFsControlFile");
    const uint64_t nt_ioctl = FindExport(ex, ntdll, "NtDeviceIoControlFile");
    assert(nt_create && nt_close && nt_qvol && nt_fsctl && nt_ioctl);

    // Prepare OBJECT_ATTRIBUTES for \??\C:
    const uint64_t kNameBuf = kData + 0x100;
    const uint64_t kUnicode = kData + 0x200;
    const uint64_t kOa = kData + 0x220;
    const uint64_t kIosb = kData + 0x260;
    const uint64_t kHandle = kData + 0x280;
    const uint64_t kIn = kData + 0x300;
    const uint64_t kOut = kData + 0x400;

    const std::u16string vol_name = u"\\??\\C:";
    ex.WriteMem(kNameBuf, vol_name.data(), (vol_name.size() + 1) * 2);
    const uint16_t name_bytes = static_cast<uint16_t>(vol_name.size() * 2);
    ex.WriteMem(kUnicode, &name_bytes, 2);
    ex.WriteMem(kUnicode + 2, &name_bytes, 2);
    ex.WriteU64(kUnicode + 8, kNameBuf);
    ex.WriteU32(kOa, 0x30);          // Length
    ex.WriteU64(kOa + 8, 0);         // RootDirectory
    ex.WriteU64(kOa + 0x10, kUnicode); // ObjectName

    // 1. Open \??\C: via NtCreateFile (FILE_OPEN = 1, FILE_READ_ATTRIBUTES = 0x80)
    const uint64_t st_open = ex.CallGuest(nt_create, {kHandle, 0x80, kOa, kIosb, 0, 0, 7, 1, 0, 0, 0});
    assert(!ex.GuestCallFailed() && static_cast<uint32_t>(st_open) == 0);
    uint64_t hvol = 0;
    assert(ex.ReadU64(kHandle, hvol) && hvol != 0);

    // 2. NtQueryVolumeInformationFile: FileFsVolumeInformation (1), FileFsAttributeInformation (5), FileFsFullSizeInformation (7)
    assert(static_cast<uint32_t>(ex.CallGuest(nt_qvol, {hvol, kIosb, kOut, 64, 1})) == 0);
    uint32_t label_len = 0;
    assert(ex.ReadU32(kOut + 12, label_len) && label_len == 20); // "Local Disk" = 10 UTF-16 chars
    assert(static_cast<uint32_t>(ex.CallGuest(nt_qvol, {hvol, kIosb, kOut, 64, 5})) == 0);
    uint32_t fs_len = 0;
    assert(ex.ReadU32(kOut + 8, fs_len) && fs_len == 8); // "NTFS" = 4 UTF-16 chars
    assert(static_cast<uint32_t>(ex.CallGuest(nt_qvol, {hvol, kIosb, kOut, 32, 7})) == 0);

    // 3. NtFsControlFile: FSCTL_GET_NTFS_VOLUME_DATA (0x90064) and FSCTL_QUERY_USN_JOURNAL (0x900f4)
    assert(static_cast<uint32_t>(ex.CallGuest(nt_fsctl, {hvol, 0, 0, 0, kIosb, 0x00090064u, 0, 0, kOut, 96})) == 0);
    uint32_t bps = 0;
    assert(ex.ReadU32(kOut + 40, bps) && bps == 512);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_fsctl, {hvol, 0, 0, 0, kIosb, 0x000900F4u, 0, 0, kOut, 56})) == 0);
    uint64_t journal_id = 0;
    assert(ex.ReadU64(kOut, journal_id) && journal_id != 0);

    // 4. NtDeviceIoControlFile: IOCTL_STORAGE_QUERY_PROPERTY (0x2d1400), DEVICE_NUMBER (0x2d1080), DISK_EXTENTS (0x560000)
    ex.WriteU32(kIn, 0);     // StorageDeviceProperty
    ex.WriteU32(kIn + 4, 0); // PropertyStandardQuery
    ex.WriteU32(kIn + 8, 0);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_ioctl, {hvol, 0, 0, 0, kIosb, 0x002D1400u, kIn, 12, kOut, 552})) == 0);
    uint32_t vendor_off = 0, serial_off = 0, bus_type = 0;
    assert(ex.ReadU32(kOut + 12, vendor_off) && ex.ReadU32(kOut + 24, serial_off) && ex.ReadU32(kOut + 28, bus_type));
    assert(bus_type == 17 && ex.ReadCString(kOut + vendor_off, 32) == "Apple");
    assert(ex.ReadCString(kOut + serial_off, 32).rfind("APPL", 0) == 0);

    assert(static_cast<uint32_t>(ex.CallGuest(nt_ioctl, {hvol, 0, 0, 0, kIosb, 0x002D1080u, 0, 0, kOut, 12})) == 0);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_ioctl, {hvol, 0, 0, 0, kIosb, 0x00560000u, 0, 0, kOut, 32})) == 0);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_close, {hvol})) == 0);

    std::cout << "[x64_hybrid] NT volume device, NtQueryVolumeInformationFile, NtFsControlFile, NtDeviceIoControlFile OK"
              << std::endl;
}

void TestVolumeEnumAndComputerName() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto read_w = [&](uint64_t va) {
        std::string out;
        for (uint16_t ch = 0; ex.ReadMem(va, &ch, 2) && ch; va += 2) out.push_back(static_cast<char>(ch));
        return out;
    };

    const uint64_t buf = kData + 0x200;
    const uint64_t sz = kData + 0x600;
    const uint64_t h = call("FindFirstVolumeW", {buf, 256});
    assert(h != ~0ull && h != 0);
    assert(read_w(buf).rfind("\\\\?\\Volume{", 0) == 0);
    assert(call("FindNextVolumeW", {h, buf, 256}) == 0);
    assert(call("FindVolumeClose", {h}) == 1);

    assert(call("GetVolumePathNamesForVolumeNameW", {buf, buf + 0x100, 32, sz}) == 1);
    assert(read_w(buf + 0x100) == "C:\\");
    assert(call("GetDriveTypeW", {buf + 0x100}) == 3);

    // GetComputerNameExW: size query then real read
    ex.WriteU32(sz, 0);
    assert(call("GetComputerNameExW", {0, 0, sz}) == 0);
    uint32_t need = 0;
    assert(ex.ReadU32(sz, need) && need >= 2);
    assert(call("GetComputerNameExW", {0, buf, sz}) == 1);
    uint32_t got = 0;
    assert(ex.ReadU32(sz, got) && got == need - 1 && read_w(buf).size() == got);

    // GetProductInfo(major, minor, spMajor, spMinor, PDWORD): PRODUCT_PROFESSIONAL; NULL out -> ERROR_INVALID_PARAMETER.
    ex.WriteU32(sz, 0xFFFFFFFFu);
    assert(call("GetProductInfo", {10, 0, 0, 0, sz}) == 1);
    uint32_t product = 0;
    assert(ex.ReadU32(sz, product) && product == 0x30);
    assert(call("GetProductInfo", {10, 0, 0, 0, 0}) == 0);

    // GetCurrentHwProfileW: HW_PROFILE_INFOW is 244 bytes (dock info, "{guid}" at +4, name at +82).
    assert(call("GetCurrentHwProfileW", {0}) == 0);
    assert(call("GetCurrentHwProfileW", {buf}) == 1);
    uint32_t dock = 0;
    assert(ex.ReadU32(buf, dock) && dock == 2); // DOCKINFO_DOCKED
    const std::string guid = read_w(buf + 4);
    assert(guid.size() == 38 && guid.front() == '{' && guid.back() == '}');
    assert(read_w(buf + 82) == "Profile 1");

    // NtQuerySystemInformation: kernel debugger (35), boot environment (90), code integrity (103).
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_qsi = FindExport(ex, ntdll, "NtQuerySystemInformation");
    assert(nt_qsi != 0);
    constexpr uint64_t kQsiBase = 0x300000; // SystemModuleInformation needs ~7 KB, more than the data page leaves
    assert(ex.MapRegion(kQsiBase, 0x4000, "qsi scratch"));
    const uint64_t out = kQsiBase + 0x100, rlen = kQsiBase;
    auto qsi = [&](uint32_t cls, uint32_t len) {
        ex.WriteU32(rlen, 0);
        return static_cast<uint32_t>(ex.CallGuest(nt_qsi, {cls, out, len, rlen}));
    };
    uint8_t dbg[2] = {0xEE, 0xEE};
    assert(qsi(35, 2) == 0 && ex.ReadMem(out, dbg, 2) && dbg[0] == 0 && dbg[1] == 1); // not enabled, not present
    uint32_t rl = 0;
    assert(ex.ReadU32(rlen, rl) && rl == 2);
    assert(qsi(35, 1) == 0xC0000004u); // STATUS_INFO_LENGTH_MISMATCH, ReturnLength still reports the size
    assert(ex.ReadU32(rlen, rl) && rl == 2);
    assert(qsi(90, 32) == 0 && ex.ReadU32(rlen, rl) && rl == 32);
    uint32_t fw = 0;
    assert(ex.ReadU32(out + 16, fw) && fw == 2); // FirmwareTypeUefi
    assert(qsi(103, 8) == 0 && ex.ReadU32(rlen, rl) && rl == 8);
    uint32_t ci_size = 0, ci_opts = 0;
    assert(ex.ReadU32(out, ci_size) && ci_size == 8 && ex.ReadU32(out + 4, ci_opts) && ci_opts == 1);

    // SystemKernelDebuggerInformationEx (149): all three flags clear.
    uint8_t dbgx[3] = {0xEE, 0xEE, 0xEE};
    assert(qsi(149, 3) == 0 && ex.ReadMem(out, dbgx, 3) && dbgx[0] == 0 && dbgx[1] == 0 && dbgx[2] == 0);
    assert(qsi(149, 2) == 0xC0000004u && ex.ReadU32(rlen, rl) && rl == 3);

    // SystemModuleInformation (11): RTL_PROCESS_MODULES, 296-byte entries.
    assert(static_cast<uint32_t>(ex.CallGuest(nt_qsi, {11, 0, 0, rlen})) == 0xC0000004u);
    uint32_t total = 0;
    assert(ex.ReadU32(rlen, total) && total > 8 && (total - 8) % 296 == 0);
    const uint32_t nmods = (total - 8) / 296;
    assert(qsi(11, total - 1) == 0xC0000004u && ex.ReadU32(rlen, rl) && rl == total);
    ex.WriteU32(out, 0xDEADBEEFu);
    assert(qsi(11, 4) == 0xC0000004u && ex.ReadU32(out, rl) && rl == nmods);
    ex.WriteU32(out, 0xDEADBEEFu);
    assert(qsi(11, 3) == 0xC0000004u && ex.ReadU32(out, rl) && rl == 0xDEADBEEFu);
    assert(qsi(11, total) == 0 && ex.ReadU32(rlen, rl) && rl == total);
    uint32_t count = 0;
    assert(ex.ReadU32(out, count) && count == nmods);
    for (uint32_t i = 0; i < nmods; ++i) {
        const uint64_t m = out + 8 + static_cast<uint64_t>(i) * 296;
        uint64_t section = 1, mapped = 1, base = 0;
        uint32_t isz = 0, flags = 0;
        assert(ex.ReadMem(m, &section, 8) && ex.ReadMem(m + 8, &mapped, 8) && ex.ReadMem(m + 0x10, &base, 8));
        assert(section == 0 && mapped == 0 && (base >> 40) == 0xFFFFF8u);
        assert(ex.ReadU32(m + 0x18, isz) && isz != 0 && ex.ReadU32(m + 0x1C, flags) && flags == 0x08004000u);
        uint16_t order = 99, init = 99, load = 0, off = 0;
        assert(ex.ReadMem(m + 0x20, &order, 2) && ex.ReadMem(m + 0x22, &init, 2) && order == i && init == i);
        assert(ex.ReadMem(m + 0x24, &load, 2) && load == 1 && ex.ReadMem(m + 0x26, &off, 2));
        char path[256] = {};
        assert(ex.ReadMem(m + 0x28, path, 256) && path[255] == 0 && std::strncmp(path, "\\SystemRoot\\", 12) == 0);
        assert(off == std::string(path).rfind('\\') + 1);
        if (i == 0) assert(std::string(path + off) == "ntoskrnl.exe");
    }

    std::cout << "[x64_hybrid] volume enumeration, GetComputerNameEx family, GetProductInfo, GetCurrentHwProfileW, "
                 "NtQuerySystemInformation 11/35/90/103/149 OK" << std::endl;
}

// NtQuerySystemInformation classes 16 (SystemHandleInformation, 24-byte entries) and 64 (SystemExtendedHandleInformation, 40-byte).
void TestSystemHandleInformation() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_qsi = FindExport(ex, ntdll, "NtQuerySystemInformation");
    assert(nt_qsi != 0);
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    };
    constexpr uint64_t kBase = 0x340000;
    assert(ex.MapRegion(kBase, 0x10000, "handle info scratch"));
    const uint64_t rlen = kBase, out = kBase + 0x100;
    auto qsi = [&](uint32_t cls, uint64_t buf, uint32_t len) {
        ex.WriteU32(rlen, 0);
        return static_cast<uint32_t>(ex.CallGuest(nt_qsi, {cls, buf, len, rlen}));
    };
    auto rd32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    auto rd16 = [&](uint64_t va) { uint16_t v = 0; assert(ex.ReadMem(va, &v, 2)); return v; };
    auto rd8 = [&](uint64_t va) { uint8_t v = 0; assert(ex.ReadMem(va, &v, 1)); return v; };
    const uint32_t pid = static_cast<uint32_t>(E::kGuestProcessId);

    // Size queries: NULL buffer and a short buffer report the exact size; a buffer of >= 4 (class 16) / 8 (class 64) bytes gets the count.
    auto size_of = [&](uint32_t cls) {
        assert(qsi(cls, 0, 0) == 0xC0000004u);
        return rd32(rlen);
    };
    const uint32_t size16 = size_of(16), size64 = size_of(64);
    assert(size16 >= 8 && (size16 - 8) % 24 == 0 && size64 >= 16 && (size64 - 16) % 40 == 0);
    const uint32_t n0 = (size16 - 8) / 24;
    assert((size64 - 16) / 40 == n0);
    ex.WriteU32(out, 0xDEADBEEFu);
    assert(qsi(16, out, 3) == 0xC0000004u && rd32(rlen) == size16 && rd32(out) == 0xDEADBEEFu);
    assert(qsi(16, out, 4) == 0xC0000004u && rd32(out) == n0);
    assert(qsi(16, out, size16 - 1) == 0xC0000004u && rd32(rlen) == size16);
    ex.WriteU64(out, 0xDEADBEEFDEADBEEFull);
    assert(qsi(64, out, 7) == 0xC0000004u && rd32(rlen) == size64 && rd64(out) == 0xDEADBEEFDEADBEEFull);
    assert(qsi(64, out, 8) == 0xC0000004u && rd64(out) == n0);

    // Find a handle in the class 16 table: returns the entry address or 0.
    auto find16 = [&](uint64_t h) -> uint64_t {
        assert(qsi(16, out, 0x8000) == 0);
        const uint32_t n = rd32(out), total = 8 + n * 24;
        assert(rd32(rlen) == total && rd32(out + 4) == 0);
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t m = out + 8 + static_cast<uint64_t>(i) * 24;
            assert(rd16(m) == pid && rd16(m + 2) == 0 && rd32(m + 0x14) == 0);
            assert((rd64(m + 8) >> 40) == 0xFFFFFAu);
            if (rd16(m + 6) == h) return m;
        }
        return 0;
    };
    auto find64 = [&](uint64_t h) -> uint64_t {
        assert(qsi(64, out + 0x8000, 0x7000) == 0);
        const uint64_t b = out + 0x8000, n = rd64(b);
        assert(rd32(rlen) == 16 + n * 40 && rd64(b + 8) == 0);
        for (uint64_t i = 0; i < n; ++i) {
            const uint64_t m = b + 16 + i * 40;
            assert(rd64(m + 8) == pid && rd32(m + 0x24) == 0 && rd16(m + 0x1C) == 0);
            if (rd64(m + 0x10) == h) return m;
        }
        return 0;
    };

    // A new manual-reset event appears with its PID, handle value and type, a mutex too; SetHandleInformation(INHERIT | PROTECT) shows as attributes.
    const uint64_t ev = k32("CreateEventW", {0, 1, 0, 0});
    const uint64_t mx = k32("CreateMutexW", {0, 0, 0});
    assert(ev != 0 && mx != 0 && find16(ev) != 0 && find16(mx) != 0);
    assert(rd8(find16(ev) + 4) == 16 && rd8(find16(mx) + 4) == 17 && rd8(find16(ev) + 5) == 0);
    assert(rd32(find16(ev) + 0x10) == 0x1F0003 && rd64(find16(ev) + 8) != rd64(find16(mx) + 8));
    assert(k32("SetHandleInformation", {ev, 3, 3}) == 1);
    assert(rd8(find16(ev) + 5) == 3); // OBJ_PROTECT_CLOSE | OBJ_INHERIT
    assert(find64(ev) != 0 && rd32(find64(ev) + 0x20) == 3 && rd16(find64(ev) + 0x1E) == 16 && rd32(find64(ev) + 0x18) == 0x1F0003);
    assert(rd64(find64(ev)) == rd64(find16(ev) + 8));
    assert(qsi(16, out, 0x8000) == 0 && rd32(out) == n0 + 2);
    assert(qsi(16, out, size16 + 2 * 24 - 1) == 0xC0000004u && rd32(rlen) == size16 + 2 * 24);

    // Closing removes them.
    assert(k32("SetHandleInformation", {ev, 3, 0}) == 1);
    assert(k32("CloseHandle", {ev}) == 1 && k32("CloseHandle", {mx}) == 1);
    assert(find16(ev) == 0 && find16(mx) == 0 && find64(ev) == 0 && find64(mx) == 0);
    assert(qsi(16, out, 0x8000) == 0 && rd32(out) == n0);
    std::cout << "[x64_hybrid] NtQuerySystemInformation 16/64 (handle tables) OK" << std::endl;
}

// MEM_WRITE_WATCH: guest stores mark 4 KiB pages; NtGetWriteWatch / NtResetWriteWatch and the Win32 pair read and clear them.
void TestWriteWatch() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC6, 0x01, 0x5A, 0xC3}); // mov byte [rcx], 0x5A; ret   (guest store)
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(!ex.HasWriteWatch());

    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_get = FindExport(ex, ntdll, "NtGetWriteWatch");
    const uint64_t nt_reset = FindExport(ex, ntdll, "NtResetWriteWatch");
    assert(nt_get != 0 && nt_reset != 0);
    constexpr uint64_t kSelf = ~0ull;
    const uint64_t arr = kData + 0x100, cnt = kData + 0x200, gran = kData + 0x208;
    auto nt_get_ww = [&](uint32_t flags, uint64_t base, uint64_t size, uint64_t cap) {
        ex.WriteU64(cnt, cap);
        ex.WriteU32(gran, 0);
        return static_cast<uint32_t>(ex.CallGuest(nt_get, {kSelf, flags, base, size, arr, cnt, gran}));
    };
    auto count = [&] { uint64_t n = ~0ull; assert(ex.ReadU64(cnt, n)); return n; };
    auto page_at = [&](size_t i) { uint64_t v = 0; assert(ex.ReadU64(arr + i * 8, v)); return v; };

    const uint64_t ww = call("VirtualAlloc", {0, 0x10000, E::kMemReserve | E::kMemCommit | E::kMemWriteWatch, 0x04});
    assert(ww != 0 && ex.HasWriteWatch() && ex.IsWriteWatchRange(ww, 0x10000));
    const uint64_t plain = call("VirtualAlloc", {0, 0x4000, E::kMemReserve | E::kMemCommit, 0x04});
    assert(plain != 0 && !ex.IsWriteWatchRange(plain, 0x1000));

    // Nothing written yet; a write into the plain region is not recorded.
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 0);
    ex.CallGuest(kCode, {plain + 0x10});
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 0);

    // Two stores on two pages (the second at an unaligned offset).
    ex.CallGuest(kCode, {ww + 0x1004});
    ex.CallGuest(kCode, {ww + 0x3FFF});
    ex.CallGuest(kCode, {ww + 0x1008}); // same page again: still one entry
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 2);
    assert(page_at(0) == ww + 0x1000 && page_at(1) == ww + 0x3000);
    uint32_t g = 0;
    assert(ex.ReadU32(gran, g) && g == 4096);
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 2); // no reset: same answer
    assert(nt_get_ww(0, ww + 0x2000, 0x2000, 16) == 0 && count() == 1 && page_at(0) == ww + 0x3000); // sub-range
    assert(nt_get_ww(0, ww, 0x10000, 1) == 0 && count() == 1 && page_at(0) == ww + 0x1000);          // capped by the array size

    // WRITE_WATCH_FLAG_RESET clears what it returned.
    assert(nt_get_ww(1, ww, 0x10000, 16) == 0 && count() == 2);
    assert(nt_get_ww(1, ww, 0x10000, 16) == 0 && count() == 0);

    // Write again, then NtResetWriteWatch empties it.
    ex.CallGuest(kCode, {ww + 0x5000});
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 1);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_reset, {kSelf, ww, 0x10000})) == 0);
    assert(nt_get_ww(0, ww, 0x10000, 16) == 0 && count() == 0);

    // Errors: not a write-watch region, range past the region, another process handle.
    assert(nt_get_ww(0, plain, 0x1000, 16) == 0xC000000Du);
    assert(nt_get_ww(0, ww, 0x20000, 16) == 0xC000000Du);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_reset, {kSelf, plain, 0x1000})) == 0xC000000Du);
    assert(static_cast<uint32_t>(ex.CallGuest(nt_reset, {0x1234, ww, 0x1000})) == 0xC0000008u);

    // Win32 pair: GetWriteWatch(flags, base, size, addresses, count*, granularity*) / ResetWriteWatch(base, size).
    ex.CallGuest(kCode, {ww + 0x2000});
    ex.CallGuest(kCode, {ww + 0x9000});
    ex.WriteU64(cnt, 16);
    assert(static_cast<uint32_t>(call("GetWriteWatch", {0, ww, 0x10000, arr, cnt, gran})) == 0);
    assert(count() == 2 && page_at(0) == ww + 0x2000 && page_at(1) == ww + 0x9000);
    assert(ex.ReadU32(gran, g) && g == 4096);
    ex.WriteU64(cnt, 16);
    assert(static_cast<uint32_t>(call("GetWriteWatch", {1, ww, 0x10000, arr, cnt, gran})) == 0 && count() == 2);
    ex.WriteU64(cnt, 16);
    assert(static_cast<uint32_t>(call("GetWriteWatch", {0, ww, 0x10000, arr, cnt, gran})) == 0 && count() == 0);
    ex.CallGuest(kCode, {ww + 0x7000});
    assert(static_cast<uint32_t>(call("ResetWriteWatch", {ww, 0x10000})) == 0);
    ex.WriteU64(cnt, 16);
    assert(static_cast<uint32_t>(call("GetWriteWatch", {0, ww, 0x10000, arr, cnt, gran})) == 0 && count() == 0);
    ex.WriteU64(cnt, 16);
    assert(call("GetWriteWatch", {0, plain, 0x1000, arr, cnt, gran}) == 0xFFFFFFFFull);
    assert(call("ResetWriteWatch", {plain, 0x1000}) == 0xFFFFFFFFull);

    // Releasing the region drops the tracking (and the fast-path flag with it).
    ex.CallGuest(kCode, {ww + 0x1000});
    assert(call("VirtualFree", {ww, 0, E::kMemRelease}) == 1);
    assert(!ex.HasWriteWatch() && !ex.IsWriteWatchRange(ww, 0x1000));

    std::cout << "[x64_hybrid] MEM_WRITE_WATCH: dirty pages, NtGet/ResetWriteWatch, GetWriteWatch/ResetWriteWatch, errors, free OK" << std::endl;
}

void TestOpenProcessAndThread() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_open_p = FindExport(ex, ntdll, "NtOpenProcess");
    const uint64_t nt_open_t = FindExport(ex, ntdll, "NtOpenThread");
    const uint64_t nt_close = FindExport(ex, ntdll, "NtClose");
    const uint64_t nt_qip = FindExport(ex, ntdll, "NtQueryInformationProcess");
    assert(nt_open_p && nt_open_t && nt_close && nt_qip);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&] { uint32_t v = 0; assert(ex.ReadU32(ex.Teb() + 0x68, v)); return v; };
    const uint64_t cid = kData + 0x100, out = kData + 0x180, info = kData + 0x200;
    auto set_cid = [&](uint64_t pid, uint64_t tid) { ex.WriteU64(cid, pid); ex.WriteU64(cid + 8, tid); ex.WriteU64(out, 0); };
    auto st32 = [&](uint64_t fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(ex.CallGuest(fn, a)); };
    auto rd = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };

    // NtOpenProcess on this process: a handle that every process-taking syscall accepts, like the pseudo handle.
    set_cid(E::kGuestProcessId, 0);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, cid}) == 0);
    const uint64_t hp = rd(out);
    assert(hp != 0 && hp != ~0ull);
    ex.WriteU32(info + 0x80, 0);
    assert(st32(nt_qip, {hp, 0, info, 0x30, 0}) == 0);
    assert(rd(info + 0x20) == E::kGuestProcessId);
    assert(st32(nt_qip, {~0ull, 0, info, 0x30, 0}) == 0);
    const uint64_t va = ex.VirtualAlloc(0, 0x1000, E::kMemReserve | E::kMemCommit, 0x04);
    assert(va != 0);
    const uint64_t nt_read = FindExport(ex, ntdll, "NtReadVirtualMemory");
    const uint64_t nt_flush = FindExport(ex, ntdll, "NtFlushInstructionCache");
    const uint64_t nt_prot = FindExport(ex, ntdll, "NtProtectVirtualMemory");
    ex.WriteU64(info + 0x40, va);
    ex.WriteU64(info + 0x48, 0x1000);
    assert(st32(nt_read, {hp, va, info + 0x100, 8, 0}) == 0);
    assert(st32(nt_flush, {hp, va, 0x100}) == 0);
    assert(st32(nt_prot, {hp, info + 0x40, info + 0x48, 0x02, info + 0x50}) == 0);
    assert(st32(nt_close, {hp}) == 0);
    assert(st32(nt_close, {hp}) == 0xC0000008u);             // closed: no longer a process handle
    assert(st32(nt_qip, {hp, 0, info, 0x30, 0}) == 0xC0000008u);

    // System (PID 4): ACCESS_DENIED; unknown or idle PID: INVALID_PARAMETER; bad pointers / missing ClientId.
    set_cid(4, 0);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, cid}) == 0xC0000022u && rd(out) == 0);
    set_cid(0x7777, 0);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, cid}) == 0xC000000Du && rd(out) == 0);
    set_cid(0, 0);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, cid}) == 0xC000000Du);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, 0}) == 0xC000000Du);
    assert(st32(nt_open_p, {0, 0x1FFFFF, 0, cid}) == 0xC0000005u);

    // NtOpenThread: the current thread (usable as a thread handle), an unknown id.
    set_cid(E::kGuestProcessId, ex.CurrentThreadId());
    assert(st32(nt_open_t, {out, 0x1FFFFF, 0, cid}) == 0);
    const uint64_t ht = rd(out);
    assert(ht != 0 && call("GetThreadId", {ht}) == ex.CurrentThreadId());
    assert(st32(nt_close, {ht}) == 0);
    set_cid(E::kGuestProcessId, 0x9998);
    assert(st32(nt_open_t, {out, 0x1FFFFF, 0, cid}) == 0xC000000Du && rd(out) == 0);
    assert(st32(nt_open_t, {out, 0x1FFFFF, 0, 0}) == 0xC000000Du);

    // Win32 OpenProcess / OpenThread.
    const uint64_t wp = call("OpenProcess", {0x1FFFFF, 0, E::kGuestProcessId});
    assert(wp != 0);
    assert(st32(nt_qip, {wp, 0, info, 0x30, 0}) == 0);
    assert(call("CloseHandle", {wp}) == 1);
    assert(call("OpenProcess", {0x1FFFFF, 0, 4}) == 0 && last_error() == 5);
    assert(call("OpenProcess", {0x1FFFFF, 0, 0x7777}) == 0 && last_error() == 87);
    const uint64_t wt = call("OpenThread", {0x1FFFFF, 0, ex.CurrentThreadId()});
    assert(wt != 0 && call("GetThreadId", {wt}) == ex.CurrentThreadId());
    assert(call("CloseHandle", {wt}) == 1);
    assert(call("OpenThread", {0x1FFFFF, 0, 0x9998}) == 0 && last_error() == 87);

    std::cout << "[x64_hybrid] NtOpenProcess/NtOpenThread + OpenProcess/OpenThread: self, System denied, unknown ids, handle reuse OK" << std::endl;
}

// NtGetContextThread / NtSetContextThread / GetThreadContext / SetThreadContext (Lote 48): ContextFlags select the sections,
// the current thread (-2) reports the caller's state, another thread its saved CPU, DR0-DR7 round trip, errors as on Windows.
void TestThreadContext() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_get = FindExport(ex, ntdll, "NtGetContextThread");
    const uint64_t nt_set = FindExport(ex, ntdll, "NtSetContextThread");
    const uint64_t nt_close = FindExport(ex, ntdll, "NtClose");
    assert(nt_get && nt_set && nt_close);
    auto st32 = [&](uint64_t fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(ex.CallGuest(fn, a)); };
    auto k32 = [&](const char* fn, const char* dll, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&] { uint32_t v = 0; assert(ex.ReadU32(ex.Teb() + 0x68, v)); return v; };
    const uint64_t buf = ex.VirtualAlloc(0, 0x2000, E::kMemReserve | E::kMemCommit, 0x04);
    assert(buf != 0);
    const uint64_t ctx = buf, ctx2 = buf + 0x800;
    constexpr uint64_t kSelf = ~0ull - 1;
    constexpr uint32_t kAmd = 0x100000, kCtl = kAmd | 1, kInt = kAmd | 2, kSeg = kAmd | 4, kFlt = kAmd | 8, kDbg = kAmd | 0x10;
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    auto rd32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto rd16 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return static_cast<uint16_t>(v); };
    auto clear = [&](uint64_t at, uint32_t flags) {
        for (uint32_t o = 0; o < 0x4D0; o += 8) ex.WriteU64(at + o, 0xCCCCCCCCCCCCCCCCull);
        ex.WriteU32(at + 0x30, flags);
    };

    // 1. The current thread, section by section.
    ex.Cpu().gpr[X64CpuState::R12] = 0x1212121212121212ull;
    ex.Cpu().gpr[X64CpuState::R15] = 0x1515151515151515ull;
    clear(ctx, kCtl | kInt);
    assert(st32(nt_get, {kSelf, ctx}) == 0);
    assert(rd32(ctx + 0x30) == (kCtl | kInt));
    assert(rd64(ctx + 0x78 + 8 * X64CpuState::R12) == 0x1212121212121212ull && rd64(ctx + 0x78 + 8 * X64CpuState::R15) == 0x1515151515151515ull);
    assert(rd16(ctx + 0x38) == 0x33 && rd16(ctx + 0x42) == 0x2B && (rd32(ctx + 0x44) & 0x200)); // SegCs, SegSs, EFlags.IF
    assert(rd64(ctx + 0x98) != 0 && rd64(ctx + 0xF8) != 0);                                      // Rsp, Rip
    assert(rd64(ctx + 0x48) == 0xCCCCCCCCCCCCCCCCull && rd16(ctx + 0x3A) == 0xCCCC);            // DR / segments untouched
    clear(ctx, kSeg);
    assert(st32(nt_get, {kSelf, ctx}) == 0);
    assert(rd16(ctx + 0x3A) == 0x2B && rd16(ctx + 0x3C) == 0x2B && rd16(ctx + 0x3E) == 0x53 && rd16(ctx + 0x40) == 0x2B);
    assert(rd64(ctx + 0x78) == 0xCCCCCCCCCCCCCCCCull && rd64(ctx + 0xF8) == 0xCCCCCCCCCCCCCCCCull);
    clear(ctx, kFlt);
    assert(st32(nt_get, {kSelf, ctx}) == 0);
    assert(rd32(ctx + 0x34) == rd32(ctx + 0x118) && rd32(ctx + 0x34) != 0xCCCCCCCC && rd16(ctx + 0x100) == 0x027F);
    clear(ctx, kDbg);
    assert(st32(nt_get, {kSelf, ctx}) == 0);
    for (uint32_t o : {0x48, 0x50, 0x58, 0x60, 0x68, 0x70}) assert(rd64(ctx + o) == 0); // Dr0-Dr3, Dr6, Dr7
    clear(ctx, kCtl | kInt | kSeg | kFlt | kDbg); // CONTEXT_ALL minus nothing
    assert(st32(nt_get, {kSelf, ctx}) == 0 && rd64(ctx + 0x48) == 0 && rd16(ctx + 0x3E) == 0x53);
    clear(ctx, 0x1); // without the architecture bit no section is complete: the CONTEXT is left alone
    assert(st32(nt_get, {kSelf, ctx}) == 0 && rd64(ctx + 0x78) == 0xCCCCCCCCCCCCCCCCull);

    // 2. Another thread (created suspended): Get / Set round trip, debug registers included.
    const uint64_t h = k32("CreateThread", "kernel32.dll", {0, 0, kCode, 0, 4, 0});
    assert(h != 0);
    clear(ctx, kCtl | kInt | kFlt | kDbg);
    assert(st32(nt_get, {h, ctx}) == 0 && rd64(ctx + 0x48) == 0 && rd64(ctx + 0x70) == 0);
    clear(ctx2, kCtl | kInt | kFlt | kDbg);
    for (int r = 0; r < 16; ++r) ex.WriteU64(ctx2 + 0x78 + 8 * r, 0xA000 + r);
    ex.WriteU64(ctx2 + 0x98, 0x70000000ull);            // Rsp
    ex.WriteU64(ctx2 + 0xF8, 0x40001234ull);            // Rip
    ex.WriteU32(ctx2 + 0x44, 0x246);                    // EFlags
    ex.WriteU32(ctx2 + 0x34, 0x1F80);                   // MxCsr
    for (int x = 0; x < 32; ++x) ex.WriteU64(ctx2 + 0x1A0 + 8 * x, 0xB000 + x);
    const uint64_t drv[6] = {0x1000, 0x2000, 0x3000, 0x4000, 0xFFFF0FF0, 0x455};
    const uint32_t dro[6] = {0x48, 0x50, 0x58, 0x60, 0x68, 0x70};
    for (int i = 0; i < 6; ++i) ex.WriteU64(ctx2 + dro[i], drv[i]);
    assert(st32(nt_set, {h, ctx2}) == 0);
    clear(ctx, kCtl | kInt | kFlt | kDbg);
    assert(st32(nt_get, {h, ctx}) == 0);
    for (int r = 0; r < 16; ++r) {
        if (r == X64CpuState::RSP) assert(rd64(ctx + 0x98) == 0x70000000ull);
        else assert(rd64(ctx + 0x78 + 8 * r) == 0xA000u + r);
    }
    assert(rd64(ctx + 0xF8) == 0x40001234ull && rd32(ctx + 0x44) == 0x246 && rd32(ctx + 0x34) == 0x1F80);
    for (int x = 0; x < 32; x += 2) assert(rd64(ctx + 0x1A0 + 8 * x) == 0xB000u + x); // low halves of Xmm0-15 (YMM uppers are not saved)
    for (int i = 0; i < 6; ++i) assert(rd64(ctx + dro[i]) == drv[i]);
    // A Set with only CONTEXT_INTEGER keeps Rip / Rsp / DR.
    clear(ctx2, kInt);
    for (int r = 0; r < 16; ++r) ex.WriteU64(ctx2 + 0x78 + 8 * r, 0xC000 + r);
    assert(st32(nt_set, {h, ctx2}) == 0);
    clear(ctx, kCtl | kInt | kDbg);
    assert(st32(nt_get, {h, ctx}) == 0);
    assert(rd64(ctx + 0x78) == 0xC000 && rd64(ctx + 0xF8) == 0x40001234ull && rd64(ctx + 0x98) == 0x70000000ull && rd64(ctx + 0x68) == drv[4]);
    // kernel32 / kernelbase wrappers over the same helpers.
    clear(ctx, kInt | kDbg);
    assert(k32("GetThreadContext", "kernel32.dll", {h, ctx}) == 1 && rd64(ctx + 0x78) == 0xC000 && rd64(ctx + 0x70) == drv[5]);
    clear(ctx2, kDbg);
    for (int i = 0; i < 6; ++i) ex.WriteU64(ctx2 + dro[i], 0);
    assert(k32("SetThreadContext", "kernelbase.dll", {h, ctx2}) == 1);
    clear(ctx, kDbg);
    assert(k32("GetThreadContext", "kernelbase.dll", {h, ctx}) == 1);
    for (int i = 0; i < 6; ++i) assert(rd64(ctx + dro[i]) == 0);

    // 3. Errors: invalid / closed handle, NULL or unwritable CONTEXT, wrong object type.
    assert(st32(nt_get, {0x7777770, ctx}) == 0xC0000008u && st32(nt_set, {0x7777770, ctx}) == 0xC0000008u);
    assert(st32(nt_get, {h, 0}) == 0xC0000005u && st32(nt_set, {h, 0}) == 0xC0000005u);
    assert(st32(nt_get, {h, 0x10}) == 0xC0000005u && st32(nt_set, {kSelf, 0x10}) == 0xC0000005u);
    assert(st32(nt_get, {h, 0x123456780000ull}) == 0xC0000005u && st32(nt_set, {h, 0x123456780000ull}) == 0xC0000005u); // unmapped CONTEXT
    assert(k32("GetThreadContext", "kernel32.dll", {0x7777770, ctx}) == 0 && last_error() == 6);
    assert(k32("SetThreadContext", "kernel32.dll", {0x7777770, ctx}) == 0 && last_error() == 6);
    assert(k32("GetThreadContext", "kernel32.dll", {h, 0}) == 0 && last_error() == 998);
    assert(k32("SetThreadContext", "kernelbase.dll", {h, 0x10}) == 0 && last_error() == 998);
    assert(st32(nt_close, {h}) == 0);
    assert(st32(nt_get, {h, ctx}) == 0xC0000008u && st32(nt_set, {h, ctx}) == 0xC0000008u);
    assert(k32("GetThreadContext", "kernel32.dll", {h, ctx}) == 0 && last_error() == 6);
    const uint64_t ev = k32("CreateEventW", "kernel32.dll", {0, 1, 0, 0});
    assert(ev != 0 && st32(nt_get, {ev, ctx}) == 0xC0000024u); // STATUS_OBJECT_TYPE_MISMATCH
    std::cout << "[x64_hybrid] NtGet/SetContextThread + Get/SetThreadContext: sections, self and other thread, DR0-DR7 round trip, errors OK" << std::endl;
}

void TestSetInformationProcess() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_set = FindExport(ex, ntdll, "NtSetInformationProcess");
    const uint64_t nt_qip = FindExport(ex, ntdll, "NtQueryInformationProcess");
    const uint64_t nt_close = FindExport(ex, ntdll, "NtClose");
    const uint64_t nt_open_p = FindExport(ex, ntdll, "NtOpenProcess");
    assert(nt_set && nt_qip && nt_close && nt_open_p);
    const uint64_t cur = ~0ull, buf = kData + 0x300, q = kData + 0x400;
    auto st32 = [&](uint64_t fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(ex.CallGuest(fn, a)); };
    auto set = [&](uint64_t h, uint64_t cls, uint32_t len, uint64_t p = 0) { return st32(nt_set, {h, cls, p ? p : buf, len}); };
    auto qry = [&](uint64_t cls, uint32_t len) { return st32(nt_qip, {cur, cls, q, len, 0}); };
    auto rd32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    auto w32 = [&](size_t o, uint32_t v) { ex.WriteU32(buf + o, v); };
    auto w64 = [&](size_t o, uint64_t v) { ex.WriteU64(buf + o, v); };
    const uint32_t kLen = 0xC0000004, kAv = 0xC0000005, kBadH = 0xC0000008, kBadP = 0xC000000D, kPriv = 0xC0000061,
                   kDenied = 0xC0000022, kClass = 0xC0000003;

    // ProcessInstrumentationCallback (0x28): the 16-byte struct (what AoMRT_s.exe sends) and the 8-byte pointer form.
    w32(0, 0); w32(4, 0); w64(8, 0x14011aecc);
    assert(set(cur, 0x28, 16) == 0);
    assert(qry(0x28, 16) == 0 && rd32(q) == 0 && rd64(q + 8) == 0x14011aecc);
    assert(qry(0x28, 8) == kLen);
    w64(0, 0x1234000);
    assert(set(cur, 0x28, 8) == 0 && qry(0x28, 16) == 0 && rd64(q + 8) == 0x1234000);
    w32(0, 0); w64(8, 0);                                  // a null callback clears it
    assert(set(cur, 0x28, 16) == 0 && qry(0x28, 16) == 0 && rd64(q + 8) == 0);
    w32(0, 1); w64(8, 0x1000);                             // Version 1 (WoW64) does not exist for a native x64 process
    assert(set(cur, 0x28, 16) == kBadP);
    w32(0, 0); w64(8, 0xFFFF800000000000ull);              // kernel-range callback
    assert(set(cur, 0x28, 16) == kBadP);
    assert(set(cur, 0x28, 12) == kLen && set(cur, 0x28, 0) == kLen && set(cur, 0x28, 24) == kLen);
    assert(qry(0x28, 16) == 0 && rd64(q + 8) == 0);        // failed sets did not change it

    // Handle, buffer and class validation.
    w32(0, 0); w64(8, 0);
    assert(set(0x7777, 0x28, 16) == kBadH);
    assert(set(0, 0x28, 16) == kBadH);
    assert(set(cur, 0x28, 16, 0) == 0);
    assert(st32(nt_set, {cur, 0x28, 0, 16}) == kAv);       // null buffer
    assert(st32(nt_set, {cur, 0x28, 0xFFFF800000001000ull, 16}) == kAv);
    assert(st32(nt_set, {cur, 0x28, 0x10, 16}) == kAv);    // unmapped
    assert(set(cur, 0, 0x30) == kClass);                   // ProcessBasicInformation is query-only
    assert(set(cur, 7, 8) == kClass);
    assert(set(cur, 0x7F, 4) == kClass);
    assert(set(cur, 0x28 | 0x100000000ull, 16) == 0);      // only the low 32 bits of the class count? (upper bits ignored)

    // A Process handle (NtOpenProcess on ourselves) is accepted; once closed it is not.
    const uint64_t cid = kData + 0x100, out = kData + 0x180;
    ex.WriteU64(cid, E::kGuestProcessId); ex.WriteU64(cid + 8, 0); ex.WriteU64(out, 0);
    assert(st32(nt_open_p, {out, 0x1FFFFF, 0, cid}) == 0);
    const uint64_t hp = rd64(out);
    w32(0, 0x5); assert(set(hp, 0x0C, 4) == 0);
    assert(qry(0x0C, 4) == 0 && rd32(q) == 5);             // the state is the process's, not the handle's
    assert(st32(nt_close, {hp}) == 0);
    assert(set(hp, 0x0C, 4) == kBadH);

    // ProcessDefaultHardErrorMode (0x0C)
    w32(0, 0); assert(set(cur, 0x0C, 4) == 0 && qry(0x0C, 4) == 0 && rd32(q) == 0);
    w32(0, 7); assert(set(cur, 0x0C, 4) == 0 && qry(0x0C, 4) == 0 && rd32(q) == 7);
    assert(set(cur, 0x0C, 8) == kLen && set(cur, 0x0C, 1) == kLen);

    // ProcessEnableAlignmentFaultFixup (0x11): BOOLEAN
    ex.WriteU32(buf, 0); ex.WriteU32(q, 0xFFFFFFFF);
    w32(0, 0x00000100);                                    // first byte 0 -> FALSE
    assert(set(cur, 0x11, 1) == 0 && qry(0x11, 1) == 0 && (rd32(q) & 0xFF) == 0);
    w32(0, 0x00000002);                                    // any non-zero -> TRUE (normalised)
    assert(set(cur, 0x11, 1) == 0 && qry(0x11, 1) == 0 && (rd32(q) & 0xFF) == 1);
    assert(set(cur, 0x11, 4) == kLen);

    // ProcessPriorityClass (0x12): {Foreground, PriorityClass}
    w32(0, 0x0301);                                        // Foreground=1, Class=3 (HIGH)
    assert(set(cur, 0x12, 2) == 0 && qry(0x12, 2) == 0 && (rd32(q) & 0xFFFF) == 0x0301);
    w32(0, 0x0500); assert(set(cur, 0x12, 2) == 0 && qry(0x12, 2) == 0 && (rd32(q) & 0xFFFF) == 0x0500);
    w32(0, 0x0400); assert(set(cur, 0x12, 2) == kPriv);    // REALTIME needs SeIncreaseBasePriorityPrivilege
    w32(0, 0x0700); assert(set(cur, 0x12, 2) == kBadP);
    w32(0, 0x0000); assert(set(cur, 0x12, 2) == kBadP);    // UNKNOWN
    assert(set(cur, 0x12, 4) == kLen && qry(0x12, 2) == 0 && (rd32(q) & 0xFFFF) == 0x0500);

    // ProcessAffinityMask (0x15)
    assert(qry(0x15, 8) == 0);
    const uint64_t all = rd64(q);
    assert(all != 0);
    w64(0, 0); assert(set(cur, 0x15, 8) == kBadP);
    w64(0, ~all); assert(set(cur, 0x15, 8) == kBadP);      // processors that do not exist (when the mask is not full)
    w64(0, 1); assert(set(cur, 0x15, 8) == 0 && qry(0x15, 8) == 0 && rd64(q) == 1);
    w64(0, all); assert(set(cur, 0x15, 8) == 0 && qry(0x15, 8) == 0 && rd64(q) == all);
    assert(set(cur, 0x15, 4) == kLen);

    // ProcessPriorityBoost (0x16)
    w32(0, 1); assert(set(cur, 0x16, 4) == 0 && qry(0x16, 4) == 0 && rd32(q) == 1);
    w32(0, 0x80); assert(set(cur, 0x16, 4) == 0 && qry(0x16, 4) == 0 && rd32(q) == 1);
    w32(0, 0); assert(set(cur, 0x16, 4) == 0 && qry(0x16, 4) == 0 && rd32(q) == 0);
    assert(set(cur, 0x16, 2) == kLen);

    // ProcessBreakOnTermination (0x1D): enabling needs SeDebugPrivilege (not in this token); disabling is fine
    w32(0, 1); assert(set(cur, 0x1D, 4) == kPriv);
    w32(0, 0); assert(set(cur, 0x1D, 4) == 0 && qry(0x1D, 4) == 0 && rd32(q) == 0);
    assert(set(cur, 0x1D, 1) == kLen);

    // ProcessExecuteFlags (0x22)
    assert(qry(0x22, 4) == 0 && rd32(q) == 1);
    w32(0, 0x3); assert(set(cur, 0x22, 4) == kBadP);       // DISABLE | ENABLE
    w32(0, 0x80); assert(set(cur, 0x22, 4) == kBadP);      // unknown bit
    w32(0, 0x2); assert(set(cur, 0x22, 4) == 0 && qry(0x22, 4) == 0 && rd32(q) == 2);
    w32(0, 0x1 | 0x8); assert(set(cur, 0x22, 4) == 0);     // PERMANENT
    w32(0, 0x2); assert(set(cur, 0x22, 4) == kDenied && qry(0x22, 4) == 0 && rd32(q) == 9);

    // ProcessMitigationPolicy (0x34): {Policy, Flags}
    w32(0, 15); w32(4, 1); assert(set(cur, 0x34, 8) == kBadP);
    w32(0, 0); w32(4, 1); assert(set(cur, 0x34, 8) == kBadP);  // DEP is ProcessExecuteFlags's
    w32(0, 6); w32(4, 1); assert(set(cur, 0x34, 8) == 0);      // ControlFlowGuard on
    w32(0, 6); w32(4, 0); assert(set(cur, 0x34, 8) == kDenied); // a mitigation that is on cannot be turned off
    w32(0, 6); w32(4, 3); assert(set(cur, 0x34, 8) == 0);
    w32(0, 2); w32(4, 0); assert(set(cur, 0x34, 8) == 0);      // off stays off
    assert(set(cur, 0x34, 4) == kLen && set(cur, 0x34, 12) == kLen);

    // ProcessPowerThrottlingState (0x4D): {Version=1, ControlMask, StateMask}
    w32(0, 1); w32(4, 1); w32(8, 1); assert(set(cur, 0x4D, 12) == 0);
    assert(qry(0x4D, 12) == 0 && rd32(q) == 1 && rd32(q + 4) == 1 && rd32(q + 8) == 1);
    w32(0, 1); w32(4, 0); w32(8, 0); assert(set(cur, 0x4D, 12) == 0 && qry(0x4D, 12) == 0 && rd32(q + 4) == 1 && rd32(q + 8) == 1);
    w32(0, 1); w32(4, 1); w32(8, 0); assert(set(cur, 0x4D, 12) == 0 && qry(0x4D, 12) == 0 && rd32(q + 8) == 0);
    w32(0, 2); w32(4, 1); w32(8, 1); assert(set(cur, 0x4D, 12) == kBadP);   // Version
    w32(0, 1); w32(4, 8); w32(8, 0); assert(set(cur, 0x4D, 12) == kBadP);   // unknown control bit
    w32(0, 1); w32(4, 1); w32(8, 2); assert(set(cur, 0x4D, 12) == kBadP);   // state bit outside the control mask
    assert(set(cur, 0x4D, 8) == kLen);

    // ProcessWorkingSetWatch (15): NULL/0 enables tracking; a second call is STATUS_PORT_ALREADY_SET
    const uint32_t kUnsucc = 0xC0000001, kAlready = 0xC0000048, kNoMore = 0x8000001A;
    assert(qry(15, 16) == kUnsucc && qry(42, 32) == kUnsucc);            // not enabled yet
    assert(st32(nt_set, {0x7777, 15, 0, 0}) == kBadH);
    assert(st32(nt_set, {cur, 15, 0, 0}) == 0);
    assert(st32(nt_set, {cur, 15, 0, 0}) == kAlready);
    assert(qry(15, 16) == kNoMore && qry(42, 32) == kNoMore);
    assert(qry(15, 8) == kLen && qry(42, 16) == kLen);
    assert(st32(nt_qip, {0x7777, 15, q, 16, 0}) == kBadH);

    std::cout << "[x64_hybrid] NtSetInformationProcess: callback, hard error, alignment, priority, affinity, boost, break-on-term, execute flags, mitigation, power throttling, validation OK" << std::endl;
}

void TestQueryVirtualMemoryClasses() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    const uint64_t ntdll = ex.LoaderModuleBase("ntdll.dll");
    const uint64_t nt_q = FindExport(ex, ntdll, "NtQueryVirtualMemory");
    assert(nt_q);
    const uint64_t cur = ~0ull, buf = kData + 0x800, ret = kData + 0x7F0;
    auto st32 = [&](std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(ex.CallGuest(nt_q, a)); };
    auto rd32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };
    const uint32_t kLen = 0xC0000004, kAv = 0xC0000005, kBadH = 0xC0000008, kBadP = 0xC000000D, kInvAddr = 0xC0000141;
    const uint64_t priv = ex.VirtualAlloc(0, 0x4000, E::kMemCommit | E::kMemReserve, 0x04); // PAGE_READWRITE
    const uint64_t resv = ex.VirtualAlloc(0, 0x2000, E::kMemReserve, 0x04);
    assert(priv && resv);
    assert(ex.VirtualProtect(priv + 0x1000, 0x1000, 0x02, nullptr));  // page 1 READONLY
    const uint64_t kUnmapped = 0x70000000000ull;
    auto ws = [&](std::initializer_list<uint64_t> addrs, uint32_t len = 0) {
        size_t i = 0;
        for (uint64_t a : addrs) { ex.WriteU64(buf + 16 * i, a); ex.WriteU64(buf + 16 * i + 8, 0xDEADBEEFull); ++i; }
        ex.WriteU64(ret, 0);
        return st32({cur, 0, 4, buf, len ? len : static_cast<uint32_t>(16 * addrs.size()), ret});
    };

    // Class 4: image (a loader module; the synthetic setup has no main PE) (headers read-only, shared), private RW, private RO, reserved, unmapped.
    assert(ws({ntdll, priv, priv + 0x1000, resv, kUnmapped}) == 0);
    assert(rd64(ret) == 80);
    for (int i = 0; i < 5; ++i) assert(rd64(buf + 16 * i) == (i == 0 ? ntdll : i == 1 ? priv : i == 2 ? priv + 0x1000 : i == 3 ? resv : kUnmapped));
    const uint64_t a_img = rd64(buf + 8), a_rw = rd64(buf + 24), a_ro = rd64(buf + 40);
    assert((a_img & 1) && ((a_img >> 1) & 7) == 1 && ((a_img >> 4) & 0x7FF) == 0x02 && ((a_img >> 15) & 1) && ((a_img >> 30) & 1));
    assert(a_rw == (1ull | (1ull << 1) | (0x04ull << 4)));            // Valid, ShareCount 1, PAGE_READWRITE, not shared
    assert(a_ro == (1ull | (1ull << 1) | (0x02ull << 4)));
    assert(rd64(buf + 56) == 0 && rd64(buf + 72) == 0);               // reserved and unmapped: all zero
    assert(((a_rw >> 16) & 0x3F) == 0 && !((a_rw >> 22) & 1) && !((a_rw >> 23) & 1));
    // The same page twice gives the same attributes; the address within the page is kept as given.
    assert(ws({priv + 0x123, priv + 0x123}) == 0 && rd64(buf) == priv + 0x123 && rd64(buf + 8) == a_rw && rd64(buf + 24) == a_rw);
    // A decommitted page is not valid.
    assert(ex.VirtualFree(priv + 0x2000, 0x1000, E::kMemDecommit));
    assert(ws({priv + 0x2000}) == 0 && rd64(buf + 8) == 0);
    // Length: 0, 8, 17, 31 are mismatches; 32 is two entries.
    assert(ws({priv}, 0) == 0); // helper maps 0 to the natural length; test explicit lengths below
    for (uint32_t bad : {0u, 8u, 15u, 17u, 31u}) assert(st32({cur, 0, 4, buf, bad, 0}) == kLen);
    assert(st32({cur, 0, 4, buf, 32, ret}) == 0 && rd64(ret) == 32);
    // Buffer and handle.
    assert(st32({cur, 0, 4, 0, 16, 0}) == kAv);
    assert(st32({cur, 0, 4, 0xFFFF800000001000ull, 16, 0}) == kAv);
    assert(st32({0x7777, 0, 4, buf, 16, 0}) == kBadH);
    assert(st32({0, 0, 4, buf, 16, 0}) == kBadH);
    assert(st32({cur, 0, 4, buf, 16, 0}) == 0);                       // ReturnLength is optional

    // Class 3: MemoryRegionInformation.
    ex.WriteU64(ret, 0);
    assert(st32({cur, priv + 0x1000, 3, buf, 48, ret}) == 0 && rd64(ret) == 48);
    assert(rd64(buf) == priv && rd32(buf + 8) == 0x04 && (rd32(buf + 12) & 1) && rd64(buf + 16) == 0x4000 && rd64(buf + 24) == 0x3000);
    assert(st32({cur, priv, 3, buf, 47, 0}) == kLen);
    assert(st32({cur, kUnmapped, 3, buf, 48, 0}) == kInvAddr);
    assert(st32({cur, resv, 3, buf, 48, 0}) == 0 && rd64(buf + 16) == 0x2000 && rd64(buf + 24) == 0);
    assert(st32({cur, ntdll, 3, buf, 48, 0}) == 0 && rd64(buf) == ntdll && (rd32(buf + 12) & 4) && !(rd32(buf + 12) & 1) && rd64(buf + 16) == E::kModuleSlot);
    assert(st32({0x7777, priv, 3, buf, 48, 0}) == kBadH);

    // Class 6: MemoryImageInformation.
    assert(st32({cur, ntdll + 0x10, 6, buf, 24, ret}) == 0 && rd64(ret) == 24 && rd32(buf + 16) == 0);
    assert(st32({cur, ntdll + 0x20, 6, buf, 24, 0}) == 0 && rd64(buf) == ntdll && rd64(buf + 8) == E::kModuleSlot);
    assert(st32({cur, priv, 6, buf, 24, 0}) == kInvAddr);
    assert(st32({cur, kUnmapped, 6, buf, 24, 0}) == kInvAddr);
    assert(st32({cur, ntdll, 6, buf, 23, 0}) == kLen);
    assert(st32({0x7777, ntdll, 6, buf, 24, 0}) == kBadH);
    (void)kBadP;

    std::cout << "[x64_hybrid] NtQueryVirtualMemory: working set ex (image, private RW/RO, reserved, unmapped, lengths, handle), region and image information OK" << std::endl;
}

void TestProcessTokenAndSid() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("advapi32.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto last_error = [&] { uint32_t v = 0; assert(ex.ReadU32(ex.Teb() + 0x68, v)); return v; };
    const uint64_t ph = kData + 0x100, buf = kData + 0x200, retlen = kData + 0x180;
    auto rd32 = [&](uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; };
    auto rd64 = [&](uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; };

    // OpenProcessToken: pseudo handle and a Process handle; bad handle / null pointer.
    ex.WriteU64(ph, 0);
    assert(call("OpenProcessToken", {~0ull, 8, ph}) == 1);
    const uint64_t tok = rd64(ph);
    assert(tok != 0 && tok != ~0ull);
    const uint64_t proc = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", "OpenProcess"), {0x1FFFFF, 0, E::kGuestProcessId});
    assert(proc != 0 && call("OpenProcessToken", {proc, 8, ph}) == 1);
    const uint64_t tok2 = rd64(ph);
    assert(tok2 != 0 && tok2 != tok);
    assert(call("CloseHandle", {tok2}) == 1 && call("CloseHandle", {proc}) == 1);
    assert(call("OpenProcessToken", {0x7777, 8, ph}) == 0 && last_error() == 6);
    assert(call("OpenProcessToken", {~0ull, 8, 0}) == 0 && last_error() == 87);
    assert(call("OpenThreadToken", {~1ull, 8, 1, ph}) == 0 && last_error() == 1008);

    // GetTokenInformation: sizing, then data.
    auto info = [&](uint32_t cls, uint32_t len, uint64_t out) {
        ex.WriteU32(retlen, 0xFFFF);
        return call("GetTokenInformation", {tok, cls, out, len, retlen});
    };
    assert(call("GetTokenInformation", {0x7777, 1, buf, 64, retlen}) == 0 && last_error() == 6);
    assert(call("GetTokenInformation", {tok, 1, buf, 64, 0}) == 0);
    assert(info(1, 0, 0) == 0 && last_error() == 122 && rd32(retlen) == 44);
    assert(info(1, 43, buf) == 0 && last_error() == 122 && rd32(retlen) == 44);
    assert(info(99, 64, buf) == 0 && last_error() == 87);
    assert(info(1, 44, buf) == 1 && rd32(retlen) == 44);
    assert(rd64(buf) == buf + 16 && rd32(buf + 8) == 0);
    const uint64_t user_sid = buf + 16;
    uint8_t hdr[8] = {};
    assert(ex.ReadMem(user_sid, hdr, 8) && hdr[0] == 1 && hdr[1] == 5 && hdr[7] == 5 && hdr[2] == 0);
    assert(rd32(user_sid + 8) == 21 && rd32(user_sid + 12) == 1000 && rd32(user_sid + 16) == 2000 &&
           rd32(user_sid + 20) == 3000 && rd32(user_sid + 24) == 1001);
    const uint64_t out2 = buf + 0x100;
    assert(info(20, 4, out2) == 1 && rd32(retlen) == 4 && rd32(out2) == 0);
    assert(info(18, 4, out2) == 1 && rd32(retlen) == 4 && rd32(out2) == 1);
    assert(info(12, 4, out2) == 1 && rd32(retlen) == 4 && rd32(out2) == 1);
    assert(info(20, 3, out2) == 0 && last_error() == 122 && rd32(retlen) == 4);
    assert(info(25, 0, 0) == 0 && last_error() == 122 && rd32(retlen) == 28);
    assert(info(25, 28, out2) == 1 && rd32(retlen) == 28);
    assert(rd64(out2) == out2 + 16 && rd32(out2 + 8) == 0x60);
    assert(ex.ReadMem(out2 + 16, hdr, 8) && hdr[1] == 1 && hdr[7] == 16 && rd32(out2 + 24) == 8192);

    // SID helpers.
    assert(call("IsValidSid", {user_sid}) == 1 && call("IsValidSid", {out2}) == 0 && call("IsValidSid", {0}) == 0);
    assert(call("GetLengthSid", {user_sid}) == 28 && call("GetLengthSid", {out2 + 16}) == 12);
    assert(call("GetSidSubAuthorityCount", {user_sid}) == user_sid + 1);
    assert(call("GetSidSubAuthority", {user_sid, 4}) == user_sid + 24);
    assert(rd32(call("GetSidSubAuthority", {user_sid, 4})) == 1001);
    assert(call("GetSidSubAuthority", {user_sid, 5}) == 0);
    assert(call("EqualSid", {user_sid, user_sid}) == 1 && call("EqualSid", {user_sid, out2 + 16}) == 0);
    const uint64_t strp = kData + 0x400;
    assert(call("ConvertSidToStringSidW", {user_sid, strp}) == 1);
    std::u16string w;
    for (uint64_t p = rd64(strp);; p += 2) { uint16_t ch = 0; assert(ex.ReadMem(p, &ch, 2)); if (!ch) break; w.push_back(ch); }
    assert(w == u"S-1-5-21-1000-2000-3000-1001");
    assert(call("ConvertSidToStringSidA", {out2 + 16, strp}) == 1);
    std::string a;
    for (uint64_t p = rd64(strp);; ++p) { char ch = 0; assert(ex.ReadMem(p, &ch, 1)); if (!ch) break; a.push_back(ch); }
    assert(a == "S-1-16-8192");
    assert(call("ConvertSidToStringSidA", {out2, strp}) == 0 && last_error() == 1337);
    ex.WriteU32(kData + 0x440, 0xFF);
    assert(call("CheckTokenMembership", {0, user_sid, kData + 0x440}) == 1 && rd32(kData + 0x440) == 0);

    // AllocateAndInitializeSid (S-1-5-32-544) / FreeSid.
    const uint64_t auth = kData + 0x460, sidp = kData + 0x480;
    const uint8_t nt_auth[6] = {0, 0, 0, 0, 0, 5};
    ex.WriteMem(auth, nt_auth, 6);
    assert(call("AllocateAndInitializeSid", {auth, 2, 32, 544, 0, 0, 0, 0, 0, 0, sidp}) == 1);
    const uint64_t sid = rd64(sidp);
    assert(sid != 0 && call("GetLengthSid", {sid}) == 16 && rd32(sid + 8) == 32 && rd32(sid + 12) == 544);
    assert(call("ConvertSidToStringSidA", {sid, strp}) == 1);
    assert(call("FreeSid", {sid}) == 0);

    // Privileges: LookupPrivilegeValueW/A, LookupPrivilegeNameW, AdjustTokenPrivileges.
    const uint64_t luidp = kData + 0x500, namep = kData + 0x540, outn = kData + 0x600, cchp = kData + 0x5C0;
    auto put_w = [&](uint64_t va, const char* s) {
        uint64_t i = 0;
        for (; s[i]; ++i) { const uint16_t ch = static_cast<uint8_t>(s[i]); ex.WriteMem(va + 2 * i, &ch, 2); }
        const uint16_t z = 0; ex.WriteMem(va + 2 * i, &z, 2);
    };
    put_w(namep, "sedebugprivilege"); // case-insensitive
    assert(call("LookupPrivilegeValueW", {0, namep, luidp}) == 1 && rd32(luidp) == 20 && rd32(luidp + 4) == 0 && last_error() == 0);
    ex.WriteMem(namep, "SeChangeNotifyPrivilege", 24);
    assert(call("LookupPrivilegeValueA", {0, namep, luidp}) == 1 && rd32(luidp) == 23);
    put_w(namep, "SeBogusPrivilege");
    assert(call("LookupPrivilegeValueW", {0, namep, luidp}) == 0 && last_error() == 1313);
    assert(call("LookupPrivilegeValueW", {0, 0, luidp}) == 0 && last_error() == 87);
    assert(call("LookupPrivilegeValueW", {0, namep, 0}) == 0 && last_error() == 87);
    ex.WriteU32(luidp, 20); ex.WriteU32(luidp + 4, 0);
    ex.WriteU32(cchp, 4);
    assert(call("LookupPrivilegeNameW", {0, luidp, outn, cchp}) == 0 && last_error() == 122 && rd32(cchp) == 17);
    ex.WriteU32(cchp, 17);
    assert(call("LookupPrivilegeNameW", {0, luidp, outn, cchp}) == 1 && rd32(cchp) == 16);
    std::u16string pn;
    for (uint64_t p = outn;; p += 2) { uint16_t ch = 0; assert(ex.ReadMem(p, &ch, 2)); if (!ch) break; pn.push_back(ch); }
    assert(pn == u"SeDebugPrivilege");
    ex.WriteU32(cchp, 17);
    assert(call("LookupPrivilegeNameA", {0, luidp, outn, cchp}) == 1 && rd32(cchp) == 16);
    ex.WriteU32(luidp, 99);
    assert(call("LookupPrivilegeNameW", {0, luidp, outn, cchp}) == 0 && last_error() == 1313);
    // TOKEN_PRIVILEGES { Count = 1, { LUID 20, Attributes SE_PRIVILEGE_ENABLED } }
    const uint64_t tp = kData + 0x680;
    ex.WriteU32(tp, 1); ex.WriteU32(tp + 4, 20); ex.WriteU32(tp + 8, 0); ex.WriteU32(tp + 12, 2);
    ex.WriteU32(retlen, 0xFFFF);
    assert(call("AdjustTokenPrivileges", {tok, 0, tp, 0, 0, 0}) == 1 && last_error() == 1300);
    assert(call("AdjustTokenPrivileges", {tok, 0, tp, 16, buf, retlen}) == 1 && last_error() == 1300 && rd32(buf) == 0 && rd32(retlen) == 4);
    ex.WriteU32(tp + 4, 23);
    assert(call("AdjustTokenPrivileges", {tok, 0, tp, 0, 0, 0}) == 1 && last_error() == 0);
    assert(call("AdjustTokenPrivileges", {0x7777, 0, tp, 0, 0, 0}) == 0 && last_error() == 6);

    assert(call("CloseHandle", {tok}) == 1);
    assert(info(20, 4, out2) == 0 && last_error() == 6); // closed token
    std::cout << "[x64_hybrid] OpenProcessToken/GetTokenInformation + SID helpers: user, integrity, elevation, session, sizing OK" << std::endl;
}

// kernel32 / ole32 / user32 imports of the old static CRTs in guest DLLs (fmod.dll, bink2w64.dll, BugSplat64.dll).
void TestOldStaticCrtImports() {
    using E = X64HybridExecutor;
    E ex;
    Code c;
    c.Emit({0xC3});
    Setup(ex, c);
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.environment = {"PATH=C:\\Windows", "FOO=bar"};
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto k32 = [&](const char* fn, std::initializer_list<uint64_t> args) { return call("kernel32.dll", fn, args); };
    auto u32 = [&](uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; };
    auto u64 = [&](uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; };
    auto err = [&]() { return u32(E::kTebVa + 0x68); };
    const uint64_t buf = kData + 0x100;

    // environment block: "NAME=value\0...\0\0" on the process heap
    const uint64_t bw = k32("GetEnvironmentStringsW", {});
    std::u16string w;
    for (uint64_t p = bw;; p += 2) { uint16_t ch = 0; assert(ex.ReadMem(p, &ch, 2)); w.push_back(ch); if (w.size() >= 2 && w[w.size() - 1] == 0 && w[w.size() - 2] == 0) break; }
    assert(w.find(u"FOO=bar") != std::u16string::npos && w.find(u"PATH=C:\\Windows") != std::u16string::npos);
    const uint64_t ba = k32("GetEnvironmentStrings", {});
    std::string a;
    for (uint64_t p = ba;; ++p) { char ch = 0; assert(ex.ReadMem(p, &ch, 1)); a.push_back(ch); if (a.size() >= 2 && a[a.size() - 1] == 0 && a[a.size() - 2] == 0) break; }
    assert(a.size() == w.size() && a.find("FOO=bar") != std::string::npos);
    assert(k32("FreeEnvironmentStringsW", {bw}) == 1 && k32("FreeEnvironmentStringsA", {ba}) == 1);

    // Encode / Decode round trip; the encoded value is not the pointer
    const uint64_t ptr = 0x00007FF612345678ull;
    const uint64_t enc = k32("EncodePointer", {ptr});
    assert(enc != ptr && k32("DecodePointer", {enc}) == ptr && call("ntdll.dll", "RtlDecodePointer", {enc}) == ptr);

    // SList: push 2, depth 2, pop LIFO, flush returns the chain
    const uint64_t head = kData + 0x200, e1 = kData + 0x220, e2 = kData + 0x240, e3 = kData + 0x260;
    k32("InitializeSListHead", {head});
    assert(k32("InterlockedPushEntrySList", {head, e1}) == 0 && k32("InterlockedPushEntrySList", {head, e2}) == e1);
    assert(k32("QueryDepthSList", {head}) == 2 && u64(e2) == e1);
    assert(k32("InterlockedPopEntrySList", {head}) == e2 && k32("QueryDepthSList", {head}) == 1);
    k32("InterlockedPushEntrySList", {head, e3});
    assert(k32("InterlockedFlushSList", {head}) == e3 && u64(e3) == e1 && k32("QueryDepthSList", {head}) == 0);
    assert(k32("InterlockedFlushSList", {head}) == 0 && k32("InterlockedPopEntrySList", {head}) == 0);

    // HeapSetInformation: LFH (2) and termination-on-corruption succeed; other values / classes fail
    ex.WriteU32(buf, 2);
    assert(k32("HeapSetInformation", {0, 0, buf, 4}) == 1);
    ex.WriteU32(buf, 0);
    assert(k32("HeapSetInformation", {0, 0, buf, 4}) == 0 && err() == 87);
    assert(k32("HeapSetInformation", {0, 1, 0, 0}) == 1);
    assert(k32("HeapSetInformation", {0, 7, 0, 0}) == 0 && err() == 87);

    assert(k32("SetHandleCount", {40}) == 40);
    ex.WriteU32(buf, 0xAAAAAAAA);
    k32("GetStartupInfoA", {buf});
    assert(u32(buf) == 104 && u32(buf + 0x3C) == 0); // cb, dwFlags

    // RtlPcToFileHeader: inside the main image -> its base; elsewhere -> NULL
    const uint64_t img = ex.ImageBase();
    if (img) {
        assert(k32("RtlPcToFileHeader", {img + 0x10, buf}) == img && u64(buf) == img);
    }
    assert(k32("RtlPcToFileHeader", {0x10, buf}) == 0 && u64(buf) == 0);

    // console calls of a process without a console
    assert(k32("WriteConsoleW", {0x1234, buf, 1, 0, 0}) == 0 && err() == 6);
    assert(k32("ReadConsoleW", {0x1234, buf, 1, 0, 0}) == 0 && err() == 6);

    // GetTopWindow: no top-level windows yet; an invalid handle fails
    assert(call("user32.dll", "GetTopWindow", {0}) == 0);
    assert(call("user32.dll", "GetTopWindow", {0xDEAD0}) == 0 && err() == 1400);

    // PropVariantClear: LPWSTR freed (CoTaskMem), PROPVARIANT zeroed; vectors are pending
    const uint64_t pv = kData + 0x300;
    const uint64_t str = call("ole32.dll", "CoTaskMemAlloc", {16});
    assert(str);
    ex.WriteU32(pv, 31); // VT_LPWSTR
    ex.WriteU64(pv + 8, str);
    assert(call("ole32.dll", "PropVariantClear", {pv}) == 0 && u64(pv) == 0 && u64(pv + 8) == 0);
    ex.WriteU32(pv, 0x1003); // VT_VECTOR | VT_I4
    assert(call("ole32.dll", "PropVariantClear", {pv}) == 0x80020008u);
    assert(call("ole32.dll", "PropVariantClear", {0}) == 0);
    std::cout << "[x64_hybrid] old static CRT imports (GetCPInfo, LCMapString, environment block, Encode/DecodePointer, SList, "
                 "HeapSetInformation, RtlPcToFileHeader, console, GetTopWindow, PropVariantClear) OK" << std::endl;
}

} // namespace loc

// ---- UCRT string imports of AoMRT_s.exe (strtok family, wcsspn, wcspbrk, strcoll, wcscoll) ----
namespace crtstr {

constexpr uint64_t kS = kPfStr, kD = kPfStr + 0x200, kS2 = kPfStr + 0x400, kCtx = kPfStruct;

std::string Narrow(PfHarness& h, int r) { return r ? h.ex.ReadCString(static_cast<uint32_t>(r), 256) : "<null>"; }
std::string Wide(PfHarness& h, int r) {
    if (!r) return "<null>";
    std::string a;
    for (uint64_t va = static_cast<uint32_t>(r);; va += 2) {
        uint16_t c = 0;
        assert(h.ex.ReadMem(va, &c, 2));
        if (!c) break;
        a.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return a;
}

void TestStrtokFamily() {
    PfHarness h;
    auto tok = [&](uint64_t s, uint64_t d) { return Narrow(h, h.Call("strtok", {s, d})); };
    auto toks = [&](uint64_t s, uint64_t d, uint64_t ctx) { return Narrow(h, h.Call("strtok_s", {s, d, ctx})); };
    auto wtok = [&](const char* name, uint64_t s, uint64_t d, uint64_t ctx) { return Wide(h, h.Call(name, {s, d, ctx})); };

    // strtok: leading and consecutive delimiters are skipped, tokens are NUL-terminated in place, NULL continues.
    h.PutA(kD, ",; ");
    assert(tok(0, kD) == "<null>");                 // no previous scan on this thread
    h.PutA(kS, "  ,a,,b;;c  ");
    assert(tok(kS, kD) == "a");
    assert(h.ex.ReadCString(kS + 3, 8) == "a");     // the delimiter after "a" became a NUL
    assert(tok(0, kD) == "b");
    assert(tok(0, kD) == "c");
    assert(tok(0, kD) == "<null>");
    assert(tok(0, kD) == "<null>");                 // stays exhausted
    // A new string restarts the scan; the delimiter set may change between calls.
    h.PutA(kS, "one two:three");
    h.PutA(kD + 8, ":");
    h.PutA(kD + 16, " ");
    assert(tok(kS, kD + 16) == "one");
    assert(tok(0, kD + 8) == "two");                // not split at the space: ':' only
    assert(tok(0, kD + 16) == "three");
    assert(tok(0, kD + 16) == "<null>");
    // Only delimiters, and the empty string: no token.
    h.PutA(kS2, " ,; ");
    assert(tok(kS2, kD) == "<null>");
    h.PutA(kS2, "");
    assert(tok(kS2, kD) == "<null>");
    // Last token without a trailing delimiter, and restarting mid-scan.
    h.PutA(kS, "solo");
    assert(tok(kS, kD) == "solo" && tok(0, kD) == "<null>");
    h.PutA(kS, "a,b,c");
    assert(tok(kS, kD) == "a");
    h.PutA(kS2, "x,y");
    assert(tok(kS2, kD) == "x" && tok(0, kD) == "y");

    // strtok_s: the continuation lives in the caller's char*.
    assert(h.Errno() == 0);
    h.PutA(kS, ";x;;y;");
    assert(toks(kS, kD, kCtx) == "x");
    assert(toks(0, kD, kCtx) == "y");
    assert(toks(0, kD, kCtx) == "<null>");
    assert(h.Errno() == 0);
    // Two interleaved scans with separate contexts do not disturb each other (nor strtok's own state).
    h.PutA(kS, "a b c");
    h.PutA(kS2, "1 2 3");
    h.PutA(kD, " ");
    assert(toks(kS, kD, kCtx) == "a" && toks(kS2, kD, kCtx + 8) == "1");
    assert(toks(0, kD, kCtx) == "b" && toks(0, kD, kCtx + 8) == "2");
    assert(toks(0, kD, kCtx) == "c" && toks(0, kD, kCtx + 8) == "3");
    assert(toks(0, kD, kCtx) == "<null>" && toks(0, kD, kCtx + 8) == "<null>");
    // Invalid parameters: NULL and errno = EINVAL (no crash).
    assert(toks(kS, 0, kCtx) == "<null>" && h.Errno() == 22);
    assert(toks(kS, kD, 0) == "<null>");
    assert(h.ex.WriteU64(kCtx, 0));
    assert(toks(0, kD, kCtx) == "<null>");          // NULL string with a NULL continuation

    // wcstok_s.
    h.PutW(kD, u",; ");
    h.PutW(kS, u" ,wa,,wb;;wc ");
    assert(wtok("wcstok_s", kS, kD, kCtx) == "wa");
    assert(wtok("wcstok_s", 0, kD, kCtx) == "wb");
    assert(wtok("wcstok_s", 0, kD, kCtx) == "wc");
    assert(wtok("wcstok_s", 0, kD, kCtx) == "<null>");
    assert(wtok("wcstok_s", 0, kD, kCtx) == "<null>");
    // Non-ASCII code units are compared as 16-bit values: "Ł é z".
    h.PutW(kS, u"Ł é z");
    h.PutW(kD, u" ");
    assert(h.Call("wcstok_s", {kS, kD, kCtx}) == static_cast<int>(kS));
    assert(h.Call("wcstok_s", {0, kD, kCtx}) == static_cast<int>(kS + 4));
    assert(wtok("wcstok_s", 0, kD, kCtx) == "z");
    assert(wtok("wcstok_s", 0, kD, kCtx) == "<null>");
    assert(wtok("wcstok_s", kS, 0, kCtx) == "<null>" && h.Errno() == 22);
    assert(h.ex.WriteU64(kCtx, 0));
    assert(wtok("wcstok_s", 0, kD, kCtx) == "<null>");

    // wcstok / _wcstok: the exported two-argument form with the per-thread continuation (3rd register ignored).
    for (const char* name : {"wcstok", "_wcstok"}) {
        h.PutW(kD, u"-+");
        h.PutW(kS, u"--p+q-+-r");
        assert(wtok(name, kS, kD, 0xDEADBEEF) == "p");
        assert(wtok(name, 0, kD, 0xDEADBEEF) == "q");
        assert(wtok(name, 0, kD, 0xDEADBEEF) == "r");
        assert(wtok(name, 0, kD, 0xDEADBEEF) == "<null>");
    }
    // Narrow and wide continuations are independent.
    h.PutA(kS2, "n1 n2");
    h.PutW(kS, u"w1 w2");
    h.PutA(kD + 0x40, " ");
    h.PutW(kD + 0x80, u" ");
    assert(tok(kS2, kD + 0x40) == "n1");
    assert(wtok("wcstok", kS, kD + 0x80, 0) == "w1");
    assert(tok(0, kD + 0x40) == "n2" && wtok("wcstok", 0, kD + 0x80, 0) == "w2");
}

void TestSpnPbrkColl() {
    PfHarness h;
    h.PutW(kS, u"abcabcXYZ");
    h.PutW(kD, u"cba");
    assert(h.Call("wcsspn", {kS, kD}) == 6);
    h.PutW(kD, u"");
    assert(h.Call("wcsspn", {kS, kD}) == 0);
    h.PutW(kS, u"abc");
    h.PutW(kD, u"cba");
    assert(h.Call("wcsspn", {kS, kD}) == 3);        // the whole string matches
    h.PutW(kS, u"hello world");
    h.PutW(kD, u"ow");
    assert(h.Call("wcspbrk", {kS, kD}) == static_cast<int>(kS + 8));  // 'o' at index 4
    h.PutW(kD, u"xyz");
    assert(h.Call("wcspbrk", {kS, kD}) == 0);
    h.PutW(kD, u"");
    assert(h.Call("wcspbrk", {kS, kD}) == 0);
    h.PutW(kD, u"Łl");
    assert(h.Call("wcspbrk", {kS, kD}) == static_cast<int>(kS + 4));  // 'l' at index 2
    // strcoll / wcscoll: "C" locale, unsigned code-unit order, result normalised to -1 / 0 / 1.
    h.PutA(kS, "abc");
    h.PutA(kD, "abd");
    assert(h.Call("strcoll", {kS, kD}) == -1 && h.Call("strcoll", {kD, kS}) == 1 && h.Call("strcoll", {kS, kS}) == 0);
    h.PutA(kS, "\xE9");
    h.PutA(kD, "z");
    assert(h.Call("strcoll", {kS, kD}) == 1);       // 0xE9 > 'z' as unsigned bytes
    h.PutA(kS, "ab");
    h.PutA(kD, "abc");
    assert(h.Call("strcoll", {kS, kD}) == -1);
    h.PutW(kS, u"abc");
    h.PutW(kD, u"abd");
    assert(h.Call("wcscoll", {kS, kD}) == -1 && h.Call("wcscoll", {kD, kS}) == 1 && h.Call("wcscoll", {kS, kS}) == 0);
    h.PutW(kS, u"Ł");
    h.PutW(kD, u"z");
    assert(h.Call("wcscoll", {kS, kD}) == 1);
}

// strtok state is per guest thread: a second thread neither sees nor disturbs the main thread's scan.
void TestStrtokPerThread() {
    constexpr uint64_t kStrA = kData + 0x400, kStrB = kData + 0x440, kDelim = kData + 0x480, kOut = kData + 0x200;
    thr::Run run;
    thr::RunGuest(run, [&](thr::Asm& a, auto k32, auto) {
        assert(run.ex.WriteMem(kStrA, "a b c", 6) && run.ex.WriteMem(kStrB, "x y", 4) && run.ex.WriteMem(kDelim, " ", 2));
        const uint64_t strtok = run.ex.AddImportTrampoline("api-ms-win-crt-string-l1-1-0.dll", "strtok");
        const uint64_t worker = a.Function();
        a.Call(strtok, {thr::I(0), thr::I(kDelim)});               // no scan started on this thread: NULL
        a.StoreRax(kOut);
        a.Call(strtok, {thr::I(kStrB), thr::I(kDelim)});           // its own scan: "x"
        a.StoreRax(kOut + 8);
        a.Call(strtok, {thr::I(0), thr::I(kDelim)});               // "y"
        a.StoreRax(kOut + 16);
        a.Return(0);
        const uint64_t main = a.Function();
        a.Call(strtok, {thr::I(kStrA), thr::I(kDelim)});           // main: "a"
        a.StoreRax(kOut + 24);
        a.Call(k32("CreateThread"), {thr::I(0), thr::I(0), thr::I(worker), thr::I(0), thr::I(0), thr::I(kOut + 0x80)});
        a.StoreRax(kOut + 0x88);
        a.Call(k32("WaitForSingleObject"), {thr::M(kOut + 0x88), thr::I(thr::kInf)});
        a.Call(strtok, {thr::I(0), thr::I(kDelim)});               // main continues its own scan: "b"
        a.StoreRax(kOut + 32);
        a.Return(0);
        return main;
    });
    assert(run.r.reason == X64StopReason::Returned);
    assert(run.U64(kOut) == 0);
    assert(run.ex.ReadCString(run.U64(kOut + 8), 8) == "x" && run.ex.ReadCString(run.U64(kOut + 16), 8) == "y");
    assert(run.ex.ReadCString(run.U64(kOut + 24), 8) == "a");
    assert(run.U64(kOut + 32) == kStrA + 2 && run.ex.ReadCString(run.U64(kOut + 32), 8) == "b");
}


// api-ms-win-crt-runtime-l1-1-0: strerror family, wide messages, errno accessors, signal / raise, system, fail-fast stubs.
constexpr const char* kRt = "api-ms-win-crt-runtime-l1-1-0.dll";
uint64_t RtCall(PfHarness& h, const char* fn, std::initializer_list<uint64_t> a) {
    const uint64_t r = h.ex.CallGuest(h.ex.AddImportTrampoline(kRt, fn), a);
    assert(!h.ex.GuestCallFailed());
    return r;
}
std::string RtW(PfHarness& h, uint64_t va) {
    std::string a;
    assert(va);
    for (;; va += 2) {
        uint16_t c = 0;
        assert(h.ex.ReadMem(va, &c, 2));
        if (!c) return a;
        a.push_back(static_cast<char>(c));
    }
}
void RtSetErrno(PfHarness& h, uint32_t v) { assert(h.ex.WriteU32(RtCall(h, "_errno", {}), v)); }
uint32_t RtErrno(PfHarness& h) { uint32_t v = 0; assert(h.ex.ReadU32(RtCall(h, "_errno", {}), v)); return v; }
X64RunResult RtRunRaw(PfHarness& h, const char* fn, std::vector<uint64_t> args) {
    assert(h.ex.WriteU64(kData, h.ex.AddImportTrampoline(kRt, fn)));
    args.resize(7, 0);
    assert(h.ex.WriteMem(kPfArgs, args.data(), 7 * 8));
    return h.ex.Run(kCode, 100000);
}

void TestCrtRuntimeErrors() {
    PfHarness h;
    const uint64_t buf = kS, wbuf = kS2, pfx = kD;

    // strerror_s: the UCRT table, NUL-terminated.
    assert(RtCall(h, "strerror_s", {buf, 64, 2}) == 0);
    assert(h.ex.ReadCString(buf, 64) == "No such file or directory");
    assert(RtCall(h, "strerror_s", {buf, 64, 13}) == 0);
    assert(h.ex.ReadCString(buf, 64) == "Permission denied");
    assert(RtCall(h, "strerror_s", {buf, 64, 0}) == 0 && h.ex.ReadCString(buf, 64) == "No error");
    // Out of range (negative, >= _sys_nerr) -> "Unknown error".
    assert(RtCall(h, "strerror_s", {buf, 64, 9999}) == 0 && h.ex.ReadCString(buf, 64) == "Unknown error");
    assert(RtCall(h, "strerror_s", {buf, 64, static_cast<uint32_t>(-5)}) == 0 && h.ex.ReadCString(buf, 64) == "Unknown error");
    // Short buffer: cut to size-1 characters (strncpy_s with size-1) and NUL-terminated, still 0.
    assert(h.ex.WriteMem(buf, "XXXXXXXXXXXX", 13));
    assert(RtCall(h, "strerror_s", {buf, 8, 2}) == 0);
    assert(h.ex.ReadCString(buf, 64) == "No such");
    assert(RtCall(h, "strerror_s", {buf, 1, 2}) == 0 && h.ex.ReadCString(buf, 64).empty());
    // NULL buffer or zero size -> EINVAL (and errno).
    RtSetErrno(h, 0);
    assert(RtCall(h, "strerror_s", {0, 64, 2}) == 22 && RtErrno(h) == 22);
    assert(RtCall(h, "strerror_s", {buf, 0, 2}) == 22);

    // strerror: stable pointers per errnum, same text.
    const uint64_t p2 = RtCall(h, "strerror", {2});
    assert(p2 && h.ex.ReadCString(p2, 64) == "No such file or directory");
    assert(RtCall(h, "strerror", {2}) == p2);
    const uint64_t p13 = RtCall(h, "strerror", {13});
    assert(p13 != p2 && h.ex.ReadCString(p13, 64) == "Permission denied" && h.ex.ReadCString(p2, 64) == "No such file or directory");
    assert(h.ex.ReadCString(RtCall(h, "strerror", {static_cast<uint32_t>(-1)}), 64) == "Unknown error");
    assert(h.ex.ReadCString(RtCall(h, "strerror", {42}), 64) == "Illegal byte sequence");

    // _strerror / _strerror_s: "<prefix>: <message>\n" from the current errno.
    RtSetErrno(h, 2);
    assert(RtCall(h, "_strerror", {0}) != 0);
    assert(h.ex.ReadCString(RtCall(h, "_strerror", {0}), 128) == "No such file or directory\n");
    assert(h.ex.WriteMem(pfx, "fopen", 6));
    assert(h.ex.ReadCString(RtCall(h, "_strerror", {pfx}), 128) == "fopen: No such file or directory\n");
    assert(RtCall(h, "_strerror_s", {buf, 128, pfx}) == 0);
    assert(h.ex.ReadCString(buf, 128) == "fopen: No such file or directory\n");
    assert(RtCall(h, "_strerror_s", {buf, 8, pfx}) == 0 && h.ex.ReadCString(buf, 128) == "fopen: ");
    RtSetErrno(h, 0);
    assert(RtCall(h, "_strerror_s", {0, 8, pfx}) == 22);

    // _wcserror / _wcserror_s / __wcserror / __wcserror_s.
    assert(RtW(h, RtCall(h, "_wcserror", {13})) == "Permission denied");
    assert(RtCall(h, "_wcserror", {13}) == RtCall(h, "_wcserror", {13}));
    assert(RtCall(h, "_wcserror_s", {wbuf, 64, 2}) == 0 && RtW(h, wbuf) == "No such file or directory");
    assert(RtCall(h, "_wcserror_s", {wbuf, 5, 2}) == 0 && RtW(h, wbuf) == "No s");
    RtSetErrno(h, 0);
    assert(RtCall(h, "_wcserror_s", {0, 5, 2}) == 22 && RtErrno(h) == 22);
    assert(RtCall(h, "_wcserror_s", {wbuf, 0, 2}) == 22);
    {
        const uint16_t wp[] = {'o', 'p', 'e', 'n', 0};
        assert(h.ex.WriteMem(pfx + 0x40, wp, sizeof(wp)));
    }
    RtSetErrno(h, 13);
    assert(RtW(h, RtCall(h, "__wcserror", {0})) == "Permission denied\n");
    assert(RtW(h, RtCall(h, "__wcserror", {pfx + 0x40})) == "open: Permission denied\n");
    assert(RtCall(h, "__wcserror_s", {wbuf, 64, pfx + 0x40}) == 0 && RtW(h, wbuf) == "open: Permission denied\n");
    assert(RtCall(h, "__wcserror_s", {0, 64, pfx + 0x40}) == 22);

    // __sys_nerr / __sys_errlist.
    uint32_t nerr = 0;
    assert(h.ex.ReadU32(RtCall(h, "__sys_nerr", {}), nerr) && nerr == 43);
    const uint64_t list = RtCall(h, "__sys_errlist", {});
    uint64_t e2 = 0;
    assert(h.ex.ReadU64(list + 2 * 8, e2) && h.ex.ReadCString(e2, 64) == "No such file or directory");

    // _get_errno / _set_errno / _get_doserrno / _set_doserrno / __doserrno.
    RtSetErrno(h, 0);
    assert(RtCall(h, "_set_errno", {13}) == 0 && RtErrno(h) == 13);
    assert(RtCall(h, "_get_errno", {buf}) == 0);
    uint32_t v = 0;
    assert(h.ex.ReadU32(buf, v) && v == 13);
    assert(RtCall(h, "_get_errno", {0}) == 22);
    assert(RtCall(h, "_set_doserrno", {5}) == 0);
    assert(RtCall(h, "_get_doserrno", {buf}) == 0 && h.ex.ReadU32(buf, v) && v == 5);
    assert(h.ex.ReadU32(RtCall(h, "__doserrno", {}), v) && v == 5);
    assert(RtCall(h, "_get_doserrno", {0}) == 22);
}

void TestCrtRuntimeSignalsAndStubs() {
    PfHarness h;
    // signal keeps a table: previous handler is returned; invalid signal / SIG_ERR handler -> SIG_ERR + EINVAL.
    assert(RtCall(h, "signal", {2, 1}) == 0);                        // SIGINT: SIG_DFL -> SIG_IGN
    assert(RtCall(h, "signal", {2, 0}) == 1);                        // previous was SIG_IGN
    assert(RtCall(h, "signal", {22, 1}) == 0);                       // SIGABRT ignored
    RtSetErrno(h, 0);
    assert(RtCall(h, "signal", {99, 1}) == ~0ull && RtErrno(h) == 22);
    assert(RtCall(h, "signal", {2, ~0ull}) == ~0ull);
    // raise: SIG_IGN -> 0 without ending the run; invalid -> -1 / EINVAL.
    assert(RtCall(h, "raise", {22}) == 0);
    RtSetErrno(h, 0);
    assert(RtCall(h, "raise", {77}) == ~0ull && RtErrno(h) == 22);
    // abort with SIGABRT ignored still ends the process with exit code 3.
    {
        X64RunResult r = RtRunRaw(h, "abort", {});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 3);
    }
    {
        PfHarness h2; // raise(SIGTERM) with SIG_DFL ends the process with exit code 3
        X64RunResult r = RtRunRaw(h2, "raise", {15});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 3);
    }
    {
        PfHarness h2; // no invalid-parameter handler: fail-fast (0xC0000409)
        X64RunResult r = RtRunRaw(h2, "_invalid_parameter_noinfo", {});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 0xC0000409ull);
    }
    {
        PfHarness h2;
        X64RunResult r = RtRunRaw(h2, "_invalid_parameter_noinfo_noreturn", {});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 0xC0000409ull);
    }
    {
        PfHarness h2;
        X64RunResult r = RtRunRaw(h2, "_invoke_watson", {0, 0, 0, 0, 0});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 0xC0000409ull);
    }
    {
        PfHarness h2;
        X64RunResult r = RtRunRaw(h2, "_wassert", {0, 0, 1});
        assert(r.reason == X64StopReason::ExitRequested && r.exit_code == 3);
    }
    // system: no interpreter. NULL -> 0; a command -> -1 / ENOENT, never spawned.
    PfHarness h3;
    assert(RtCall(h3, "system", {0}) == 0);
    assert(h3.ex.WriteMem(kS, "echo hi", 8));
    RtSetErrno(h3, 0);
    assert(static_cast<int32_t>(RtCall(h3, "system", {kS})) == -1 && RtErrno(h3) == 2);
}

} // namespace crtstr


int main(int argc, char** argv) {
    // `test_x64_hybrid aom` runs only the slow AoMRT_s.exe cases; no argument runs everything else.
    if (argc > 1 && std::string(argv[1]) == "aom") {
        TestAomRetoldPrologue();
        if (std::getenv("MACKY_X64_AOM_STEPS")) return 0;
        TestAomClockFlag();
        std::cout << "[x64_hybrid] aom tests passed" << std::endl;
        return 0;
    }
    // `test_x64_hybrid threads` runs only the guest-thread cases (quick, for the ThreadSanitizer build).
    if (argc > 1 && std::string(argv[1]) == "threads") {
        thr::TestGuestThreads();
        thr::TestTimeCriticalPriority();
        thr::TestShutdownUnwindsOneAtATime();
    thr::TestYieldAfterWaking();
    thr::TestSlowHostWork();
        thr::TestIoBoost();
        thr::TestTimerQueue();
        return 0;
    }
    TestArithmeticAndFlags();
    TestRipRelative();
    TestGuestMemoryLookup();
    TestCallRet();
    TestImportAbi();
    TestCallGuest();
    TestHeapAndVirtualMemory();
    TestProcessHeapHeader();
    TestSimd();
    TestVexTwoOperandCompares();
    TestSse41VariableBlend();
    TestSse3Horizontal();
    TestDotProduct();
    TestPcmpStr();
    TestCpuidTopology();
    TestFxsave();
    TestMaskMov();
    TestDirectSyscalls();
    TestPrintfFormatter();
    crtstr::TestStrtokFamily();
    crtstr::TestSpnPbrkColl();
    crtstr::TestStrtokPerThread();
    crtstr::TestCrtRuntimeErrors();
    crtstr::TestCrtRuntimeSignalsAndStubs();
    TestPrintfFamily();
    TestNtFileIo();
    TestFileOps();
    TestCurrentDirectory();
    TestNtSync();
    thr::TestGuestThreads();
    thr::TestTimeCriticalPriority();
    thr::TestShutdownUnwindsOneAtATime();
    thr::TestYieldAfterWaking();
    thr::TestSlowHostWork();
    thr::TestIoBoost();
    thr::TestTimerQueue();
    thr::TestClockPolicy();
    TestNtRegistry();
    TestTimeConversions();
    TestTimeClockAndZones();
    TestHostTimeZone();
    TestAomClockFlag();
    rnd::TestRandomFamily();
    rnd::TestRandomCryptoApi();
    rnd::TestVirtualAllocAfterFixedReservation();
    rnd::TestVirtualAllocBeyondFourGiB();
    exc::TestExceptions();
    TestCpuTopology();
    TestMemoryStatus();
    TestConsoleCtrlHandler();
    TestProcessMemory();
    TestPowerRequest();
    TestSehFilter();
    TestOpenNamedObjectsAndMappings();
    TestIpHelper();
    loc::TestLocale();
    loc::TestOldStaticCrtImports();
    loc::TestGuestLcid();
    loc::TestCrtUtilities();
    loc::TestStringCaseFamily();
    loc::TestMultibyteConvertFamily();
    loc::TestNtVolumeAndIoctl();
    loc::TestVolumeEnumAndComputerName();
    loc::TestWriteWatch();
    loc::TestOpenProcessAndThread();
    loc::TestThreadContext();
    loc::TestSystemHandleInformation();
    loc::TestProcessTokenAndSid();
    loc::TestSetInformationProcess();
    loc::TestQueryVirtualMemoryClasses();
    std::cout << "[x64_hybrid] all tests passed" << std::endl;
    return 0;
}
