#include "macky/pe_loader.hpp"
#include "macky/win32_system.hpp"
#include "macky/x86_hybrid.hpp"

#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void WriteU16(std::vector<uint8_t>& buf, size_t off, uint16_t v) {
    std::memcpy(buf.data() + off, &v, 2);
}

void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    std::memcpy(buf.data() + off, &v, 4);
}

void PushU8(std::vector<uint8_t>& buf, uint8_t v) {
    buf.push_back(v);
}

void PushU32(std::vector<uint8_t>& buf, uint32_t v) {
    uint8_t bytes[4];
    std::memcpy(bytes, &v, 4);
    buf.insert(buf.end(), bytes, bytes + 4);
}

/**
 * Builds a PE32 x86 binary simulating SteamStub (.bind) / Origin (.ooa):
 * - EntryPoint is in .bind (RVA 0x4000, VA 0x00404000), NOT .text!
 * - .text (VA 0x00401000) is XOR-encrypted with key 0x5A on disk.
 * - .bind runs a loop decrypting .text in RAM, then calls .text (0x00401000).
 * - Decrypted .text calls KERNEL32.dll!GlobalMemoryStatus(0x00402000) and returns dwTotalPhys!
 */
std::vector<uint8_t> BuildEncryptedStubPe32() {
    std::vector<uint8_t> pe(0xC00, 0);

    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, 4u);
    WriteU16(pe, 0x94, 0xE0u);

    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x4000u);     // EntryPoint in .bind!
    WriteU32(pe, 0x98 + 28, 0x00400000u); // ImageBase
    WriteU32(pe, 0x98 + 56, 0x5000u);     // SizeOfImage
    WriteU32(pe, 0x98 + 92, 16u);
    WriteU32(pe, 0x98 + 104, 0x3000u);    // Import Dir RVA
    WriteU32(pe, 0x98 + 108, 40u);

    auto write_sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t chars) {
        size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, vsize);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, rsize);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x200, 0x1000, 0x200, 0x400, 0x60000020u);
    write_sec(1, ".data", 0x200, 0x2000, 0x200, 0x600, 0xC0000040u);
    write_sec(2, ".idata", 0x200, 0x3000, 0x200, 0x800, 0xC0000040u);
    write_sec(3, ".bind", 0x200, 0x4000, 0x200, 0xA00, 0x60000020u);

    // .idata (offset 0x800, RVA 0x3000): GlobalMemoryStatus IAT at VA 0x00403060
    WriteU32(pe, 0x800 + 0, 0x3040u);
    WriteU32(pe, 0x800 + 12, 0x3080u);
    WriteU32(pe, 0x800 + 16, 0x3060u);
    WriteU32(pe, 0x840, 0x3090u);
    WriteU32(pe, 0x860, 0x3090u);
    std::memcpy(pe.data() + 0x880, "KERNEL32.dll", 13);
    std::memcpy(pe.data() + 0x892, "GlobalMemoryStatus", 19);

    // .text payload (offset 0x400, plaintext first, then XOR with 0x5A):
    std::vector<uint8_t> text_plain;
    PushU8(text_plain, 0x68); PushU32(text_plain, 0x00402000u); // push buffer
    PushU8(text_plain, 0xFF); PushU8(text_plain, 0x15); PushU32(text_plain, 0x00403060u); // call [GlobalMemoryStatus]
    PushU8(text_plain, 0xB8); PushU32(text_plain, 0xCAFEBABEu); // mov eax, 0xCAFEBABE
    PushU8(text_plain, 0xC3); // ret

    for (size_t i = 0; i < text_plain.size(); ++i) {
        pe[0x400 + i] = text_plain[i] ^ 0x5Au;
    }

    // .bind stub (VA 0x00404000, offset 0xA00):
    std::vector<uint8_t> stub;
    PushU8(stub, 0xBE); PushU32(stub, 0x00401000u); // mov esi, 0x00401000
    PushU8(stub, 0xB9); PushU32(stub, static_cast<uint32_t>(text_plain.size())); // mov ecx, len
    PushU8(stub, 0x80); PushU8(stub, 0x36); PushU8(stub, 0x5Au); // xor byte [esi], 0x5A
    PushU8(stub, 0x46); // inc esi
    PushU8(stub, 0x49); // dec ecx
    PushU8(stub, 0x75); PushU8(stub, static_cast<uint8_t>(-7)); // jne -7
    const int32_t jmp_rel = static_cast<int32_t>(0x00401000u) - static_cast<int32_t>(0x00404000u + 17 + 5);
    PushU8(stub, 0xE9); PushU32(stub, static_cast<uint32_t>(jmp_rel));

    std::memcpy(pe.data() + 0xA00, stub.data(), stub.size());
    return pe;
}

/**
 * Minimal PE32 with .text (VA 0x00401000) running `code` and a zeroed .data (VA 0x00402000).
 */
std::vector<uint8_t> BuildPlainPe32(const std::vector<uint8_t>& code) {
    std::vector<uint8_t> pe(0x800, 0);
    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, 2u);
    WriteU16(pe, 0x94, 0xE0u);
    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x1000u);     // EntryPoint
    WriteU32(pe, 0x98 + 28, 0x00400000u); // ImageBase
    WriteU32(pe, 0x98 + 56, 0x3000u);     // SizeOfImage
    WriteU32(pe, 0x98 + 92, 16u);
    auto write_sec = [&](size_t idx, const char* name, uint32_t va, uint32_t roff, uint32_t chars) {
        size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, 0x200u);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, 0x200u);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x1000, 0x400, 0x60000020u);
    write_sec(1, ".data", 0x2000, 0x600, 0xC0000040u);
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

/**
 * PE32 like BuildPlainPe32 plus an .idata (RVA 0x3000) importing `names` from KERNEL32.dll.
 * The IAT slot of names[i] is at VA 0x00403060 + 4*i.
 */
std::vector<uint8_t> BuildImportPe32(const std::vector<uint8_t>& code, const std::vector<std::string>& names) {
    std::vector<uint8_t> pe(0xA00, 0);
    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, 3u);
    WriteU16(pe, 0x94, 0xE0u);
    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x1000u);     // EntryPoint
    WriteU32(pe, 0x98 + 28, 0x00400000u); // ImageBase
    WriteU32(pe, 0x98 + 56, 0x4000u);     // SizeOfImage
    WriteU32(pe, 0x98 + 92, 16u);
    WriteU32(pe, 0x98 + 104, 0x3000u);    // Import Dir RVA
    WriteU32(pe, 0x98 + 108, 40u);
    auto write_sec = [&](size_t idx, const char* name, uint32_t va, uint32_t roff, uint32_t chars) {
        size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, 0x200u);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, 0x200u);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x1000, 0x400, 0x60000020u);
    write_sec(1, ".data", 0x2000, 0x600, 0xC0000040u);
    write_sec(2, ".idata", 0x3000, 0x800, 0xC0000040u);
    WriteU32(pe, 0x800 + 0, 0x3040u);  // OriginalFirstThunk (ILT)
    WriteU32(pe, 0x800 + 12, 0x3080u); // DLL name
    WriteU32(pe, 0x800 + 16, 0x3060u); // FirstThunk (IAT)
    std::memcpy(pe.data() + 0x880, "KERNEL32.dll", 13);
    uint32_t hint_rva = 0x3090u;
    for (size_t i = 0; i < names.size(); ++i) {
        WriteU32(pe, 0x840 + i * 4, hint_rva);
        WriteU32(pe, 0x860 + i * 4, hint_rva);
        std::memcpy(pe.data() + 0x800 + (hint_rva - 0x3000u) + 2, names[i].c_str(), names[i].size() + 1);
        hint_rva += static_cast<uint32_t>((2 + names[i].size() + 1 + 1) & ~size_t{1});
    }
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

/**
 * BTS/BT with a memory operand and a register bit offset address a bit string beyond the
 * first dword (MSVC strspn/strcspn char maps). Bit 0x69 must land in dword 3, bit 9; before
 * the fix it hit dword 0 bit 9 and 'i' aliased '\t'. Also covers MOV r16, imm16 (66 B8+r).
 */
void TestBitStringAndMovImm16() {
    const std::vector<uint8_t> code = {
        0xBF, 0x00, 0x20, 0x40, 0x00, // mov edi, 0x00402000
        0xB8, 0x69, 0x00, 0x00, 0x00, // mov eax, 0x69
        0x0F, 0xAB, 0x07,             // bts [edi], eax
        0xB9, 0xFF, 0xFF, 0xFF, 0xFF, // mov ecx, 0xFFFFFFFF
        0x66, 0xB9, 0x34, 0x12,       // mov cx, 0x1234
        0x89, 0x4F, 0x20,             // mov [edi+0x20], ecx
        0x0F, 0xA3, 0x07,             // bt [edi], eax   -> CF=1
        0x1B, 0xC0,                   // sbb eax, eax    -> 0xFFFFFFFF
        0xC3,                         // ret
    };
    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry();
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0xFFFFFFFFu);
    uint32_t d0 = 1, d3 = 0, ecx_out = 0;
    assert(exec.ReadGuestU32(0x00402000u, d0));
    assert(exec.ReadGuestU32(0x0040200Cu, d3));
    assert(exec.ReadGuestU32(0x00402020u, ecx_out));
    assert(d0 == 0u);
    assert(d3 == (1u << 9));
    assert(ecx_out == 0xFFFF1234u);
    std::cout << "[test_x86_hybrid] BT/BTS bit string and MOV r16, imm16 OK.\n";
}

void TestParityFlag() {
    // The x87 compare idiom: FNSTSW AX; TEST AH, 5; JP ... and SAHF; JNP ...
    const std::vector<uint8_t> code = {
        0x31, 0xDB,                   // xor ebx, ebx
        0xB8, 0x00, 0x01, 0x00, 0x00, // mov eax, 0x100   (C0 set: "less")
        0xF6, 0xC4, 0x05,             // test ah, 5       -> 1 bit set, PF=0
        0x7A, 0x03,                   // jp +3            (not taken)
        0x83, 0xCB, 0x01,             // or ebx, 1
        0xB8, 0x00, 0x00, 0x00, 0x00, // mov eax, 0       ("greater")
        0xF6, 0xC4, 0x05,             // test ah, 5       -> 0 bits set, PF=1
        0x7A, 0x03,                   // jp +3            (taken)
        0x83, 0xCB, 0x02,             // or ebx, 2        (skipped)
        0xB8, 0x00, 0x04, 0x00, 0x00, // mov eax, 0x400   (AH bit 2 = PF)
        0x9E,                         // sahf             -> PF=1
        0x7B, 0x03,                   // jnp +3           (not taken)
        0x83, 0xCB, 0x04,             // or ebx, 4
        0x89, 0xD8,                   // mov eax, ebx
        0xC3,                         // ret
    };
    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry();
    assert(res.halted_cleanly);
    assert(res.exit_eax == 5u);
    std::cout << "[test_x86_hybrid] Parity flag (TEST/JP, SAHF/JNP) OK.\n";
}

void TestMmxPacked() {
    const std::vector<uint8_t> code = {
        0xC7, 0x05, 0x00, 0x20, 0x40, 0x00, 0x01, 0x7F, 0xFF, 0x80, // mov dword [0x402000], 0x80FF7F01
        0xC7, 0x05, 0x04, 0x20, 0x40, 0x00, 0x03, 0x00, 0x02, 0x00, // mov dword [0x402004], 0x00020003
        0x0F, 0x6F, 0x05, 0x00, 0x20, 0x40, 0x00,                   // movq mm0, [0x402000]
        0x0F, 0x6F, 0xC8,                                           // movq mm1, mm0
        0x0F, 0xDC, 0xC8,                                           // paddusb mm1, mm0 (saturates)
        0x0F, 0x7F, 0x0D, 0x10, 0x20, 0x40, 0x00,                   // movq [0x402010], mm1
        0x0F, 0x71, 0xD0, 0x04,                                     // psrlw mm0, 4
        0x0F, 0x7F, 0x05, 0x18, 0x20, 0x40, 0x00,                   // movq [0x402018], mm0
        0x0F, 0xEF, 0xC0,                                           // pxor mm0, mm0
        0x0F, 0x7E, 0xC0,                                           // movd eax, mm0
        0x0F, 0x77,                                                 // emms
        0xC3,                                                       // ret
    };
    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry();
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0u);
    uint64_t sum = 0, shifted = 0;
    assert(exec.ReadGuestBytes(0x00402010u, &sum, 8));
    assert(exec.ReadGuestBytes(0x00402018u, &shifted, 8));
    assert(sum == 0x00040006FFFFFE02ull);
    assert(shifted == 0x00000000080F07F0ull);
    std::cout << "[test_x86_hybrid] MMX PADDUSB/PSRLW/PXOR OK.\n";
}

/**
 * QueueUserAPC wakes a thread blocked in SleepEx(INFINITE, TRUE): the APC runs in that thread
 * and SleepEx returns WAIT_IO_COMPLETION. EA's GZ threads sleep this way and are woken by an
 * empty APC; before the fix the APC was dropped and the sleeper never woke (the join hangs).
 */
void TestQueueUserApcWakesAlertableSleep() {
    // IAT: 0x403060 CreateThread, 0x403064 QueueUserAPC, 0x403068 SleepEx, 0x40306C WaitForSingleObject
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0 (lpThreadId), 0 (flags), 0 (param)
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (start)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0 (stack), 0 (attrs)
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0x8B, 0xF0,                               // mov esi, eax
        0x6A, 0x00, 0x6A, 0x0A,                   // push 0 (not alertable), push 10
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [SleepEx]   (the worker blocks meanwhile)
        0x68, 0x44, 0x33, 0x22, 0x11,             // push 0x11223344 (data)
        0x56,                                     // push esi (hThread)
        0x68, 0x40, 0x11, 0x40, 0x00,             // push 0x401140 (pfnAPC)
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [QueueUserAPC]
        0x6A, 0xFF, 0x56,                         // push INFINITE, push esi
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // call [WaitForSingleObject] (join the worker)
        0xA1, 0x04, 0x20, 0x40, 0x00,             // mov eax, [0x402004]  (worker's SleepEx result)
        0xC3,                                     // ret
    };
    code.resize(0x100, 0xCC);
    const std::vector<uint8_t> worker = {         // 0x401100
        0x6A, 0x01, 0x6A, 0xFF,                   // push TRUE, push INFINITE
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [SleepEx]
        0xA3, 0x04, 0x20, 0x40, 0x00,             // mov [0x402004], eax
        0x33, 0xC0,                               // xor eax, eax
        0xC2, 0x04, 0x00,                         // ret 4
    };
    code.insert(code.end(), worker.begin(), worker.end());
    code.resize(0x140, 0xCC);
    const std::vector<uint8_t> apc = {            // 0x401140
        0x8B, 0x44, 0x24, 0x04,                   // mov eax, [esp+4]
        0xA3, 0x00, 0x20, 0x40, 0x00,             // mov [0x402000], eax
        0xC2, 0x04, 0x00,                         // ret 4
    };
    code.insert(code.end(), apc.begin(), apc.end());
    auto bytes = BuildImportPe32(code, {"CreateThread", "QueueUserAPC", "SleepEx", "WaitForSingleObject"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(2000000);
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0xC0u); // WAIT_IO_COMPLETION
    uint32_t apc_data = 0;
    assert(exec.ReadGuestU32(0x00402000u, apc_data));
    assert(apc_data == 0x11223344u);
    std::cout << "[test_x86_hybrid] QueueUserAPC wakes SleepEx(INFINITE, TRUE) OK.\n";
}

/**
 * Sleep stops only the calling thread: while main sleeps 10 ms a busy worker gets ~10 ms of
 * virtual CPU (1000 steps/us). Before, Sleep jumped the global clock and the worker got a
 * single 4096-step quantum, so a real-time thread (EA's audio mixer) starved everyone else.
 */
void TestSleepOnlyBlocksCaller() {
    // IAT: 0x403060 CreateThread, 0x403064 Sleep, 0x403068 GetTickCount
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (start)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0, 0
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x8B, 0xF0,                               // mov esi, eax
        0x6A, 0x0A,                               // push 10
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [Sleep]
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x2B, 0xC6,                               // sub eax, esi
        0xC3,                                     // ret
    };
    code.resize(0x100, 0xCC);
    const std::vector<uint8_t> worker = {         // 0x401100: for (;;) ++[0x402000];
        0xFF, 0x05, 0x00, 0x20, 0x40, 0x00,       // inc dword [0x402000]
        0xEB, 0xF8,                               // jmp -8
    };
    code.insert(code.end(), worker.begin(), worker.end());
    auto bytes = BuildImportPe32(code, {"CreateThread", "Sleep", "GetTickCount"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(50000000);
    assert(res.halted_cleanly);
    assert(res.exit_eax >= 10u && res.exit_eax <= 12u);
    uint32_t spins = 0;
    assert(exec.ReadGuestU32(0x00402000u, spins));
    assert(spins > 4000000u); // ~5M two-instruction iterations in 10 ms
    std::cout << "[test_x86_hybrid] Sleep blocks only the caller (" << spins << " worker spins) OK.\n";
}

/**
 * Window procedures run for real: ShowWindow sends the activation messages, InvalidateRect +
 * UpdateWindow sends WM_PAINT, SendMessage returns the procedure's result and a posted message
 * reaches it through PeekMessage + DispatchMessage. The Sims 2 renders inside WM_PAINT; with
 * stubbed window messages it looped without ever drawing.
 */
void TestWindowProcedureMessages() {
    // Generated: main at 0x401000, wndproc at 0x401180 counting WM_PAINT [0x402000],
    // message 0x401 [0x402004] and WM_ACTIVATEAPP [0x402008]; message 0x400 returns wParam*2.
    std::vector<uint8_t> code = {
        0x68, 0x00, 0x21, 0x40, 0x00, 0xFF, 0x15, 0x60, 0x30, 0x40, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x6A,
        0x00, 0x6A, 0x00, 0x68, 0x00, 0x00, 0x00, 0x80, 0x68, 0x00, 0x00, 0x00, 0x80, 0x68, 0x00, 0x00,
        0x00, 0x80, 0x68, 0x00, 0x00, 0x00, 0x80, 0x6A, 0x00, 0x6A, 0x00, 0x68, 0x40, 0x21, 0x40, 0x00,
        0x6A, 0x00, 0xFF, 0x15, 0x64, 0x30, 0x40, 0x00, 0x8B, 0xF0, 0x6A, 0x01, 0x56, 0xFF, 0x15, 0x68,
        0x30, 0x40, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x56, 0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00, 0x56, 0xFF,
        0x15, 0x70, 0x30, 0x40, 0x00, 0x6A, 0x00, 0x6A, 0x07, 0x68, 0x00, 0x04, 0x00, 0x00, 0x56, 0xFF,
        0x15, 0x74, 0x30, 0x40, 0x00, 0x8B, 0xF8, 0x6A, 0x00, 0x6A, 0x00, 0x68, 0x01, 0x04, 0x00, 0x00,
        0x56, 0xFF, 0x15, 0x78, 0x30, 0x40, 0x00, 0x6A, 0x01, 0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x68,
        0x00, 0x22, 0x40, 0x00, 0xFF, 0x15, 0x7C, 0x30, 0x40, 0x00, 0x68, 0x00, 0x22, 0x40, 0x00, 0xFF,
        0x15, 0x80, 0x30, 0x40, 0x00, 0x8B, 0xC7, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
        0x8B, 0x44, 0x24, 0x08, 0x83, 0xF8, 0x0F, 0x75, 0x08, 0xFF, 0x05, 0x00, 0x20, 0x40, 0x00, 0xEB,
        0x2C, 0x3D, 0x01, 0x04, 0x00, 0x00, 0x75, 0x08, 0xFF, 0x05, 0x04, 0x20, 0x40, 0x00, 0xEB, 0x1D,
        0x83, 0xF8, 0x1C, 0x75, 0x08, 0xFF, 0x05, 0x08, 0x20, 0x40, 0x00, 0xEB, 0x10, 0x3D, 0x00, 0x04,
        0x00, 0x00, 0x75, 0x09, 0x8B, 0x44, 0x24, 0x0C, 0x01, 0xC0, 0xC2, 0x10, 0x00, 0x33, 0xC0, 0xC2,
        0x10, 0x00
    };
    auto bytes = BuildImportPe32(code, {"RegisterClassA", "CreateWindowExA", "ShowWindow", "InvalidateRect", "UpdateWindow",
                                        "SendMessageA", "PostMessageA", "PeekMessageA", "DispatchMessageA"});
    // .data: WNDCLASSA at 0x402100 (lpfnWndProc, lpszClassName), class name "T" at 0x402140.
    WriteU32(bytes, 0x600 + 0x104, 0x00401180u);
    WriteU32(bytes, 0x600 + 0x124, 0x00402140u);
    bytes[0x600 + 0x140] = 'T';
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] window test: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(res.exit_eax == 14u); // SendMessage(0x400, wParam=7) -> 14
    uint32_t paints = 0, posted = 0, activates = 0;
    assert(exec.ReadGuestU32(0x00402000u, paints));
    assert(exec.ReadGuestU32(0x00402004u, posted));
    assert(exec.ReadGuestU32(0x00402008u, activates));
    assert(paints == 1u);
    assert(posted == 1u);
    assert(activates == 1u);
    std::cout << "[test_x86_hybrid] Window procedure: ShowWindow, WM_PAINT, SendMessage, Post+Dispatch OK.\n";
}

} // namespace

int main() {
    TestBitStringAndMovImm16();
    TestParityFlag();
    TestMmxPacked();
    TestQueueUserApcWakesAlertableSleep();
    TestSleepOnlyBlocksCaller();
    TestWindowProcedureMessages();

    auto pe_bytes = BuildEncryptedStubPe32();
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));

    const fs::path cache_dir = fs::temp_directory_path() / "macky_hybrid_cache_test";
    fs::remove_all(cache_dir);

    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.SetCacheDirectory(cache_dir.string());

    auto res = exec.RunFromEntry();
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0xCAFEBABEu);
    assert(res.decrypted_code_detected);
    assert(res.cache_written);
    assert(fs::exists(res.cache_file_path));

    // Verify GlobalMemoryStatus actually wrote capped 32-bit RAM (<= 4095 MB) into guest 0x00402000
    macky::MEMORYSTATUS ms{};
    assert(exec.ReadGuestBytes(0x00402000u, &ms, sizeof(ms)));
    assert(ms.dwTotalPhys > 0 && ms.dwTotalPhys <= macky::kMax32BitReportedRamBytes);

    fs::remove_all(cache_dir);
    std::cout << "[test_x86_hybrid] Decrypted .text in " << res.steps_executed
              << " steps, ran GlobalMemoryStatus shim, cached decrypted code to disk.\n";
    return 0;
}
