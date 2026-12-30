#include "macky/dsound.hpp"
#include "macky/host_cursor.hpp"
#include "macky/pe_loader.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/x86_lifted_runtime.hpp" // generated from X86StaticLifter::RuntimePrelude()

#include <algorithm>
#include <chrono>
#include <functional>
#include <unistd.h>
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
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
 * SSE2 packed-double moves/shuffles/conversions. Sims2EP9.exe stopped at the first 3D frame of
 * Pleasantview on 66 0F 14 FF (unpcklpd xmm7, xmm7) at 0xe698cd, inside the CRT SSE2 math kernel
 * (movlpd/pextrw/pinsrw/pshufd/psllq/unpcklpd/mulpd around it).
 */
void TestSse2PackedDouble() {
    std::vector<uint8_t> code;
    auto op = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    auto addr = [&](uint32_t a) { PushU32(code, a); };
    op({0x66, 0x0F, 0x10, 0x05}); addr(0x00402000u); // movupd xmm0, [D0] = {1.5, -2.25}
    op({0x66, 0x0F, 0x10, 0x0D}); addr(0x00402010u); // movupd xmm1, [D1] = {3.0, 4.0}
    op({0x66, 0x0F, 0x28, 0xD0});                    // movapd xmm2, xmm0
    op({0x66, 0x0F, 0x14, 0xD1});                    // unpcklpd xmm2, xmm1 -> {1.5, 3.0}
    op({0x66, 0x0F, 0x11, 0x15}); addr(0x00402100u);
    op({0x66, 0x0F, 0x28, 0xD8});                    // movapd xmm3, xmm0
    op({0x66, 0x0F, 0x15, 0xD9});                    // unpckhpd xmm3, xmm1 -> {-2.25, 4.0}
    op({0x66, 0x0F, 0x11, 0x1D}); addr(0x00402110u);
    op({0x66, 0x0F, 0x28, 0xE0});                    // movapd xmm4, xmm0
    op({0x66, 0x0F, 0xC6, 0xE1, 0x01});              // shufpd xmm4, xmm1, 1 -> {-2.25, 3.0}
    op({0x66, 0x0F, 0x11, 0x25}); addr(0x00402120u);
    op({0x66, 0x0F, 0x28, 0xE9});                    // movapd xmm5, xmm1
    op({0x66, 0x0F, 0x12, 0x2D}); addr(0x00402000u); // movlpd xmm5, [D0]   -> {1.5, 4.0}
    op({0x66, 0x0F, 0x16, 0x2D}); addr(0x00402008u); // movhpd xmm5, [D0+8] -> {1.5, -2.25}
    op({0x66, 0x0F, 0x11, 0x2D}); addr(0x00402130u);
    op({0x66, 0x0F, 0x17, 0x0D}); addr(0x00402140u); // movhpd [0x402140], xmm1 -> 4.0
    op({0x66, 0x0F, 0x50, 0xD8});                    // movmskpd ebx, xmm0 -> 0b10
    op({0xF3, 0x0F, 0xE6, 0x35}); addr(0x00402020u); // cvtdq2pd xmm6, [I0] -> {7.0, -9.0}
    op({0x66, 0x0F, 0x11, 0x35}); addr(0x00402150u);
    op({0x66, 0x0F, 0x10, 0x3D}); addr(0x00402030u); // movupd xmm7, [D2] = {2.5, -3.5}
    op({0xF2, 0x0F, 0xE6, 0xF7});                    // cvtpd2dq xmm6, xmm7  -> {2, -4, 0, 0} (nearest-even)
    op({0xF3, 0x0F, 0x7F, 0x35}); addr(0x00402160u);
    op({0x66, 0x0F, 0xE6, 0xF7});                    // cvttpd2dq xmm6, xmm7 -> {2, -3, 0, 0}
    op({0xF3, 0x0F, 0x7F, 0x35}); addr(0x00402170u);
    op({0x66, 0x0F, 0xC2, 0xD3, 0x01});              // cmppd xmm2, xmm3, LT: {1.5<-2.25, 3<4} -> {0, ~0}
    op({0x66, 0x0F, 0x50, 0xCA});                    // movmskpd ecx, xmm2 -> 0b10
    op({0xF2, 0x0F, 0x2D, 0x15}); addr(0x00402040u); // cvtsd2si edx, [1e20] -> integer indefinite
    op({0xF3, 0x0F, 0x6F, 0x35}); addr(0x00402020u); // movdqu xmm6, [I0]
    op({0x66, 0x0F, 0xEF, 0xED});                    // pxor xmm5, xmm5
    op({0x66, 0x0F, 0xEE, 0xF5});                    // pmaxsw xmm6, xmm5 (both 64-bit halves)
    op({0xF3, 0x0F, 0x7F, 0x35}); addr(0x00402180u);
    op({0x89, 0x1D}); addr(0x00402190u);             // mov [..], ebx
    op({0x89, 0x0D}); addr(0x00402194u);             // mov [..], ecx
    op({0x89, 0x15}); addr(0x00402198u);             // mov [..], edx
    op({0x31, 0xC0, 0xC3});                          // xor eax, eax; ret

    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    const double d0[2] = {1.5, -2.25}, d1[2] = {3.0, 4.0}, d2[2] = {2.5, -3.5}, big = 1e20;
    const int32_t i0[4] = {7, -9, -1, 0x00050000};
    assert(exec.WriteGuestBytes(0x00402000u, d0, 16));
    assert(exec.WriteGuestBytes(0x00402010u, d1, 16));
    assert(exec.WriteGuestBytes(0x00402020u, i0, 16));
    assert(exec.WriteGuestBytes(0x00402030u, d2, 16));
    assert(exec.WriteGuestBytes(0x00402040u, &big, 8));
    auto res = exec.RunFromEntry();
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] SSE2 error: " << res.error << "\n";
    assert(res.halted_cleanly);

    auto pd = [&](uint32_t va, double lo, double hi) {
        double v[2]{};
        assert(exec.ReadGuestBytes(va, v, 16));
        assert(v[0] == lo && v[1] == hi);
    };
    auto dq = [&](uint32_t va, int32_t a, int32_t b, int32_t c, int32_t d) {
        int32_t v[4]{};
        assert(exec.ReadGuestBytes(va, v, 16));
        assert(v[0] == a && v[1] == b && v[2] == c && v[3] == d);
    };
    pd(0x00402100u, 1.5, 3.0);    // unpcklpd
    pd(0x00402110u, -2.25, 4.0);  // unpckhpd
    pd(0x00402120u, -2.25, 3.0);  // shufpd
    pd(0x00402130u, 1.5, -2.25);  // movlpd + movhpd load
    double hi_store = 0.0;
    assert(exec.ReadGuestBytes(0x00402140u, &hi_store, 8));
    assert(hi_store == 4.0);      // movhpd store
    pd(0x00402150u, 7.0, -9.0);   // cvtdq2pd
    dq(0x00402160u, 2, -4, 0, 0); // cvtpd2dq
    dq(0x00402170u, 2, -3, 0, 0); // cvttpd2dq
    dq(0x00402180u, 7, 0, 0, 0x00050000); // pmaxsw vs 0
    uint32_t ebx = 0, ecx = 0, edx = 0;
    assert(exec.ReadGuestU32(0x00402190u, ebx));
    assert(exec.ReadGuestU32(0x00402194u, ecx));
    assert(exec.ReadGuestU32(0x00402198u, edx));
    assert(ebx == 2u);            // movmskpd
    assert(ecx == 2u);            // cmppd + movmskpd
    assert(edx == 0x80000000u);   // cvtsd2si out of range
    std::cout << "[test_x86_hybrid] SSE2 UNPCKL/HPD, SHUFPD, MOVL/HPD, MOVMSKPD, CMPPD, CVT*PD*DQ, PMAXSW OK.\n";
}

/**
 * SSE packed-single / SSE3 additions: cmpps, movmskps, cvtdq2ps, cvttps2dq, cmpss, movsldup, haddps.
 */
void TestSsePackedSingle() {
    std::vector<uint8_t> code;
    auto op = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    auto addr = [&](uint32_t a) { PushU32(code, a); };
    op({0x0F, 0x10, 0x05}); addr(0x00402000u);       // movups xmm0, [F0] = {1, -2, 3.7, -4.5}
    op({0x0F, 0x50, 0xD8});                          // movmskps ebx, xmm0 -> 0b1010
    op({0xF3, 0x0F, 0x5B, 0xC8});                    // cvttps2dq xmm1, xmm0 -> {1, -2, 3, -4}
    op({0xF3, 0x0F, 0x7F, 0x0D}); addr(0x00402100u);
    op({0x0F, 0x5B, 0xD1});                          // cvtdq2ps xmm2, xmm1 -> {1, -2, 3, -4}
    op({0x0F, 0x28, 0xDA});                          // movaps xmm3, xmm2
    op({0x0F, 0xC2, 0xD8, 0x00});                    // cmpps xmm3, xmm0, EQ -> {~0, ~0, 0, 0}
    op({0x0F, 0x50, 0xCB});                          // movmskps ecx, xmm3 -> 0b0011
    op({0xF3, 0x0F, 0x12, 0xE0});                    // movsldup xmm4, xmm0 -> {1, 1, 3.7, 3.7}
    op({0x0F, 0x11, 0x25}); addr(0x00402110u);
    op({0xF2, 0x0F, 0x7C, 0xD2});                    // haddps xmm2, xmm2 -> {-1, -1, -1, -1}
    op({0x0F, 0x11, 0x15}); addr(0x00402120u);
    op({0x0F, 0x28, 0xE8});                          // movaps xmm5, xmm0
    op({0xF3, 0x0F, 0xC2, 0xE9, 0x01});              // cmpss xmm5, xmm1(int bits: tiny float), LT -> 1 < 1.4e-45? no -> 0
    op({0x66, 0x0F, 0x7E, 0xEA});                    // movd edx, xmm5
    op({0x89, 0x1D}); addr(0x00402190u);
    op({0x89, 0x0D}); addr(0x00402194u);
    op({0x89, 0x15}); addr(0x00402198u);
    op({0x31, 0xC0, 0xC3});

    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    const float f0[4] = {1.0f, -2.0f, 3.7f, -4.5f};
    assert(exec.WriteGuestBytes(0x00402000u, f0, 16));
    auto res = exec.RunFromEntry();
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] SSE error: " << res.error << "\n";
    assert(res.halted_cleanly);
    int32_t iv[4]{}; float f[4]{};
    assert(exec.ReadGuestBytes(0x00402100u, iv, 16));
    assert(iv[0] == 1 && iv[1] == -2 && iv[2] == 3 && iv[3] == -4);
    assert(exec.ReadGuestBytes(0x00402110u, f, 16));
    assert(f[0] == 1.0f && f[1] == 1.0f && f[2] == 3.7f && f[3] == 3.7f);
    assert(exec.ReadGuestBytes(0x00402120u, f, 16));
    assert(f[0] == -1.0f && f[1] == -1.0f && f[2] == -1.0f && f[3] == -1.0f);
    uint32_t ebx = 0, ecx = 0, edx = 1;
    assert(exec.ReadGuestU32(0x00402190u, ebx));
    assert(exec.ReadGuestU32(0x00402194u, ecx));
    assert(exec.ReadGuestU32(0x00402198u, edx));
    assert(ebx == 0xAu);
    assert(ecx == 0x3u);
    assert(edx == 0u);
    std::cout << "[test_x86_hybrid] SSE CMPPS/MOVMSKPS/CVTDQ2PS/CVTTPS2DQ/CMPSS, SSE3 MOVSLDUP/HADDPS OK.\n";
}

const char* PolicyName(macky::X86HybridExecutor::ClockPolicy p) {
    return p == macky::X86HybridExecutor::ClockPolicy::kWallSync ? "wall" : "det";
}

struct TimedRun {
    macky::HybridRunResult res;
    double wall_ms = 0.0;
    macky::X86HybridExecutor::ClockSyncStats sync;
};

// Runs `code` (imports in IAT order from 0x403060) under `policy`; `setup` may register handlers.
TimedRun RunTimed(const std::vector<uint8_t>& code, const std::vector<std::string>& imports,
                  macky::X86HybridExecutor::ClockPolicy policy, uint64_t max_steps,
                  const std::function<void(macky::X86HybridExecutor&)>& setup = {}) {
    auto bytes = BuildImportPe32(code, imports);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    exec.SetClockPolicy(policy);
    assert(exec.LoadPe(pe));
    if (setup) setup(exec);
    TimedRun r;
    const auto t0 = std::chrono::steady_clock::now();
    r.res = exec.RunFromEntry(max_steps);
    r.wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    r.sync = exec.GetClockSyncStats();
    return r;
}

/**
 * A busy wait on QueryPerformanceCounter for 20 ms (a frame limiter or a player that spins on the
 * clock). Deterministic: every query adds at least 1 us (strictly increasing clock), so the wait
 * is ~20000 queries and ends as fast as the host runs them, ahead of real time. Wall sync: a
 * query never moves the clock past the host's, so the wait ends after ~20 ms of real time with
 * a few hundred thousand steps (not the 20M a steps-only 20 ms would take). Also the benchmark of
 * one time import (7-instruction loop + QPC, interpreted), printed for both policies.
 */
void TestBusyWaitOnQpcFollowsWall() {
    // IAT: 0x403060 QueryPerformanceCounter
    const std::vector<uint8_t> code = {
        0x68, 0x00, 0x20, 0x40, 0x00,             // push 0x402000
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [QPC]            (start)
        0x33, 0xF6,                               // xor esi, esi
        0x68, 0x08, 0x20, 0x40, 0x00,             // loop: push 0x402008
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [QPC]            (now)
        0x46,                                     // inc esi
        0xA1, 0x08, 0x20, 0x40, 0x00,             // mov eax, [0x402008]
        0x2B, 0x05, 0x00, 0x20, 0x40, 0x00,       // sub eax, [0x402000]
        0x3D, 0x40, 0x0D, 0x03, 0x00,             // cmp eax, 200000 (20 ms at 10 MHz)
        0x72, 0xE2,                               // jb loop
        0x8B, 0xC6,                               // mov eax, esi (iterations)
        0xC3,                                     // ret
    };
    using P = macky::X86HybridExecutor::ClockPolicy;
    const TimedRun det = RunTimed(code, {"QueryPerformanceCounter"}, P::kDeterministic, 100000000);
    const TimedRun wall = RunTimed(code, {"QueryPerformanceCounter"}, P::kWallSync, 100000000);
    assert(det.res.halted_cleanly && wall.res.halted_cleanly);
    assert(det.res.exit_eax >= 19000u && det.res.exit_eax <= 20001u); // 1 us per query
    assert(wall.wall_ms >= 19.0 && wall.wall_ms < 500.0);             // real time, not ahead
    assert(wall.res.exit_eax <= 20001u);                              // never 2 queries per host us
    assert(wall.res.steps_executed < 2000000u);                       // no 20M steps burned
    const double det_ns = det.wall_ms * 1e6 / det.res.exit_eax, wall_ns = wall.wall_ms * 1e6 / wall.res.exit_eax;
    std::cout << "[test_x86_hybrid] busy wait on QPC, 20 ms: det " << det.res.exit_eax << " queries in " << det.wall_ms
              << " ms wall (" << det_ns << " ns per QPC iteration), wall " << wall.res.exit_eax << " queries in "
              << wall.wall_ms << " ms (" << wall_ns << " ns/iteration, " << wall.res.steps_executed << " steps, "
              << wall.sync.catchups << " catch-ups) OK.\n";
}

/**
 * Sleep(30) and WaitForSingleObject(never-signaled event, 30) on the only thread. Deterministic:
 * the idle clock jumps at once (no real wait). Wall sync: the jump waits on the host until real
 * time gets there (the guest never runs ahead of the wall while idle), and the 30 ms still read 30.
 */
void TestTimedWaitsPacedByWall() {
    using P = macky::X86HybridExecutor::ClockPolicy;
    // IAT: 0x403060 Sleep, 0x403064 GetTickCount
    const std::vector<uint8_t> sleep_code = {
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x8B, 0xF0,                               // mov esi, eax
        0x6A, 0x1E,                               // push 30
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [Sleep]
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x2B, 0xC6,                               // sub eax, esi
        0xC3,                                     // ret
    };
    // IAT: 0x403060 CreateEventA, 0x403064 WaitForSingleObject
    const std::vector<uint8_t> wait_code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x01, 0x6A, 0x00, // CreateEventA(NULL, manual, unsignaled, NULL)
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateEventA]
        0x6A, 0x1E, 0x50,                         // push 30, push eax
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [WaitForSingleObject]
        0xC3,                                     // ret (WAIT_TIMEOUT)
    };
    for (P p : {P::kDeterministic, P::kWallSync}) {
        const TimedRun s = RunTimed(sleep_code, {"Sleep", "GetTickCount"}, p, 1000000);
        // Floor exact: Sleep(30) never reads less than 30 ms. Ceiling tolerant: under wall sync a
        // late host wake-up (usleep oversleeps on a loaded machine) is real elapsed time that the
        // clock reports, as on Windows; only a runaway (seconds) would be a bug.
        assert(s.res.halted_cleanly && s.res.exit_eax >= 30u && s.res.exit_eax <= 1500u);
        const TimedRun w = RunTimed(wait_code, {"CreateEventA", "WaitForSingleObject"}, p, 1000000);
        assert(w.res.halted_cleanly && w.res.exit_eax == 0x102u); // WAIT_TIMEOUT
        if (p == P::kWallSync) {
            assert(s.wall_ms >= 28.0 && s.sync.idle_waits > 0u);
            assert(w.wall_ms >= 28.0 && w.sync.idle_waits > 0u);
        } else {
            assert(s.wall_ms < 250.0 && w.wall_ms < 250.0); // instant jumps (idle_waits == 0 below is the exact check)
            assert(s.sync.idle_waits == 0u && s.sync.catchups == 0u);
        }
        std::cout << "[test_x86_hybrid] Sleep(30) / WaitForSingleObject(30) (" << PolicyName(p) << "): " << s.wall_ms
                  << " / " << w.wall_ms << " ms wall OK.\n";
    }
}

/**
 * A host hitch (here an import that blocks the host 400 ms, like a cold compile or a debugger
 * stop) is not handed to the guest whole under wall sync: one catch-up adds at most 250 ms and
 * the rest is forgiven. The deterministic clock never sees it.
 */
void TestHostHitchCatchUpIsCapped() {
    using P = macky::X86HybridExecutor::ClockPolicy;
    // IAT: 0x403060 GetTickCount, 0x403064 HostStall (test-only import)
    const std::vector<uint8_t> code = {
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x8B, 0xF0,                               // mov esi, eax
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [HostStall]
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x2B, 0xC6,                               // sub eax, esi
        0xC3,                                     // ret
    };
    auto stall = [](macky::X86HybridExecutor& e) {
        e.RegisterImportHandler("HostStall", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor&) -> bool {
            usleep(400000);
            cpu.regs[0] = 0;
            return true;
        });
    };
    const TimedRun det = RunTimed(code, {"GetTickCount", "HostStall"}, P::kDeterministic, 100000, stall);
    const TimedRun wall = RunTimed(code, {"GetTickCount", "HostStall"}, P::kWallSync, 100000, stall);
    assert(det.res.halted_cleanly && wall.res.halted_cleanly);
    assert(det.res.exit_eax <= 1u);
    assert(wall.res.exit_eax >= 249u && wall.res.exit_eax <= 350u); // cap 250 + host oversleep slack; uncapped would be >= 400
    assert(wall.sync.forgiven_us >= 100000u);
    std::cout << "[test_x86_hybrid] host hitch of 400 ms: det " << det.res.exit_eax << " ms, wall " << wall.res.exit_eax
              << " ms (forgiven " << wall.sync.forgiven_us / 1000 << " ms) OK.\n";
}

/**
 * QueueUserAPC wakes a thread blocked in SleepEx(INFINITE, TRUE): the APC runs in that thread
 * and SleepEx returns WAIT_IO_COMPLETION. EA's GZ threads sleep this way and are woken by an
 * empty APC; before the fix the APC was dropped and the sleeper never woke (the join hangs).
 */
void TestQueueUserApcWakesAlertableSleep(macky::X86HybridExecutor::ClockPolicy policy) {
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
    exec.SetClockPolicy(policy);
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(2000000);
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0xC0u); // WAIT_IO_COMPLETION
    uint32_t apc_data = 0;
    assert(exec.ReadGuestU32(0x00402000u, apc_data));
    assert(apc_data == 0x11223344u);
    std::cout << "[test_x86_hybrid] QueueUserAPC wakes SleepEx(INFINITE, TRUE) (" << PolicyName(policy) << ") OK.\n";
}

/**
 * Sleep stops only the calling thread: while main sleeps 10 ms a busy worker gets ~10 ms of
 * virtual CPU (1000 steps/us). Before, Sleep jumped the global clock and the worker got a
 * single 4096-step quantum, so a real-time thread (EA's audio mixer) starved everyone else.
 */
void TestSleepOnlyBlocksCaller(macky::X86HybridExecutor::ClockPolicy policy) {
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
    exec.SetClockPolicy(policy);
    assert(exec.LoadPe(pe));
    const auto t0 = std::chrono::steady_clock::now();
    auto res = exec.RunFromEntry(50000000);
    const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    assert(res.halted_cleanly);
    uint32_t spins = 0;
    assert(exec.ReadGuestU32(0x00402000u, spins));
    if (policy == macky::X86HybridExecutor::ClockPolicy::kDeterministic) {
        assert(res.exit_eax >= 10u && res.exit_eax <= 12u);
        assert(spins > 4000000u); // ~5M two-instruction iterations in 10 ms
    } else {
        // Wall sync: the sleeper wakes on real time (the switch catch-up) even though the busy
        // worker never waits; the worker got what the host ran in those 10 ms. What matters: Sleep lasts at
        // least what was asked, the worker ran while the caller slept (it blocks only the caller), and the
        // caller does come back (the old starvation bug never returned). The ceiling is loose on purpose:
        // a loaded host can stretch a 10 ms sleep to far more than 60 ms without anything being wrong.
        assert(res.exit_eax >= 10u && res.exit_eax <= 5000u);
        assert(spins > 0u && wall_ms >= 9.0);
    }
    std::cout << "[test_x86_hybrid] Sleep blocks only the caller (" << PolicyName(policy) << ", " << spins
              << " worker spins, " << res.exit_eax << " ms virtual, " << wall_ms << " ms wall) OK.\n";
}

/**
 * A full DirectSound FIFO must not freeze the other guest threads (wall sync, live device). An
 * "audio" thread writes to a looping buffer in a tight Lock/Unlock loop (each call pumps the mixer)
 * while the main thread counts 20000 iterations, each with a host call (Work, a no-op import).
 * The device is stopped (DirectSoundPauseDumpDevice: output paused, device lost), so the FIFO stays
 * at its high-water mark. It used to be the guest clock running ahead of the device that kept it
 * full; wall sync now holds a busy lead back (TestFastHostDoesNotRunClockAhead), so a stalled device
 * is what is left. Guest threads are fibers on one host thread: the old pump slept the host
 * (AdvanceClock's wait, up to 250 ms per pump against a stopped device) and the counter crawled;
 * Sims 2 spent 65-85 % of the host there opening the family panel (2026-12-06). Now the import never
 * waits and the loop takes milliseconds. MACKY_DUMP_AUDIO gives the headless mixer a fake device
 * (no speakers in a test).
 */
void TestFullAudioFifoDoesNotFreezeOtherThreads() {
    using P = macky::X86HybridExecutor::ClockPolicy;
    // IAT: 0x403060 CreateThread, 64 DirectSoundCreate, 68 Sleep, 6C Work, 70 Mark
    // Data: 0x402000 IDirectSound*, 04 IDirectSoundBuffer*, 10 main counter, 14 audio counter,
    // 18 audio ready, 20 DSBUFFERDESC, 60 WAVEFORMATEX, 90..9C Lock outputs (p1, b1, p2, b2).
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (audio thread)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0, 0
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0x83, 0x3D, 0x18, 0x20, 0x40, 0x00, 0x00, // wait: cmp dword [ready], 0
        0x75, 0x0A,                               // jnz go
        0x6A, 0x01,                               // push 1
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]
        0xEB, 0xED,                               // jmp wait
        0x68, 0x64, 0x00, 0x00, 0x00,             // go: push 100
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]   (the FIFO fills: the device is stopped)
        0xFF, 0x15, 0x70, 0x30, 0x40, 0x00,       // call [Mark]
        0xBF, 0x20, 0x4E, 0x00, 0x00,             // mov edi, 20000
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // loop: call [Work]
        0xFF, 0x05, 0x10, 0x20, 0x40, 0x00,       // inc dword [main counter]
        0x4F,                                     // dec edi
        0x75, 0xF1,                               // jnz loop
        0xFF, 0x15, 0x70, 0x30, 0x40, 0x00,       // call [Mark]
        0xA1, 0x10, 0x20, 0x40, 0x00,             // mov eax, [main counter]
        0xC3,                                     // ret
    };
    code.resize(0x100, 0xCC);
    std::vector<uint8_t> audio = {                // 0x401100
        0x6A, 0x00, 0x68, 0x00, 0x20, 0x40, 0x00, 0x6A, 0x00, // DirectSoundCreate(NULL, &ds, NULL)
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,
        0x6A, 0x00, 0x68, 0x04, 0x20, 0x40, 0x00, // push NULL, &dsb
        0x68, 0x20, 0x20, 0x40, 0x00,             // push &desc
        0xA1, 0x00, 0x20, 0x40, 0x00, 0x50,       // push ds
        0x8B, 0x08, 0xFF, 0x51, 0x0C,             // call [vtbl + 0x0C] CreateSoundBuffer
        0x6A, 0x01, 0x6A, 0x00, 0x6A, 0x00,       // push DSBPLAY_LOOPING, 0, 0
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x30,             // call [vtbl + 0x30] Play
        0xC7, 0x05, 0x18, 0x20, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, // mov dword [ready], 1
    };
    const size_t aloop = audio.size();
    const std::vector<uint8_t> body = {
        0x6A, 0x00,                               // push 0 (flags)
        0x68, 0x9C, 0x20, 0x40, 0x00,             // push &b2
        0x68, 0x98, 0x20, 0x40, 0x00,             // push &p2
        0x68, 0x94, 0x20, 0x40, 0x00,             // push &b1
        0x68, 0x90, 0x20, 0x40, 0x00,             // push &p1
        0x68, 0x00, 0x04, 0x00, 0x00,             // push 1024
        0x6A, 0x00,                               // push 0 (offset)
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x2C,             // call [vtbl + 0x2C] Lock
        0xFF, 0x35, 0x9C, 0x20, 0x40, 0x00,       // push [b2]
        0xFF, 0x35, 0x98, 0x20, 0x40, 0x00,       // push [p2]
        0xFF, 0x35, 0x94, 0x20, 0x40, 0x00,       // push [b1]
        0xFF, 0x35, 0x90, 0x20, 0x40, 0x00,       // push [p1]
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x4C,             // call [vtbl + 0x4C] Unlock
        0xFF, 0x05, 0x14, 0x20, 0x40, 0x00,       // inc dword [audio counter]
    };
    audio.insert(audio.end(), body.begin(), body.end());
    audio.push_back(0xE9);                        // jmp aloop
    PushU32(audio, static_cast<uint32_t>(static_cast<int32_t>(aloop) - static_cast<int32_t>(audio.size() + 4)));
    code.insert(code.end(), audio.begin(), audio.end());
    assert(code.size() <= 0x200);

    const fs::path wav = fs::temp_directory_path() / ("macky_x86_audio_fifo_" + std::to_string(::getpid()) + ".wav");
    setenv("MACKY_NO_AUDIO", "1", 1);
    setenv("MACKY_DUMP_AUDIO", wav.c_str(), 1);
    std::vector<std::chrono::steady_clock::time_point> marks;
    std::vector<uint32_t> audio_at_mark;
    auto setup = [&marks, &audio_at_mark](macky::X86HybridExecutor& e) {
        e.RegisterImportHandler("Work", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor&) -> bool {
            cpu.regs[0] = 0;
            return true;
        });
        e.RegisterImportHandler("Mark", [&marks, &audio_at_mark](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            marks.push_back(std::chrono::steady_clock::now());
            uint32_t n = 0;
            ex.ReadGuestU32(0x00402014u, n);
            audio_at_mark.push_back(n);
            cpu.regs[0] = 0;
            return true;
        });
        const uint32_t desc[5] = {20u, 0xE0u /* CTRLVOLUME|PAN|FREQUENCY */, 8192u, 0u, 0x00402060u};
        assert(e.WriteGuestBytes(0x00402020u, desc, sizeof(desc)));
        const uint8_t wfx[18] = {1, 0, 1, 0, 0x44, 0xAC, 0, 0, 0x88, 0x58, 0x01, 0, 2, 0, 16, 0, 0, 0}; // PCM mono 44.1k 16-bit
        assert(e.WriteGuestBytes(0x00402060u, wfx, sizeof(wfx)));
    };
    const uint64_t wait_us0 = macky::DirectSoundHostWaitMicros();
    macky::DirectSoundPauseDumpDevice(true);
    const TimedRun r = RunTimed(code, {"CreateThread", "DirectSoundCreate", "Sleep", "Work", "Mark"}, P::kWallSync,
                                50000000, setup);
    macky::DirectSoundPauseDumpDevice(false);
    unsetenv("MACKY_DUMP_AUDIO");
    unsetenv("MACKY_NO_AUDIO");
    for (const auto& entry : fs::directory_iterator(wav.parent_path())) {
        if (entry.path().filename().string().rfind(wav.stem().string(), 0) == 0) fs::remove(entry.path());
    }
    if (!r.res.halted_cleanly) std::cerr << "[test_x86_hybrid] audio FIFO run error: " << r.res.error << "\n";
    assert(r.res.halted_cleanly && r.res.exit_eax == 20000u);
    assert(marks.size() == 2 && audio_at_mark.size() == 2);
    assert(audio_at_mark[1] > audio_at_mark[0]); // the audio thread kept pumping into the full FIFO meanwhile
    const double loop_ms = std::chrono::duration<double, std::milli>(marks[1] - marks[0]).count();
    // Main assertion: the import never waited on the host (the mixer's own backpressure counter).
    // The old wait slept up to 250 ms per pump against the stopped device, seconds in total.
    assert(macky::DirectSoundHostWaitMicros() == wait_us0);
    if (loop_ms >= 2000.0) std::cerr << "[test_x86_hybrid] loop_ms=" << loop_ms << "\n";
    assert(loop_ms < 2000.0); // loose wall backstop
    std::cout << "[test_x86_hybrid] full DirectSound FIFO does not freeze the other threads (wall): 20000 iterations, "
              << "device stopped, in " << loop_ms << " ms wall, "
              << audio_at_mark[1] - audio_at_mark[0] << " audio Lock/Unlock meanwhile) OK.\n";
}

/**
 * A host faster than the virtual CPU (native ARM64 code at 1.0-1.7G steps/s, over the 1000 steps/us
 * the clock counts) must not make guest time run faster than real time under wall sync: a faster
 * host is a faster CPU, as on a real PC. A test import stands in for one million instructions the
 * host ran in ~0 us (AdvanceVirtualClock(1000), the same sum steps / 1000 + offset). 2000 of them in
 * a busy loop: deterministic, GetTickCount reads 2 s; wall sync, it reads the few ms that really
 * passed. Before, nothing held a busy lead back (only an idle one): Sims 2's [perf] showed
 * virt/wall 1.27-1.92 at 1.0-1.7G steps/s while loading or moving the camera (2026-12-07), so the
 * game ran fast and the audio pump dropped the difference.
 */
void TestFastHostDoesNotRunClockAhead(macky::X86HybridExecutor::ClockPolicy policy) {
    // IAT: 0x403060 GetTickCount, 0x403064 Burst (test-only import)
    const std::vector<uint8_t> code = {
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x8B, 0xF0,                               // mov esi, eax
        0xBF, 0xD0, 0x07, 0x00, 0x00,             // mov edi, 2000
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // loop: call [Burst]  (+1 ms of instructions)
        0x4F,                                     // dec edi
        0x75, 0xF7,                               // jnz loop
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x2B, 0xC6,                               // sub eax, esi
        0xC3,                                     // ret
    };
    auto burst = [](macky::X86HybridExecutor& e) {
        e.RegisterImportHandler("Burst", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            ex.AdvanceVirtualClock(1000);
            cpu.regs[0] = 0;
            return true;
        });
    };
    const TimedRun r = RunTimed(code, {"GetTickCount", "Burst"}, policy, 1000000, burst);
    assert(r.res.halted_cleanly);
    if (policy == macky::X86HybridExecutor::ClockPolicy::kDeterministic) {
        assert(r.res.exit_eax >= 2000u && r.res.exit_eax <= 2001u);
    } else {
        if (r.res.exit_eax > r.wall_ms + 5.0)
            std::cerr << "[test_x86_hybrid] fast host: " << r.res.exit_eax << " ms virtual in " << r.wall_ms << " ms wall\n";
        assert(r.res.exit_eax <= r.wall_ms + 5.0); // never ahead of the wall (1 ms lead + rounding)
        assert(r.sync.held_us >= 1500000u);         // the 2 s of bursts were held back, not paid at idle
    }
    std::cout << "[test_x86_hybrid] host faster than the virtual CPU (" << PolicyName(policy) << "): 2000 ms of "
              << "instructions read " << r.res.exit_eax << " ms in " << r.wall_ms << " ms wall OK.\n";
}

/**
 * The live symptom of the lead above (Sims 2, 2026-12-07): music crackling and cut at every load and
 * "damaged" while moving the camera fast. An audio thread pumps a looping DirectSound buffer every
 * 10 ms (GetCurrentPosition + Sleep(10), EA's mixer tick) while the main thread runs bursts of
 * native-speed work (0.5 ms of instructions in ~0 us each) until GetTickCount says 600 ms passed.
 * The wall-synced pump never waits, so every virtual ms beyond the device's real ms was dropped
 * (with fades): ~500 ms of the 600. Holding the clock on the wall makes the producer follow the
 * device: nothing dropped beyond startup slack. MACKY_DUMP_AUDIO gives the headless mixer a fake
 * device that drains on the wall clock.
 */
void TestFastHostDoesNotDropAudio() {
    using P = macky::X86HybridExecutor::ClockPolicy;
    // IAT: 0x403060 CreateThread, 64 DirectSoundCreate, 68 Sleep, 6C Burst, 70 Mark, 74 GetTickCount
    // Data: 0x402000 IDirectSound*, 04 IDirectSoundBuffer*, 18 audio ready, 20 DSBUFFERDESC,
    // 60 WAVEFORMATEX, 90/98 GetCurrentPosition outputs.
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (audio thread)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0, 0
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0x83, 0x3D, 0x18, 0x20, 0x40, 0x00, 0x00, // wait: cmp dword [ready], 0
        0x75, 0x0A,                               // jnz go
        0x6A, 0x01,                               // push 1
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]
        0xEB, 0xED,                               // jmp wait
        0x68, 0x64, 0x00, 0x00, 0x00,             // go: push 100
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]   (the device primes)
        0xFF, 0x15, 0x70, 0x30, 0x40, 0x00,       // call [Mark]
        0xFF, 0x15, 0x74, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x8B, 0xF0,                               // mov esi, eax
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // loop: call [Burst]  (+0.5 ms of instructions)
        0xFF, 0x15, 0x74, 0x30, 0x40, 0x00,       // call [GetTickCount]
        0x2B, 0xC6,                               // sub eax, esi
        0x3D, 0x58, 0x02, 0x00, 0x00,             // cmp eax, 600
        0x72, 0xEB,                               // jb loop
        0xFF, 0x15, 0x70, 0x30, 0x40, 0x00,       // call [Mark]   (keeps eax)
        0xC3,                                     // ret  (virtual ms of the loop)
    };
    code.resize(0x100, 0xCC);
    std::vector<uint8_t> audio = {                // 0x401100
        0x6A, 0x00, 0x68, 0x00, 0x20, 0x40, 0x00, 0x6A, 0x00, // DirectSoundCreate(NULL, &ds, NULL)
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,
        0x6A, 0x00, 0x68, 0x04, 0x20, 0x40, 0x00, // push NULL, &dsb
        0x68, 0x20, 0x20, 0x40, 0x00,             // push &desc
        0xA1, 0x00, 0x20, 0x40, 0x00, 0x50,       // push ds
        0x8B, 0x08, 0xFF, 0x51, 0x0C,             // call [vtbl + 0x0C] CreateSoundBuffer
        0x6A, 0x01, 0x6A, 0x00, 0x6A, 0x00,       // push DSBPLAY_LOOPING, 0, 0
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x30,             // call [vtbl + 0x30] Play
        0xC7, 0x05, 0x18, 0x20, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, // mov dword [ready], 1
    };
    const size_t aloop = audio.size();
    const std::vector<uint8_t> body = {
        0x68, 0x98, 0x20, 0x40, 0x00,             // push &write
        0x68, 0x90, 0x20, 0x40, 0x00,             // push &play
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x10,             // call [vtbl + 0x10] GetCurrentPosition (pumps)
        0x6A, 0x0A,                               // push 10
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]
    };
    audio.insert(audio.end(), body.begin(), body.end());
    audio.push_back(0xE9);                        // jmp aloop
    PushU32(audio, static_cast<uint32_t>(static_cast<int32_t>(aloop) - static_cast<int32_t>(audio.size() + 4)));
    code.insert(code.end(), audio.begin(), audio.end());
    assert(code.size() <= 0x200);

    const fs::path wav = fs::temp_directory_path() / ("macky_x86_audio_lead_" + std::to_string(::getpid()) + ".wav");
    setenv("MACKY_NO_AUDIO", "1", 1);
    setenv("MACKY_DUMP_AUDIO", wav.c_str(), 1);
    std::vector<std::chrono::steady_clock::time_point> marks;
    std::vector<uint64_t> dropped_at_mark;
    auto setup = [&marks, &dropped_at_mark](macky::X86HybridExecutor& e) {
        e.RegisterImportHandler("Burst", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            ex.AdvanceVirtualClock(500);
            cpu.regs[0] = 0;
            return true;
        });
        e.RegisterImportHandler("Mark", [&marks, &dropped_at_mark](macky::HybridCpuState&, macky::X86HybridExecutor&) -> bool {
            marks.push_back(std::chrono::steady_clock::now());
            dropped_at_mark.push_back(macky::DirectSoundDroppedFrames());
            return true; // eax untouched
        });
        const uint32_t desc[5] = {20u, 0xE0u /* CTRLVOLUME|PAN|FREQUENCY */, 8192u, 0u, 0x00402060u};
        assert(e.WriteGuestBytes(0x00402020u, desc, sizeof(desc)));
        const uint8_t wfx[18] = {1, 0, 1, 0, 0x44, 0xAC, 0, 0, 0x88, 0x58, 0x01, 0, 2, 0, 16, 0, 0, 0}; // PCM mono 44.1k 16-bit
        assert(e.WriteGuestBytes(0x00402060u, wfx, sizeof(wfx)));
    };
    const TimedRun r = RunTimed(code, {"CreateThread", "DirectSoundCreate", "Sleep", "Burst", "Mark", "GetTickCount"},
                                P::kWallSync, 500000000, setup);
    unsetenv("MACKY_DUMP_AUDIO");
    unsetenv("MACKY_NO_AUDIO");
    for (const auto& entry : fs::directory_iterator(wav.parent_path())) {
        if (entry.path().filename().string().rfind(wav.stem().string(), 0) == 0) fs::remove(entry.path());
    }
    if (!r.res.halted_cleanly) std::cerr << "[test_x86_hybrid] fast-host audio run error: " << r.res.error << "\n";
    assert(r.res.halted_cleanly && r.res.exit_eax >= 600u);
    assert(marks.size() == 2 && dropped_at_mark.size() == 2);
    const double loop_ms = std::chrono::duration<double, std::milli>(marks[1] - marks[0]).count();
    const double dropped_ms = static_cast<double>(dropped_at_mark[1] - dropped_at_mark[0]) * 1000.0 / 44100.0;
    if (dropped_ms >= 100.0 || loop_ms < 550.0)
        std::cerr << "[test_x86_hybrid] fast host: " << dropped_ms << " ms of audio dropped, loop " << loop_ms
                  << " ms wall for " << r.res.exit_eax << " ms virtual\n";
    assert(loop_ms >= 550.0);    // 600 ms of guest time took 600 ms of real time (was a few ms)
    assert(dropped_ms < 100.0);  // was ~500 ms; what is left is a host hitch's slack (50 ms pending cap)
    std::cout << "[test_x86_hybrid] host faster than the virtual CPU keeps the audio whole (wall): " << r.res.exit_eax
              << " ms virtual in " << loop_ms << " ms wall, " << dropped_ms << " ms of audio dropped OK.\n";
}

// A hand-written "lifted" function standing in for a long native stretch of a loading thread (Sims 2:
// 1.2-2.0G steps/s, interp ~1 %, held 500-1100 ms/s while the music changes track): it runs for
// `spin_ms` of real time at 1.5 guest instructions per host ns and only calls a leaf import
// (GetLastError, as the hot EnterCriticalSection / HeapAlloc / TlsGetValue of a load do), or, with
// `with_imports` off, no import at all and only the back-edge check the lifter emits on loops.
namespace starve_lifted {
constexpr uint32_t kSpin = 0x00401080u;
constexpr uint32_t kIatGetLastError = 0x00403070u;
double spin_ms = 300.0;
bool with_imports = true;
uint64_t preempt_calls = 0;

void Spin(macky_lifted::X86State& s) {
    const uint32_t ret_site = kSpin + 6u; // where its "call [GetLastError]" would return
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const auto t1 = std::chrono::steady_clock::now();
        if (std::chrono::duration<double, std::milli>(t1 - t0).count() >= spin_ms) break;
        while (std::chrono::steady_clock::now() - t1 < std::chrono::microseconds(5)) {
        }
        s.icount += 7500u; // 5 us of a host running 1.5G guest instructions per second
        if (with_imports) {
            s.esp -= 4u;
            std::memcpy(s.guest_mem + s.esp, &ret_site, 4);
            s.import_call(s, kIatGetLastError, "KERNEL32.dll!GetLastError");
            assert(s.eip == ret_site);
        } else if (s.icount >= s.preempt_at) { // what X86StaticLifter emits before a backward jump
            ++preempt_calls;
            s.preempt(s);
        }
    }
    s.icount += 1u; // ret
    std::memcpy(&s.eip, s.guest_mem + s.esp, 4);
    s.esp += 4u;
}

bool Call(macky_lifted::X86State* s, uint32_t va) {
    if (va != kSpin) return false;
    Spin(*s);
    return true;
}
} // namespace starve_lifted

/**
 * The music cut at every track change while loading (Sims 2, 2026-12-07: underruns 0.4-1.4/s and
 * 30-100 ms/s of audio dropped only in the [perf] windows with steps/s > 1000M). EA's mixer thread
 * (0x10a8831, created at THREAD_PRIORITY_TIME_CRITICAL by 0x10a88dc) sleeps to a 10 ms tick and
 * refills the DirectSound buffers; every DirectSound call also feeds the host FIFO (PumpAudio).
 * Guest threads are fibers on one host thread and lifted ARM64 code only switched threads at an
 * import that asked to (Sleep, a wait, a blocked call): a long native stretch whose imports are all
 * leaves (EnterCriticalSection, HeapAlloc...) or that has none kept the mixer off the CPU long
 * after its Sleep ended, the 80 ms FIFO ran dry (underrun) and the next pump dropped the rest. On
 * Windows the woken time-critical thread preempts the loader at once. Here the main thread spins
 * natively for 300 ms while an audio thread does GetCurrentPosition + Sleep(10): it must keep its
 * ~10 ms cadence (no underrun, nothing dropped).
 */
void TestNativeLoopDoesNotStarveAudioThread(bool with_imports) {
    using P = macky::X86HybridExecutor::ClockPolicy;
    // IAT: 0x403060 CreateThread, 64 DirectSoundCreate, 68 Sleep, 6C Mark, 70 GetLastError
    // Data: 0x402000 IDirectSound*, 04 IDirectSoundBuffer*, 14 audio iterations, 18 audio ready,
    // 20 DSBUFFERDESC, 60 WAVEFORMATEX, 90/98 GetCurrentPosition outputs.
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (audio thread)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0, 0
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0x83, 0x3D, 0x18, 0x20, 0x40, 0x00, 0x00, // wait: cmp dword [ready], 0
        0x75, 0x0A,                               // jnz go
        0x6A, 0x01,                               // push 1
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]
        0xEB, 0xED,                               // jmp wait
        0x68, 0x64, 0x00, 0x00, 0x00,             // go: push 100
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]   (the device primes)
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // call [Mark]
    };
    code.push_back(0xE8);                         // call Spin (hand-lifted)
    PushU32(code, starve_lifted::kSpin - (0x00401000u + static_cast<uint32_t>(code.size()) + 4u));
    const std::vector<uint8_t> tail = {
        0x6A, 0x1E,                               // push 30
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]   (the audio thread pumps what is pending)
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // call [Mark]
        0xC3,                                     // ret
    };
    code.insert(code.end(), tail.begin(), tail.end());
    assert(code.size() <= 0x80);
    code.resize(0x80, 0xCC);
    code.push_back(0xC3);                         // 0x401080: Spin's bytes (never interpreted)
    code.resize(0x100, 0xCC);
    std::vector<uint8_t> audio = {                // 0x401100
        0x6A, 0x00, 0x68, 0x00, 0x20, 0x40, 0x00, 0x6A, 0x00, // DirectSoundCreate(NULL, &ds, NULL)
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,
        0x6A, 0x00, 0x68, 0x04, 0x20, 0x40, 0x00, // push NULL, &dsb
        0x68, 0x20, 0x20, 0x40, 0x00,             // push &desc
        0xA1, 0x00, 0x20, 0x40, 0x00, 0x50,       // push ds
        0x8B, 0x08, 0xFF, 0x51, 0x0C,             // call [vtbl + 0x0C] CreateSoundBuffer
        0x6A, 0x01, 0x6A, 0x00, 0x6A, 0x00,       // push DSBPLAY_LOOPING, 0, 0
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x30,             // call [vtbl + 0x30] Play
        0xC7, 0x05, 0x18, 0x20, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, // mov dword [ready], 1
    };
    const size_t aloop = audio.size();
    const std::vector<uint8_t> body = {
        0x68, 0x98, 0x20, 0x40, 0x00,             // push &write
        0x68, 0x90, 0x20, 0x40, 0x00,             // push &play
        0xA1, 0x04, 0x20, 0x40, 0x00, 0x50,       // push dsb
        0x8B, 0x08, 0xFF, 0x51, 0x10,             // call [vtbl + 0x10] GetCurrentPosition (pumps)
        0xFF, 0x05, 0x14, 0x20, 0x40, 0x00,       // inc dword [audio iterations]
        0x6A, 0x0A,                               // push 10
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [Sleep]
    };
    audio.insert(audio.end(), body.begin(), body.end());
    audio.push_back(0xE9);                        // jmp aloop
    PushU32(audio, static_cast<uint32_t>(static_cast<int32_t>(aloop) - static_cast<int32_t>(audio.size() + 4)));
    code.insert(code.end(), audio.begin(), audio.end());
    assert(code.size() <= 0x200);

    const fs::path wav = fs::temp_directory_path() / ("macky_x86_audio_starve_" + std::to_string(::getpid()) + ".wav");
    setenv("MACKY_NO_AUDIO", "1", 1);
    setenv("MACKY_DUMP_AUDIO", wav.c_str(), 1);
    struct MarkAt {
        std::chrono::steady_clock::time_point t;
        uint64_t dropped, underruns;
        uint32_t audio;
    };
    std::vector<MarkAt> marks;
    starve_lifted::with_imports = with_imports;
    starve_lifted::preempt_calls = 0;
    auto setup = [&marks](macky::X86HybridExecutor& e) {
        e.RegisterLiftedFunctions(&starve_lifted::Call, {starve_lifted::kSpin});
        e.RegisterImportHandler("Mark", [&marks](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            uint32_t n = 0;
            ex.ReadGuestU32(0x00402014u, n);
            marks.push_back({std::chrono::steady_clock::now(), macky::DirectSoundDroppedFrames(),
                             macky::DirectSoundUnderruns(), n});
            cpu.regs[0] = 0;
            return true;
        });
        const uint32_t desc[5] = {20u, 0xE0u /* CTRLVOLUME|PAN|FREQUENCY */, 8192u, 0u, 0x00402060u};
        assert(e.WriteGuestBytes(0x00402020u, desc, sizeof(desc)));
        const uint8_t wfx[18] = {1, 0, 1, 0, 0x44, 0xAC, 0, 0, 0x88, 0x58, 0x01, 0, 2, 0, 16, 0, 0, 0}; // PCM mono 44.1k 16-bit
        assert(e.WriteGuestBytes(0x00402060u, wfx, sizeof(wfx)));
    };
    const TimedRun r = RunTimed(code, {"CreateThread", "DirectSoundCreate", "Sleep", "Mark", "GetLastError"},
                                P::kWallSync, 50000000000ull, setup);
    unsetenv("MACKY_DUMP_AUDIO");
    unsetenv("MACKY_NO_AUDIO");
    for (const auto& entry : fs::directory_iterator(wav.parent_path())) {
        if (entry.path().filename().string().rfind(wav.stem().string(), 0) == 0) fs::remove(entry.path());
    }
    if (!r.res.halted_cleanly) std::cerr << "[test_x86_hybrid] native-starve run error: " << r.res.error << "\n";
    assert(r.res.halted_cleanly);
    assert(marks.size() == 2);
    const double spin_ms = std::chrono::duration<double, std::milli>(marks[1].t - marks[0].t).count();
    const uint32_t ticks = marks[1].audio - marks[0].audio;
    const double dropped_ms = static_cast<double>(marks[1].dropped - marks[0].dropped) * 1000.0 / 44100.0;
    const uint64_t underruns = marks[1].underruns - marks[0].underruns;
    const char* kind = with_imports ? "leaf imports only" : "no imports";
    std::cout << "[test_x86_hybrid] native loop (" << kind << ") for " << spin_ms << " ms wall: audio thread ran "
              << ticks << " ticks of 10 ms, " << underruns << " underruns, " << dropped_ms << " ms dropped";
    if (!with_imports) std::cout << ", " << starve_lifted::preempt_calls << " back-edge preemptions";
    std::cout << "\n";
    assert(spin_ms >= starve_lifted::spin_ms);
    // ~33 ticks in 300 + 30 ms; the old scheduler gave it none until the native function returned.
    assert(ticks >= static_cast<uint32_t>(starve_lifted::spin_ms / 10.0 * 0.7));
    assert(underruns == 0);
    assert(dropped_ms < 1.0);
    std::cout << "[test_x86_hybrid] native loop (" << kind << ") does not starve the audio thread (wall) OK.\n";
}

/**
 * GetSystemTimeAsFileTime (the CRT's time()) moves with the virtual clock. Sims2EP9's unique-ID
 * generator (0x407c7d) sleeps 250 ms until time() reaches the next second; with a constant
 * FILETIME that loop never ended and "Creating Pets" hung. Same loop here: wait until the
 * FILETIME has advanced one second, counting the Sleep(250) calls.
 */
void TestSystemTimeAdvancesWithVirtualClock(macky::X86HybridExecutor::ClockPolicy policy) {
    // IAT: 0x403060 GetSystemTimeAsFileTime, 0x403064 Sleep, 0x403068 GetLocalTime
    std::vector<uint8_t> code = {
        0x68, 0x00, 0x20, 0x40, 0x00,             // push 0x402000
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetSystemTimeAsFileTime]  (start)
        0x33, 0xF6,                               // xor esi, esi
        0x68, 0xFA, 0x00, 0x00, 0x00,             // loop: push 250
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [Sleep]
        0x46,                                     // inc esi
        0x68, 0x08, 0x20, 0x40, 0x00,             // push 0x402008
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [GetSystemTimeAsFileTime]  (now)
        0xA1, 0x08, 0x20, 0x40, 0x00,             // mov eax, [0x402008]
        0x8B, 0x15, 0x0C, 0x20, 0x40, 0x00,       // mov edx, [0x40200C]
        0x2B, 0x05, 0x00, 0x20, 0x40, 0x00,       // sub eax, [0x402000]
        0x1B, 0x15, 0x04, 0x20, 0x40, 0x00,       // sbb edx, [0x402004]
        0x75, 0x07,                               // jnz done
        0x3D, 0x80, 0x96, 0x98, 0x00,             // cmp eax, 10000000 (1 s in 100 ns)
        0x72, 0xC9,                               // jb loop
        0x89, 0x35, 0x10, 0x20, 0x40, 0x00,       // done: mov [0x402010], esi
        0x68, 0x20, 0x20, 0x40, 0x00,             // push 0x402020
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,       // call [GetLocalTime]
        0xC3,                                     // ret (eax = GetLocalTime's, unused)
    };
    auto bytes = BuildImportPe32(code, {"GetSystemTimeAsFileTime", "Sleep", "GetLocalTime"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    exec.SetClockPolicy(policy);
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(2000000); // a frozen clock never leaves the loop
    assert(res.halted_cleanly);
    uint32_t sleeps = 0, lo = 0, hi = 0;
    assert(exec.ReadGuestU32(0x00402010u, sleeps));
    assert(sleeps >= 4u && sleeps <= 5u); // ~4 x 250 ms reach one second (a frozen clock: never)
    assert(exec.ReadGuestU32(0x00402000u, lo) && exec.ReadGuestU32(0x00402004u, hi));
    const uint64_t start_ft = (static_cast<uint64_t>(hi) << 32) | lo;
    assert(start_ft > 133000000000000000ull); // the host's real date (after 2022), not a constant
    uint16_t st[8]{};
    assert(exec.ReadGuestBytes(0x00402020u, st, sizeof(st)));
    assert(st[0] >= 2022 && st[1] >= 1 && st[1] <= 12 && st[3] >= 1 && st[3] <= 31 && st[2] <= 6);
    std::cout << "[test_x86_hybrid] GetSystemTimeAsFileTime advances with the virtual clock (" << PolicyName(policy) << ", "
              << sleeps << " sleeps) OK.\n";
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


/**
 * Win32 SEH as MSVC uses it for C++ throw: main registers an outer handler at fs:[0], calls
 * inner (which registers its own) and inner raises 0xE06D7363. The search pass asks inner
 * (ContinueSearch) then outer, which calls RtlUnwind(own frame, 0, rec, 0x1234): inner's handler
 * runs again with EXCEPTION_UNWINDING and is unlinked; RtlUnwind returns EAX = 0x1234 with fs:[0]
 * = outer frame. Outer then restores ESP/EBP and jumps to the "catch" continuation, never
 * returning to RaiseException (as __CxxFrameHandler's _JumpToContinuation does). Before, any
 * RaiseException other than SetThreadName ended the run: "Unsupported wrapped import:
 * RaiseException" (Sims 2, cError@nGZCommandParser 'File not found' from "Learn to Play").
 * Bytes assembled with clang -target i386 (Intel syntax). Layout: 0x401000 main, 0x401080
 * continuation, 0x401100 outer handler, 0x401180 inner handler.
 */
void TestSehCatchThroughRtlUnwind() {
    std::vector<uint8_t> code = {
        0x55, 0x89, 0xE5, 0x56, 0x68, 0x00, 0x11, 0x40, 0x00, 0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00,
        0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00, 0x89, 0x25, 0x40, 0x20, 0x40, 0x00, 0x89, 0x2D, 0x44,
        0x20, 0x40, 0x00, 0xE8, 0x0A, 0x00, 0x00, 0x00, 0xB8, 0xAD, 0x0B, 0x00, 0x00, 0x59, 0x59, 0x5E,
        0x5D, 0xC3, 0x55, 0x89, 0xE5, 0x68, 0x80, 0x11, 0x40, 0x00, 0x64, 0xFF, 0x35, 0x00, 0x00, 0x00,
        0x00, 0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00, 0x89, 0x25, 0x48, 0x20, 0x40, 0x00, 0x68, 0x20,
        0x20, 0x40, 0x00, 0x6A, 0x03, 0x6A, 0x01, 0x68, 0x63, 0x73, 0x6D, 0xE0, 0xFF, 0x15, 0x60, 0x30,
        0x40, 0x00, 0xB8, 0xD2, 0xBA, 0x00, 0x00, 0xC9, 0xC3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x8B, 0x04, 0x24, 0x64, 0xA3, 0x00, 0x00, 0x00, 0x00, 0x83, 0xC4, 0x08, 0x64, 0x8B, 0x0D, 0x00,
        0x00, 0x00, 0x00, 0x89, 0x0D, 0x30, 0x20, 0x40, 0x00, 0xB8, 0x0D, 0x60, 0x00, 0x00, 0x5E, 0x5D,
        0xC3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x55, 0x89, 0xE5, 0x8B, 0x45, 0x08, 0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00, 0x75, 0x56, 0xFF,
        0x05, 0x00, 0x20, 0x40, 0x00, 0x8B, 0x08, 0x89, 0x0D, 0x04, 0x20, 0x40, 0x00, 0x8B, 0x48, 0x14,
        0x89, 0x0D, 0x08, 0x20, 0x40, 0x00, 0x8B, 0x48, 0x10, 0x89, 0x0D, 0x10, 0x20, 0x40, 0x00, 0x68,
        0x34, 0x12, 0x00, 0x00, 0x50, 0x6A, 0x00, 0xFF, 0x75, 0x0C, 0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,
        0xA3, 0x14, 0x20, 0x40, 0x00, 0x64, 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00, 0x89, 0x0D, 0x18, 0x20,
        0x40, 0x00, 0x8B, 0x25, 0x40, 0x20, 0x40, 0x00, 0x8B, 0x2D, 0x44, 0x20, 0x40, 0x00, 0xB8, 0x80,
        0x10, 0x40, 0x00, 0xFF, 0xE0, 0xFF, 0x05, 0x1C, 0x20, 0x40, 0x00, 0xB8, 0x01, 0x00, 0x00, 0x00,
        0x5D, 0xC3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x8B, 0x44, 0x24, 0x04, 0xF7, 0x40, 0x04, 0x02, 0x00, 0x00, 0x00, 0x74, 0x16, 0xFF, 0x05, 0x0C,
        0x20, 0x40, 0x00, 0x8B, 0x4C, 0x24, 0x08, 0x89, 0x0D, 0x50, 0x20, 0x40, 0x00, 0xB8, 0x01, 0x00,
        0x00, 0x00, 0xC3, 0xFF, 0x05, 0x54, 0x20, 0x40, 0x00, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3
    };
    auto bytes = BuildImportPe32(code, {"RaiseException", "RtlUnwind"});
    // .data 0x402020: EXCEPTION_RECORD params (MSVC magic, object, ThrowInfo)
    WriteU32(bytes, 0x600 + 0x20, 0x19930520u);
    WriteU32(bytes, 0x600 + 0x24, 0x00402060u);
    WriteU32(bytes, 0x600 + 0x28, 0u);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] SEH catch: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0x600Du);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(0x00402000u) == 1u);          // outer handler: one search call
    assert(rd(0x00402004u) == 0xE06D7363u); // ExceptionCode
    assert(rd(0x00402008u) == 0x19930520u); // ExceptionInformation[0]
    assert(rd(0x00402010u) == 3u);          // NumberParameters
    assert(rd(0x00402054u) == 1u);          // inner handler: one search call
    assert(rd(0x0040200Cu) == 1u);          // inner handler: one unwind call
    assert(rd(0x00402050u) == rd(0x00402048u)); // ... with its own EstablisherFrame
    assert(rd(0x0040201Cu) == 0u);          // the target frame is not unwound
    assert(rd(0x00402014u) == 0x1234u);     // RtlUnwind: EAX = ReturnValue
    assert(rd(0x00402018u) == rd(0x00402040u)); // fs:[0] = TargetFrame after RtlUnwind
    assert(rd(0x00402030u) == 0xFFFFFFFFu); // chain empty again after the catch unlinked it
    std::cout << "[test_x86_hybrid] SEH: RaiseException search pass, RtlUnwind unwind pass, catch continuation OK.\n";
}

/**
 * ExceptionContinueExecution: the handler edits CONTEXT.Edi and returns 0; RaiseException returns
 * to its caller with every register from the CONTEXT (EBX the handler clobbered comes back).
 */
void TestSehContinueExecution() {
    std::vector<uint8_t> code = {
        0x53, 0x57, 0x68, 0x60, 0x10, 0x40, 0x00, 0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00, 0x64, 0x89,
        0x25, 0x00, 0x00, 0x00, 0x00, 0xBB, 0x42, 0x42, 0x00, 0x00, 0x31, 0xFF, 0x6A, 0x00, 0x6A, 0x00,
        0x6A, 0x00, 0x68, 0x78, 0x56, 0x34, 0x12, 0xFF, 0x15, 0x60, 0x30, 0x40, 0x00, 0x8B, 0x04, 0x24,
        0x64, 0xA3, 0x00, 0x00, 0x00, 0x00, 0x83, 0xC4, 0x08, 0x89, 0xF8, 0x81, 0xFB, 0x42, 0x42, 0x00,
        0x00, 0x75, 0x05, 0x05, 0x00, 0x01, 0x00, 0x00, 0x5F, 0x5B, 0xC3, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x8B, 0x44, 0x24, 0x0C, 0xC7, 0x80, 0x9C, 0x00, 0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0xBB, 0xAD,
        0xDE, 0x00, 0x00, 0x31, 0xC0, 0xC3
    };
    auto bytes = BuildImportPe32(code, {"RaiseException"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] SEH continue: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0x177u); // EDI = 0x77 from CONTEXT, EBX = 0x4242 restored
    std::cout << "[test_x86_hybrid] SEH: ExceptionContinueExecution restores CONTEXT OK.\n";
}

/** With no handler in the chain the run ends with an error that names the exception. */
void TestSehUnhandled() {
    const std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x63, 0x73, 0x6D, 0xE0,             // push 0xE06D7363
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [RaiseException]
        0xC3,                                     // ret
    };
    auto bytes = BuildImportPe32(code, {"RaiseException"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    assert(!res.halted_cleanly);
    assert(res.error.find("__macky_seh_unhandled") != std::string::npos);
    std::cout << "[test_x86_hybrid] SEH: unhandled exception ends the run OK.\n";
}

/**
 * Nested C++ exceptions as MSVC's __CxxFrameHandler3 (_UnwindNestedFrames 0xe5c3d8 +
 * _JumpToContinuation 0xe5c3a1) runs them in Sims 2 (MackyGames/macky-core#184):
 * outer -> middle -> inner -> throw E1 -> inner catch(...) { throw; } ->
 * middle catch(E1&) { throw E2; } -> outer catch(E2&).
 * Without an ntdll-style nested-exception sentinel on fs:[0], _UnwindNestedFrames saves
 * fs:[0] == inner_frame before RtlUnwind(inner_frame) and writes inner_frame->Next =
 * inner_frame, causing SehStep to loop infinitely on `throw;`.
 */
void TestSehNestedCxxExceptions() {
    std::vector<uint8_t> code;
    auto va_now = [&]() { return 0x00401000u + static_cast<uint32_t>(code.size()); };
    auto emit = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    auto emit32 = [&](uint32_t v) { PushU32(code, v); };
    auto patch32 = [&](size_t off, uint32_t v) { std::memcpy(code.data() + off, &v, 4); };

    // Reserve slots for forward references (imm32 / rel32).
    const uint32_t outer_fn = va_now();
    emit({0x55, 0x89, 0xE5, 0x56});                         // push ebp; mov ebp, esp; push esi
    emit({0x68}); const size_t p_outer_h = code.size(); emit32(0); // push outer_handler
    emit({0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00});       // push dword ptr fs:[0]
    emit({0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00});       // mov dword ptr fs:[0], esp
    emit({0x89, 0x25}); emit32(0x00402040u);                // mov [0x402040], esp
    emit({0x89, 0x2D}); emit32(0x00402044u);                // mov [0x402044], ebp
    emit({0xE8}); const size_t p_call_mid = code.size(); emit32(0); // call middle_fn
    emit({0xB8}); emit32(0x0000DEADu);                      // mov eax, 0xDEAD (unreachable)
    emit({0x59, 0x59, 0x5E, 0x5D, 0xC3});                   // pop ecx; pop ecx; pop esi; pop ebp; ret

    const uint32_t outer_cont = va_now();
    emit({0x8B, 0x04, 0x24});                               // mov eax, [esp]
    emit({0x64, 0xA3, 0x00, 0x00, 0x00, 0x00});             // mov dword ptr fs:[0], eax
    emit({0x83, 0xC4, 0x08});                               // add esp, 8
    emit({0x64, 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00});       // mov ecx, dword ptr fs:[0]
    emit({0x89, 0x0D}); emit32(0x00402054u);                // mov [0x402054], ecx
    emit({0xB8}); emit32(0x0000600Du);                      // mov eax, 0x600D
    emit({0x5E, 0x5D, 0xC3});                               // pop esi; pop ebp; ret

    const uint32_t middle_fn = va_now();
    patch32(p_call_mid, middle_fn - (0x00401000u + static_cast<uint32_t>(p_call_mid) + 4u));
    emit({0x55, 0x89, 0xE5});                               // push ebp; mov ebp, esp
    emit({0x68}); const size_t p_mid_h = code.size(); emit32(0); // push middle_handler
    emit({0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00});       // push dword ptr fs:[0]
    emit({0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00});       // mov dword ptr fs:[0], esp
    emit({0xE8}); const size_t p_call_in = code.size(); emit32(0); // call inner_fn
    emit({0xB8}); emit32(0x0000DEADu);                      // mov eax, 0xDEAD
    emit({0xC9, 0xC3});                                     // leave; ret

    const uint32_t inner_fn = va_now();
    patch32(p_call_in, inner_fn - (0x00401000u + static_cast<uint32_t>(p_call_in) + 4u));
    emit({0x55, 0x89, 0xE5});                               // push ebp; mov ebp, esp
    emit({0x68}); const size_t p_in_h = code.size(); emit32(0); // push inner_handler
    emit({0x64, 0xFF, 0x35, 0x00, 0x00, 0x00, 0x00});       // push dword ptr fs:[0]
    emit({0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00});       // mov dword ptr fs:[0], esp
    emit({0x68}); emit32(0x00402020u);                      // push E1 params
    emit({0x6A, 0x03, 0x6A, 0x01});                         // push 3; push 1 (NONCONTINUABLE)
    emit({0x68, 0x63, 0x73, 0x6D, 0xE0});                   // push 0xE06D7363
    emit({0xFF, 0x15}); emit32(0x00403060u);                // call [RaiseException]
    emit({0xB8}); emit32(0x0000DEADu);
    emit({0xC9, 0xC3});

    // _UnwindNestedFrames(pFrame, pExcept) mirroring 0xe5c3d8 in Sims2EP9.exe
    const uint32_t unwind_nested = va_now();
    emit({0x55, 0x89, 0xE5, 0x53, 0x56, 0x57});             // push ebp; mov ebp, esp; push ebx; esi; edi
    emit({0x64, 0x8B, 0x35, 0x00, 0x00, 0x00, 0x00});       // mov esi, dword ptr fs:[0]
    emit({0x6A, 0x00, 0xFF, 0x75, 0x0C, 0x6A, 0x00, 0xFF, 0x75, 0x08}); // push 0, pExcept, 0, pFrame
    emit({0xFF, 0x15}); emit32(0x00403064u);                // call [RtlUnwind]
    emit({0x8B, 0x45, 0x0C, 0x83, 0x60, 0x04, 0xFD});       // mov eax, [ebp+12]; and dword ptr [eax+4], -3
    emit({0x64, 0x8B, 0x3D, 0x00, 0x00, 0x00, 0x00});       // mov edi, dword ptr fs:[0]
    emit({0x89, 0x3E});                                     // mov [esi], edi
    emit({0x64, 0x89, 0x35, 0x00, 0x00, 0x00, 0x00});       // mov dword ptr fs:[0], esi
    emit({0x5F, 0x5E, 0x5B, 0x5D, 0xC2, 0x08, 0x00});       // pop edi; esi; ebx; ebp; ret 8

    // outer_handler: catches E2
    const uint32_t outer_handler = va_now();
    patch32(p_outer_h, outer_handler);
    emit({0x55, 0x89, 0xE5, 0x8B, 0x45, 0x08});             // push ebp; mov ebp, esp; mov eax, [ebp+8]
    emit({0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00});       // test dword ptr [eax+4], 6
    emit({0x74, 0x07, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3}); // jz +7; mov eax, 1; pop ebp; ret
    emit({0x8B, 0x48, 0x18, 0x89, 0x0D}); emit32(0x0040201Cu); // mov ecx, [eax+0x18]; mov [0x40201C], ecx
    emit({0xFF, 0x05}); emit32(0x00402050u);                // inc dword ptr [0x402050]
    emit({0x50, 0xFF, 0x75, 0x0C, 0xE8});                   // push eax; push [ebp+12]; call unwind_nested
    emit32(unwind_nested - (va_now() + 4u));
    // _JumpToContinuation(outer_cont, frame) mirroring 0xe5c3a1
    emit({0x64, 0x8B, 0x1D, 0x00, 0x00, 0x00, 0x00});       // mov ebx, dword ptr fs:[0]
    emit({0x8B, 0x03, 0x64, 0xA3, 0x00, 0x00, 0x00, 0x00}); // mov eax, [ebx]; mov fs:[0], eax
    emit({0x8B, 0x25}); emit32(0x00402040u);                // mov esp, [0x402040]
    emit({0x8B, 0x2D}); emit32(0x00402044u);                // mov ebp, [0x402044]
    emit({0xB8}); emit32(outer_cont);                       // mov eax, outer_cont
    emit({0xFF, 0xE0});                                     // jmp eax

    // middle_handler: catches E1 (when not EXCEPTION_NESTED_CALL), then throws E2
    const uint32_t middle_handler = va_now();
    patch32(p_mid_h, middle_handler);
    emit({0x55, 0x89, 0xE5, 0x8B, 0x45, 0x08});
    emit({0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00});       // test flags, 6
    emit({0x74, 0x0D, 0xFF, 0x05}); emit32(0x0040200Cu);    // jz +13; inc [0x40200C] (middle_unwind)
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});
    emit({0xF7, 0x40, 0x04, 0x10, 0x00, 0x00, 0x00});       // test flags, 0x10 (EXCEPTION_NESTED_CALL)
    emit({0x74, 0x0D, 0xFF, 0x05}); emit32(0x00402010u);    // jz +13; inc [0x402010] (middle_nested_seen)
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});
    emit({0x8B, 0x48, 0x18, 0x89, 0x0D}); emit32(0x00402014u); // mov [0x402014], ExceptionInformation[1]
    emit({0xFF, 0x05}); emit32(0x00402018u);                // inc [0x402018] (middle_catch_entered)
    emit({0x50, 0xFF, 0x75, 0x0C, 0xE8});
    emit32(unwind_nested - (va_now() + 4u));
    emit({0x68}); emit32(0x00402030u);                      // push E2 params
    emit({0x6A, 0x03, 0x6A, 0x01, 0x68, 0x63, 0x73, 0x6D, 0xE0});
    emit({0xFF, 0x15}); emit32(0x00403060u);                // call [RaiseException] (throw E2)
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});

    // inner_handler: catches E1 in catch(...), rethrows via `throw;`
    const uint32_t inner_handler = va_now();
    patch32(p_in_h, inner_handler);
    emit({0x55, 0x89, 0xE5, 0x8B, 0x45, 0x08});
    emit({0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00});       // test flags, 6
    emit({0x74, 0x0D, 0xFF, 0x05}); emit32(0x00402000u);    // jz +13; inc [0x402000] (inner_unwind)
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});
    emit({0xF7, 0x40, 0x04, 0x10, 0x00, 0x00, 0x00});       // test flags, 0x10 (EXCEPTION_NESTED_CALL)
    emit({0x74, 0x0D, 0xFF, 0x05}); emit32(0x00402008u);    // jz +13; inc [0x402008] (inner_nested_seen)
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});
    emit({0xFF, 0x05}); emit32(0x00402004u);                // inc [0x402004] (inner_catch_entered)
    emit({0x50, 0xFF, 0x75, 0x0C, 0xE8});
    emit32(unwind_nested - (va_now() + 4u));
    emit({0x68}); emit32(0x00402020u);                      // push E1 params (`throw;`)
    emit({0x6A, 0x03, 0x6A, 0x01, 0x68, 0x63, 0x73, 0x6D, 0xE0});
    emit({0xFF, 0x15}); emit32(0x00403060u);                // call [RaiseException]
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3});

    (void)outer_fn;
    assert(code.size() <= 0x200u);
    auto bytes = BuildImportPe32(code, {"RaiseException", "RtlUnwind"});
    // .data 0x402020: E1 params (obj = 0x402060), 0x402030: E2 params (obj = 0x402070)
    WriteU32(bytes, 0x600 + 0x20, 0x19930520u);
    WriteU32(bytes, 0x600 + 0x24, 0x00402060u);
    WriteU32(bytes, 0x600 + 0x28, 0u);
    WriteU32(bytes, 0x600 + 0x30, 0x19930520u);
    WriteU32(bytes, 0x600 + 0x34, 0x00402070u);
    WriteU32(bytes, 0x600 + 0x38, 0u);

    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] SEH nested: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(res.exit_eax == 0x600Du);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(0x00402004u) == 1u);          // inner catch(...) entered once
    assert(rd(0x00402008u) == 1u);          // inner handler saw EXCEPTION_NESTED_CALL on `throw;`
    assert(rd(0x00402000u) == 1u);          // inner frame unwound once when middle caught E1
    assert(rd(0x00402018u) == 1u);          // middle catch(E1&) entered once (after EXCEPTION_NESTED_CALL cleared)
    assert(rd(0x00402014u) == 0x00402060u); // middle caught E1
    assert(rd(0x00402010u) == 1u);          // middle handler saw EXCEPTION_NESTED_CALL on `throw E2;`
    assert(rd(0x0040200Cu) == 1u);          // middle frame unwound once when outer caught E2
    assert(rd(0x00402050u) == 1u);          // outer catch(E2&) entered once
    assert(rd(0x0040201Cu) == 0x00402070u); // outer caught E2
    assert(rd(0x00402054u) == 0xFFFFFFFFu); // sentinel and all frames unlinked cleanly
    std::cout << "[test_x86_hybrid] SEH: nested C++ exceptions (throw -> rethrow -> throw E2 -> outer catch) OK.\n";
}

/**
 * A cyclic or out-of-order fs:[0] SEH chain must fail cleanly instead of looping infinitely.
 */
void TestSehCycleGuard() {
    // 0x402000: nodeA { Next = 0x402008, Handler = 0x401030 }
    // 0x402008: nodeB { Next = 0x402000, Handler = 0x401030 } -> cycle!
    std::vector<uint8_t> code;
    auto va_now = [&]() { return 0x00401000u + static_cast<uint32_t>(code.size()); };
    auto emit = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    auto emit32 = [&](uint32_t v) { PushU32(code, v); };
    auto patch32 = [&](size_t off, uint32_t v) { std::memcpy(code.data() + off, &v, 4); };

    emit({0xB8}); emit32(0x00402000u);                      // mov eax, nodeA
    emit({0x64, 0xA3, 0x00, 0x00, 0x00, 0x00});             // mov dword ptr fs:[0], eax
    emit({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00});             // push 0, 0, 0
    emit({0x68, 0x63, 0x73, 0x6D, 0xE0});                   // push 0xE06D7363
    emit({0xFF, 0x15}); emit32(0x00403060u);                // call [RaiseException]
    emit({0xC3});

    const uint32_t handler_va = va_now();
    emit({0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3});             // mov eax, 1 (ExceptionContinueSearch); ret
    (void)patch32;

    auto bytes = BuildImportPe32(code, {"RaiseException"});
    WriteU32(bytes, 0x600 + 0x00, 0x00402008u);
    WriteU32(bytes, 0x600 + 0x04, handler_va);
    WriteU32(bytes, 0x600 + 0x08, 0x00402000u);
    WriteU32(bytes, 0x600 + 0x0C, handler_va);

    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    assert(!res.halted_cleanly);
    assert(res.error.find("__macky_seh_unhandled") != std::string::npos);
    assert(res.steps_executed < 50000u); // stopped immediately by cycle guard, not step cap
    std::cout << "[test_x86_hybrid] SEH: cyclic fs:[0] chain stops cleanly OK.\n";
}

/**
 * FindFirstFileA/FindNextFileA, CreateDirectoryA and CopyFileA through the x86 shims on a VFS
 * game root. FindFirstFile: case-insensitive "*.sc4" (._e.sc4, a.SC4, b.sc4; not c.txt, not AppleDouble
 * "._d.sc4"), NTFS name order (N001 before N002 though created after), FILE_ATTRIBUTE_ARCHIVE
 * (0x20) for files and DIRECTORY (0x10) for folders, and failure on a trailing backslash.
 * CreateDirectoryA / CopyFileA were always-TRUE stubs that created and copied nothing: The Sims 2
 * then had no Neighborhoods N001..N003 nor SC4Terrains in Documents.
 */
void TestFindAndCopyFiles() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_find_copy_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "T" / "N002");
    fs::create_directories(root / "T" / "N001");
    fs::create_directories(root / "T" / "Tutorial");
    for (const char* f : {"b.sc4", "a.SC4", "c.txt", "._d.sc4"}) {
        std::ofstream(root / "T" / f, std::ios::binary) << "terrain:" << f;
    }
    std::ofstream(root / "T" / "._d.sc4", std::ios::binary) << std::string("\x00\x05\x16\x07\x00\x02\x00\x00Mac OS X        ", 24);
    std::ofstream(root / "T" / "._e.sc4", std::ios::binary) << "terrain, not AppleDouble"; // the name alone hides nothing
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    std::vector<uint8_t> code = {
        0x68, 0x00, 0x20, 0x40, 0x00, 0x68, 0x00, 0x21, 0x40, 0x00, 0xE8, 0x9D, 0x00, 0x00, 0x00, 0x83,
        0xC4, 0x08, 0x68, 0x40, 0x20, 0x40, 0x00, 0x68, 0x38, 0x21, 0x40, 0x00, 0xE8, 0x8B, 0x00, 0x00,
        0x00, 0x83, 0xC4, 0x08, 0x6A, 0x00, 0x68, 0x10, 0x21, 0x40, 0x00, 0xFF, 0x15, 0x6C, 0x30, 0x40,
        0x00, 0xA3, 0x80, 0x20, 0x40, 0x00, 0x6A, 0x00, 0x68, 0x10, 0x21, 0x40, 0x00, 0xFF, 0x15, 0x6C,
        0x30, 0x40, 0x00, 0xA3, 0x84, 0x20, 0x40, 0x00, 0xFF, 0x15, 0x74, 0x30, 0x40, 0x00, 0xA3, 0x88,
        0x20, 0x40, 0x00, 0x6A, 0x01, 0x68, 0x28, 0x21, 0x40, 0x00, 0x68, 0x18, 0x21, 0x40, 0x00, 0xFF,
        0x15, 0x70, 0x30, 0x40, 0x00, 0xA3, 0x8C, 0x20, 0x40, 0x00, 0x6A, 0x01, 0x68, 0x28, 0x21, 0x40,
        0x00, 0x68, 0x18, 0x21, 0x40, 0x00, 0xFF, 0x15, 0x70, 0x30, 0x40, 0x00, 0xA3, 0x90, 0x20, 0x40,
        0x00, 0xFF, 0x15, 0x74, 0x30, 0x40, 0x00, 0xA3, 0x94, 0x20, 0x40, 0x00, 0x81, 0xEC, 0x40, 0x01,
        0x00, 0x00, 0x54, 0x68, 0x48, 0x21, 0x40, 0x00, 0xFF, 0x15, 0x60, 0x30, 0x40, 0x00, 0xA3, 0x98,
        0x20, 0x40, 0x00, 0x81, 0xC4, 0x40, 0x01, 0x00, 0x00, 0x31, 0xC0, 0xC3, 0x55, 0x89, 0xE5, 0x57,
        0x53, 0x81, 0xEC, 0x40, 0x01, 0x00, 0x00, 0x8B, 0x7D, 0x0C, 0xC7, 0x07, 0x00, 0x00, 0x00, 0x00,
        0x54, 0xFF, 0x75, 0x08, 0xFF, 0x15, 0x60, 0x30, 0x40, 0x00, 0x83, 0xF8, 0xFF, 0x74, 0x2E, 0x89,
        0xC3, 0x8B, 0x0F, 0x83, 0xF9, 0x04, 0x73, 0x10, 0x8D, 0x54, 0xCF, 0x04, 0x8B, 0x04, 0x24, 0x89,
        0x02, 0x8B, 0x44, 0x24, 0x2C, 0x89, 0x42, 0x04, 0xFF, 0x07, 0x54, 0x53, 0xFF, 0x15, 0x64, 0x30,
        0x40, 0x00, 0x85, 0xC0, 0x75, 0xDB, 0x53, 0xFF, 0x15, 0x68, 0x30, 0x40, 0x00, 0x81, 0xC4, 0x40,
        0x01, 0x00, 0x00, 0x5B, 0x5F, 0x5D, 0xC3
    };
    auto bytes = BuildImportPe32(code, {"FindFirstFileA", "FindNextFileA", "FindClose", "CreateDirectoryA",
                                        "CopyFileA", "GetLastError"});
    auto put = [&](uint32_t off, const char* str) { std::memcpy(bytes.data() + 0x600 + off, str, std::strlen(str) + 1); };
    put(0x100, "C:\\T\\*.sc4");
    put(0x110, "C:\\O");
    put(0x118, "C:\\T\\a.SC4");
    put(0x128, "C:\\O\\a.sc4");
    put(0x138, "C:\\T\\N*");
    put(0x148, "C:\\T\\");
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] find/copy: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto name4 = [&](uint32_t va) { char n[5] = {}; assert(exec.ReadGuestBytes(va, n, 4)); return std::string(n); };
    assert(rd(0x00402000u) == 3u);
    assert(rd(0x00402004u) == 0x20u && name4(0x00402008u) == "._e.");
    assert(rd(0x0040200Cu) == 0x20u && name4(0x00402010u) == "a.SC");
    assert(rd(0x00402014u) == 0x20u && name4(0x00402018u) == "b.sc");
    assert(rd(0x00402040u) == 2u);
    assert(rd(0x00402044u) == 0x10u && name4(0x00402048u) == "N001");
    assert(rd(0x0040204Cu) == 0x10u && name4(0x00402050u) == "N002");
    assert(rd(0x00402080u) == 1u);   // CreateDirectoryA("C:\O")
    assert(rd(0x00402084u) == 0u);   // again
    assert(rd(0x00402088u) == 183u); // ERROR_ALREADY_EXISTS
    assert(rd(0x0040208Cu) == 1u);   // CopyFileA(..., bFailIfExists = TRUE)
    assert(rd(0x00402090u) == 0u);   // again
    assert(rd(0x00402094u) == 80u);  // ERROR_FILE_EXISTS
    assert(rd(0x00402098u) == 0xFFFFFFFFu); // FindFirstFileA("C:\T\")
    assert(fs::is_directory(root / "O"));
    std::ifstream copied(root / "O" / "a.sc4", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(copied)), std::istreambuf_iterator<char>());
    assert(text == "terrain:a.SC4");
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] FindFirstFile order/attributes, CreateDirectoryA, CopyFileA OK.\n";
}
/**
 * Save flow of The Sims 2 through the guest imports: CreateFileA(.tmp) -> WriteFile ->
 * SetFilePointer -> SetEndOfFile (shrinks) -> CloseHandle -> MoveFileExA(REPLACE_EXISTING) over
 * the package -> DeleteFileA of a stale .tmp. All of these were always-TRUE stubs:
 * TempDBSegmentPackedFile_*.tmp files piled up in Documents and the package was never replaced.
 */
void TestSaveFileMutations() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_save_mutation_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "S");
    std::ofstream(root / "S" / "N001_Neighborhood.package", std::ios::binary) << "OLD-PACKAGE-CONTENT-LONGER";
    std::ofstream(root / "S" / "stale.tmp", std::ios::binary) << "stale";
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    constexpr uint32_t kHandle = 0x00402000u, kTmp = 0x00402100u, kPkg = 0x00402140u, kPayload = 0x00402180u,
                       kStale = 0x004021C0u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    // CreateFileA(tmp, GENERIC_READ|GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
    push_imm(0); push_imm(0x80); push_imm(2); push_imm(0); push_imm(0); push_imm(0xC0000000u); push_imm(kTmp);
    call_iat(0); store_eax(kHandle);
    // WriteFile(h, payload, 31, &written, NULL)
    push_imm(0); push_imm(kHandle + 8); push_imm(31); push_imm(kPayload); push_mem(kHandle);
    call_iat(1); store_eax(kHandle + 4);
    // SetFilePointer(h, 14, NULL, FILE_BEGIN)
    push_imm(0); push_imm(0); push_imm(14); push_mem(kHandle);
    call_iat(2); store_eax(kHandle + 0x0C);
    push_mem(kHandle); call_iat(3); store_eax(kHandle + 0x10); // SetEndOfFile(h)
    push_mem(kHandle); call_iat(4); store_eax(kHandle + 0x14); // CloseHandle(h)
    // MoveFileExA(tmp, pkg, 0) must fail (target exists), then with MOVEFILE_REPLACE_EXISTING.
    // (BuildImportPe32 has 7 IAT slots: the LastError codes are checked in test_win32_vfs.)
    push_imm(0); push_imm(kPkg); push_imm(kTmp); call_iat(5); store_eax(kHandle + 0x18);
    push_imm(1); push_imm(kPkg); push_imm(kTmp); call_iat(5); store_eax(kHandle + 0x20);
    push_imm(kStale); call_iat(6); store_eax(kHandle + 0x24); // DeleteFileA(stale)
    push_imm(kStale); call_iat(6); store_eax(kHandle + 0x28); // again
    code.insert(code.end(), {0x31, 0xC0, 0xC3}); // xor eax, eax; ret

    auto bytes = BuildImportPe32(code, {"CreateFileA", "WriteFile", "SetFilePointer", "SetEndOfFile", "CloseHandle",
                                        "MoveFileExA", "DeleteFileA"});
    auto put = [&](uint32_t va, const char* str) { std::memcpy(bytes.data() + 0x600 + (va - 0x00402000u), str, std::strlen(str) + 1); };
    put(kTmp, "C:\\S\\TempDBSegmentPackedFile_1.tmp");
    put(kPkg, "C:\\s\\n001_neighborhood.PACKAGE");
    put(kPayload, "HEADER-PAYLOAD-TRAILING-GARBAGE");
    put(kStale, "C:\\S\\STALE.TMP");
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] save mutations: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(kHandle) != 0xFFFFFFFFu);
    assert(rd(kHandle + 0x04) == 1u && rd(kHandle + 0x08) == 31u); // WriteFile
    assert(rd(kHandle + 0x0C) == 14u);                             // SetFilePointer
    assert(rd(kHandle + 0x10) == 1u);                              // SetEndOfFile
    assert(rd(kHandle + 0x14) == 1u);                              // CloseHandle
    assert(rd(kHandle + 0x18) == 0u);                              // MoveFileExA without REPLACE
    assert(rd(kHandle + 0x20) == 1u);                              // MoveFileExA REPLACE_EXISTING
    assert(rd(kHandle + 0x24) == 1u);                              // DeleteFileA
    assert(rd(kHandle + 0x28) == 0u);                              // again: already gone
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);  // set by the last DeleteFileA
    std::ifstream in(root / "S" / "N001_Neighborhood.package", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(text == "HEADER-PAYLOAD");
    assert(!fs::exists(root / "S" / "TempDBSegmentPackedFile_1.tmp"));
    assert(!fs::exists(root / "S" / "stale.tmp"));
    std::size_t entries = 0;
    for (const auto& e : fs::directory_iterator(root / "S")) { (void)e; ++entries; }
    assert(entries == 1);
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] CreateFile/WriteFile/SetEndOfFile/MoveFileExA/DeleteFileA save flow OK.\n";
}

/**
 * ReadFile through the guest import writes straight into guest memory (no bounce buffer), alternates
 * with SetFilePointer, returns 0 bytes at the end, still reports the bytes when the guest buffer is
 * not committed (as before), and honours an OVERLAPPED offset only on a FILE_FLAG_OVERLAPPED handle
 * (on a synchronous one the pointer is ignored; at the end an overlapped read fails with
 * ERROR_HANDLE_EOF and fills InternalHigh).
 */
void TestReadFileDirectAndOverlapped() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_readfile_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "R");
    std::ofstream(root / "R" / "data.bin", std::ios::binary) << "0123456789abcdef";
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    // Everything inside .data's raw bytes (0x402000..0x4021FF).
    constexpr uint32_t kOut = 0x00402000u, kPath = 0x00402040u, kOv = 0x00402060u, kOv2 = 0x00402080u,
                       kBuf = 0x004020C0u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    auto open = [&](uint32_t flags, uint32_t slot) {
        push_imm(0); push_imm(flags); push_imm(3); push_imm(0); push_imm(1); push_imm(0x80000000u); push_imm(kPath);
        call_iat(0); store_eax(slot);
    };
    auto read = [&](uint32_t h_slot, uint32_t dst, uint32_t n, uint32_t n_slot, uint32_t ov, uint32_t ret_slot) {
        push_imm(ov); push_imm(n_slot); push_imm(n); push_imm(dst); push_mem(h_slot);
        call_iat(1); store_eax(ret_slot);
    };
    auto seek = [&](uint32_t h_slot, uint32_t pos) { push_imm(0); push_imm(0); push_imm(pos); push_mem(h_slot); call_iat(2); };
    open(0x80, kOut);              // synchronous handle
    read(kOut, kBuf, 4, kOut + 4, 0, kOut + 8);                // "0123"
    seek(kOut, 10);
    read(kOut, kBuf + 8, 4, kOut + 12, 0, kOut + 16);          // "abcd"
    seek(kOut, 4);
    read(kOut, 0x10, 4, kOut + 20, 0, kOut + 24);              // uncommitted guest range: bytes still reported
    seek(kOut, 16);
    read(kOut, kBuf + 16, 4, kOut + 28, 0, kOut + 32);         // at the end: TRUE, 0 bytes
    seek(kOut, 2);
    read(kOut, kBuf + 24, 3, kOut + 36, kOv, kOut + 40);       // OVERLAPPED ignored: reads "234" at the pointer
    open(0x40000080u, kOut + 44);  // FILE_FLAG_OVERLAPPED | NORMAL
    read(kOut + 44, kBuf + 32, 4, kOut + 48, kOv, kOut + 52);  // Offset 6: "6789"
    read(kOut + 44, kBuf + 40, 4, kOut + 56, kOv2, kOut + 60); // Offset 16: end of file
    code.insert(code.end(), {0x31, 0xC0, 0xC3});

    auto bytes = BuildImportPe32(code, {"CreateFileA", "ReadFile", "SetFilePointer"});
    auto put = [&](uint32_t va, const void* src, size_t n) { std::memcpy(bytes.data() + 0x600 + (va - 0x00402000u), src, n); };
    put(kPath, "C:\\R\\data.bin", 14);
    const uint32_t ov1[5] = {0xFFFFFFFFu, 0xFFFFFFFFu, 6u, 0u, 0u};
    const uint32_t ov2[5] = {0xFFFFFFFFu, 0xFFFFFFFFu, 16u, 0u, 0u};
    put(kOv, ov1, sizeof(ov1));
    put(kOv2, ov2, sizeof(ov2));
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] ReadFile: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto str = [&](uint32_t va, size_t n) { std::string t(n, '\0'); assert(exec.ReadGuestBytes(va, t.data(), n)); return t; };
    assert(rd(kOut + 8) == 1u && rd(kOut + 4) == 4u && str(kBuf, 4) == "0123");
    assert(rd(kOut + 16) == 1u && rd(kOut + 12) == 4u && str(kBuf + 8, 4) == "abcd");
    assert(rd(kOut + 24) == 1u && rd(kOut + 20) == 4u);       // buffer not committed: count still reported
    assert(rd(kOut + 32) == 1u && rd(kOut + 28) == 0u);
    assert(rd(kOut + 40) == 1u && rd(kOut + 36) == 3u && str(kBuf + 24, 3) == "234");
    assert(rd(kOut + 52) == 1u && rd(kOut + 48) == 4u && str(kBuf + 32, 4) == "6789");
    assert(rd(kOv + 4) == 4u && rd(kOv) == 0u);               // InternalHigh = bytes, Internal = success
    assert(rd(kOut + 60) == 0u && rd(kOut + 56) == 0u);      // overlapped at the end: FALSE, 0 bytes
    assert(rd(kOv2 + 4) == 0u && rd(kOv2) == 0xC0000011u);
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] ReadFile direct into guest memory, EOF and OVERLAPPED OK.\n";
}

/**
 * MapViewOfFile gives the file's bytes (the STLport filebuf::underflow of Sims2EP9 maps binary
 * files: 0xe57f50 -> 0xe56d50), keeps working after the file and mapping handles are closed, and a
 * FILE_MAP_WRITE view goes back to the file on FlushViewOfFile / UnmapViewOfFile. A misaligned
 * offset fails with ERROR_MAPPED_ALIGNMENT.
 */
void TestMapViewOfFileContent() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_mapview_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "M");
    std::ofstream(root / "M" / "data.bin", std::ios::binary) << "HELLO-MAPPED-WORLD";
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    constexpr uint32_t kOut = 0x00402000u, kPath = 0x00402100u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    // h = CreateFileA(path, GENERIC_READ|GENERIC_WRITE, 0, NULL, OPEN_EXISTING, NORMAL, NULL)
    push_imm(0); push_imm(0x80); push_imm(3); push_imm(0); push_imm(0); push_imm(0xC0000000u); push_imm(kPath);
    call_iat(0); store_eax(kOut);
    // m = CreateFileMappingA(h, NULL, PAGE_READWRITE, 0, 0, NULL)
    push_imm(0); push_imm(0); push_imm(0); push_imm(4); push_imm(0); push_mem(kOut);
    call_iat(1); store_eax(kOut + 4);
    push_mem(kOut); call_iat(4); // CloseHandle(h): the mapping outlives the file handle
    // v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0)
    push_imm(0); push_imm(0); push_imm(0); push_imm(2); push_mem(kOut + 4);
    call_iat(2); store_eax(kOut + 8);
    // v[1] = 'Z' (the view is guest memory the program writes through)
    PushU8(code, 0xA1); PushU32(code, kOut + 8);       // mov eax, [v]
    code.insert(code.end(), {0xC6, 0x40, 0x01, 0x5A}); // mov byte [eax+1], 'Z'
    // MapViewOfFile(m, FILE_MAP_READ, 0, 0x1000, 0): offset not a multiple of 64 KB
    push_imm(0); push_imm(0x1000); push_imm(0); push_imm(4); push_mem(kOut + 4);
    call_iat(2); store_eax(kOut + 12);
    call_iat(6); store_eax(kOut + 24); // GetLastError() right after the failed map
    // FlushViewOfFile(v, 0); UnmapViewOfFile(v); CloseHandle(m)
    push_imm(0); push_mem(kOut + 8); call_iat(5); store_eax(kOut + 16);
    push_mem(kOut + 8); call_iat(3); store_eax(kOut + 20);
    push_mem(kOut + 4); call_iat(4);
    code.insert(code.end(), {0x31, 0xC0, 0xC3}); // xor eax, eax; ret

    auto bytes = BuildImportPe32(code, {"CreateFileA", "CreateFileMappingA", "MapViewOfFile", "UnmapViewOfFile",
                                        "CloseHandle", "FlushViewOfFile", "GetLastError"});
    const char* guest_path = "C:\\M\\DATA.BIN";
    std::memcpy(bytes.data() + 0x600 + (kPath - 0x00402000u), guest_path, std::strlen(guest_path) + 1);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    // Map the window while the guest runs: read the view's content from a hook-free snapshot taken
    // after the first MapViewOfFile by stopping nowhere; instead check content via a second pass below.
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] mapview: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(kOut + 4) != 0u);                        // mapping created
    const uint32_t view = rd(kOut + 8);
    assert(view != 0u && (view & 0xFFFFu) == 0u);      // 64 KB aligned
    assert(rd(kOut + 12) == 0u);                       // misaligned offset refused
    assert(rd(kOut + 16) == 1u && rd(kOut + 20) == 1u);
    assert(rd(kOut + 24) == 1132u);                    // ERROR_MAPPED_ALIGNMENT
    std::ifstream in(root / "M" / "data.bin", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(text == "HZLLO-MAPPED-WORLD");              // the write view reached the file: size untouched
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] MapViewOfFile: file contents, write-back on Flush/Unmap, alignment error OK.\n";
}

/**
 * The view really holds the file's bytes: map a read-only view and copy the first 8 bytes of it
 * into .data from the guest, so the test reads them back (the MapViewOfFile of STLport's filebuf).
 */
void TestMapViewOfFileReadsBytes() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_mapread_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "M");
    std::string big(0x12345, 'x');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>('a' + (i * 31) % 26);
    std::ofstream(root / "M" / "big.bin", std::ios::binary) << big;
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    constexpr uint32_t kOut = 0x00402000u, kPath = 0x00402100u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    push_imm(0); push_imm(0x80); push_imm(3); push_imm(0); push_imm(0); push_imm(0x80000000u); push_imm(kPath);
    call_iat(0); store_eax(kOut);
    push_imm(0); push_imm(0); push_imm(0); push_imm(2); push_imm(0); push_mem(kOut); // PAGE_READONLY
    call_iat(1); store_eax(kOut + 4);
    // View 1: whole file. View 2: 0x1000 bytes at offset 0x10000.
    push_imm(0); push_imm(0); push_imm(0); push_imm(4); push_mem(kOut + 4);
    call_iat(2); store_eax(kOut + 8);
    push_imm(0x1000); push_imm(0x10000); push_imm(0); push_imm(4); push_mem(kOut + 4);
    call_iat(2); store_eax(kOut + 12);
    // FILE_MAP_WRITE on a PAGE_READONLY mapping: denied.
    push_imm(0); push_imm(0); push_imm(0); push_imm(2); push_mem(kOut + 4);
    call_iat(2); store_eax(kOut + 16);
    code.insert(code.end(), {0x31, 0xC0, 0xC3});

    auto bytes = BuildImportPe32(code, {"CreateFileA", "CreateFileMappingA", "MapViewOfFile"});
    const char* guest_path = "C:\\M\\BIG.BIN";
    std::memcpy(bytes.data() + 0x600 + (kPath - 0x00402000u), guest_path, std::strlen(guest_path) + 1);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    const uint32_t v1 = rd(kOut + 8), v2 = rd(kOut + 12);
    assert(v1 != 0u && v2 != 0u && v1 != v2);
    assert(rd(kOut + 16) == 0u && macky::GetLastError() == 5u); // ERROR_ACCESS_DENIED
    std::string got(big.size(), '\0');
    assert(exec.ReadGuestBytes(v1, got.data(), got.size()));
    assert(got == big);                                          // contents, not zeros
    std::string got2(0x1000, '\0');
    assert(exec.ReadGuestBytes(v2, got2.data(), got2.size()));
    assert(got2 == big.substr(0x10000, 0x1000));                 // offset honoured
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] MapViewOfFile: whole-file view, offset view, read-only write denied OK.\n";
}

/**
 * GetVolumeInformationA/W fill their outputs (the game compares the file system with "NTFS"),
 * tolerate NULL pointers and fail on a too-small buffer; GetCursorPos / ClientToScreen /
 * ScreenToClient follow the real window origin (window at 5,5) and the host's last mouse position.
 */
void TestVolumeInformationAndCursorCoordinates() {
    constexpr uint32_t kOut = 0x00402000u;      // 0x00 hwnd, 0x10 pt, 0x18 pt2, 0x20 pt3, 0x40.. return values
    constexpr uint32_t kSerial = 0x00402080u, kMaxc = 0x00402084u, kFlags = 0x00402088u;
    constexpr uint32_t kVol = 0x00402100u, kFs = 0x00402140u, kFsW = 0x00402160u, kRoot = 0x004021C0u, kCls = 0x004021E0u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    // hwnd = CreateWindowExA(0, "T", 0, WS_VISIBLE, 5, 5, 800, 600, 0, 0, 0, 0)
    push_imm(0); push_imm(0); push_imm(0); push_imm(0); push_imm(600); push_imm(800); push_imm(5); push_imm(5);
    push_imm(0x10000000u); push_imm(0); push_imm(kCls); push_imm(0);
    call_iat(0); store_eax(kOut);
    push_imm(kOut + 0x10); call_iat(1); store_eax(kOut + 0x40);                       // GetCursorPos
    push_imm(kOut + 0x18); push_mem(kOut); call_iat(2); store_eax(kOut + 0x44);       // ScreenToClient
    push_imm(kOut + 0x20); push_mem(kOut); call_iat(3); store_eax(kOut + 0x48);       // ClientToScreen
    // GetVolumeInformationA(root, vol, 64, &serial, &maxc, &flags, fs, 32)
    push_imm(32); push_imm(kFs); push_imm(kFlags); push_imm(kMaxc); push_imm(kSerial); push_imm(64); push_imm(kVol); push_imm(kRoot);
    call_iat(4); store_eax(kOut + 0x4C);
    // GetVolumeInformationW(NULL, NULL, 0, NULL, NULL, NULL, fsW, 16)
    push_imm(16); push_imm(kFsW); push_imm(0); push_imm(0); push_imm(0); push_imm(0); push_imm(0); push_imm(0);
    call_iat(5); store_eax(kOut + 0x50);
    // GetVolumeInformationA with a 2-byte file-system buffer: fails
    push_imm(2); push_imm(kFs + 0x10); push_imm(0); push_imm(0); push_imm(0); push_imm(0); push_imm(0); push_imm(kRoot);
    call_iat(4); store_eax(kOut + 0x54);
    code.insert(code.end(), {0x31, 0xC0, 0xC3});

    auto bytes = BuildImportPe32(code, {"CreateWindowExA", "GetCursorPos", "ScreenToClient", "ClientToScreen",
                                        "GetVolumeInformationA", "GetVolumeInformationW"});
    auto put32 = [&](uint32_t va, uint32_t v) { WriteU32(bytes, 0x600 + (va - 0x00402000u), v); };
    put32(kOut + 0x18, 105u); put32(kOut + 0x1C, 55u);   // screen -> client: (100, 50)
    put32(kOut + 0x20, 10u);  put32(kOut + 0x24, 20u);   // client -> screen: (15, 25)
    std::memcpy(bytes.data() + 0x600 + (kRoot - 0x00402000u), "C:\\", 4);
    bytes[0x600 + (kCls - 0x00402000u)] = 'T';
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.PostHostWindowEvent(0x0200u, 0u, (200u << 16) | 300u); // WM_MOUSEMOVE at client (300, 200)
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] volume/cursor: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(kOut + 0x40) == 1u && rd(kOut + 0x10) == 305u && rd(kOut + 0x14) == 205u); // client + window origin
    assert(rd(kOut + 0x44) == 1u && rd(kOut + 0x18) == 100u && rd(kOut + 0x1C) == 50u);
    assert(rd(kOut + 0x48) == 1u && rd(kOut + 0x20) == 15u && rd(kOut + 0x24) == 25u);
    assert(rd(kOut + 0x4C) == 1u);
    assert(exec.ReadGuestCString(kFs) == "NTFS");
    assert(exec.ReadGuestCString(kVol) == "The Sims 2");
    assert(rd(kMaxc) == 255u && rd(kSerial) != 0u && (rd(kFlags) & 0x6u) == 0x6u);
    assert(rd(kOut + 0x50) == 1u);
    uint16_t w[5]{};
    assert(exec.ReadGuestBytes(kFsW, w, sizeof(w)));
    assert(w[0] == 'N' && w[1] == 'T' && w[2] == 'F' && w[3] == 'S' && w[4] == 0);
    assert(rd(kOut + 0x54) == 0u && macky::GetLastError() == 24u); // ERROR_BAD_LENGTH
    std::cout << "[test_x86_hybrid] GetVolumeInformation (NTFS, NULL-safe, BAD_LENGTH) and cursor/screen coordinates OK.\n";
}

/**
 * RunFromEntry(0) has no step budget: a loop longer than the default budget (1,000,000) still
 * ends on its own RET. A non-zero budget stays exact.
 */
void TestUnlimitedSteps() {
    const std::vector<uint8_t> code = {
        0xB9, 0x40, 0x42, 0x0F, 0x00, // mov ecx, 1000000
        0x49,                         // dec ecx
        0x75, 0xFD,                   // jnz -3
        0xB8, 0x0D, 0xF0, 0xAD, 0x0B, // mov eax, 0x0BADF00D
        0xC3,                         // ret
    };
    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    {
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        auto res = exec.RunFromEntry(0);
        if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] unlimited: " << res.error << "\n";
        assert(res.halted_cleanly);
        assert(res.exit_eax == 0x0BADF00Du);
        assert(res.steps_executed > 2000000u);
    }
    {
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        auto res = exec.RunFromEntry(1000);
        assert(!res.halted_cleanly);
        assert(res.error.find("Exceeded max hybrid execution steps") != std::string::npos);
    }
    std::cout << "[test_x86_hybrid] RunFromEntry(0) unlimited, explicit budget enforced.\n";
}

/**
 * VirtualAlloc(NULL) gets the whole free main window, as the 2 GB Windows user space does, and
 * MEM_RELEASE gives ranges back. Sims2EP9 reserves 16 MB GZ arenas until ~900 MB; with
 * LoadPe(0x70000000) the bump heap alone (upper half, ~894 MB) returned NULL and the caller at
 * 0x1ed3b8d passed it on to 0x41891a, which wrote to NULL+0xC (EIP 0x418929).
 * 80 x 16 MB MEM_RESERVE (1.25 GB) must all succeed; then 10 x 256 MB commit/use/release cycles
 * (2.5 GB in total) must reuse the same range and read zero each time.
 */
void TestVirtualAllocWholeWindowAndRelease() {
    constexpr uint32_t kData = 0x00402000u, kIatAlloc = 0x00403060u, kIatFree = 0x00403064u;
    std::vector<uint8_t> code;
    auto u32 = [&](uint32_t v) { PushU32(code, v); };
    auto bytes = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    bytes({0xBF}); u32(80);                                       // mov edi, 80
    const size_t loop1 = code.size();
    bytes({0x6A, 0x04, 0x68}); u32(0x2000u);                      // push PAGE_READWRITE; push MEM_RESERVE
    bytes({0x68}); u32(0x01000000u);                              // push 16 MB
    bytes({0x6A, 0x00, 0xFF, 0x15}); u32(kIatAlloc);              // push NULL; call [VirtualAlloc]
    bytes({0x85, 0xC0, 0x74, 0x06});                              // test eax, eax; jz +6
    bytes({0xFF, 0x05}); u32(kData);                              // inc dword [kData]
    bytes({0x4F, 0x75});                                          // dec edi; jnz loop1
    PushU8(code, static_cast<uint8_t>(loop1 - (code.size() + 1)));
    bytes({0xBB}); u32(10);                                       // mov ebx, 10
    const size_t loop2 = code.size();
    bytes({0x6A, 0x04, 0x68}); u32(0x3000u);                      // push PAGE_READWRITE; push MEM_COMMIT|MEM_RESERVE
    bytes({0x68}); u32(0x10000000u);                              // push 256 MB
    bytes({0x6A, 0x00, 0xFF, 0x15}); u32(kIatAlloc);              // push NULL; call [VirtualAlloc]
    bytes({0x89, 0xC6, 0x8B, 0x06});                              // mov esi, eax; mov eax, [esi]
    bytes({0x09, 0x05}); u32(kData + 4u);                         // or [kData+4], eax (stale bytes)
    bytes({0xC7, 0x06}); u32(0x5A5A5A5Au);                        // mov dword [esi], 0x5A5A5A5A
    bytes({0x89, 0x34, 0x9D}); u32(kData + 0x20u);                // mov [ebx*4 + kData+0x20], esi
    bytes({0x68}); u32(0x8000u);                                  // push MEM_RELEASE
    bytes({0x6A, 0x00, 0x56, 0xFF, 0x15}); u32(kIatFree);         // push 0; push esi; call [VirtualFree]
    bytes({0x4B, 0x75});                                          // dec ebx; jnz loop2
    PushU8(code, static_cast<uint8_t>(loop2 - (code.size() + 1)));
    bytes({0x31, 0xC0, 0xC3});                                    // xor eax, eax; ret

    auto pe_bytes = BuildImportPe32(code, {"VirtualAlloc", "VirtualFree"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe, 0x70000000u)); // TheSims2.app's window
    auto res = exec.RunFromEntry(100000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] valloc: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    assert(rd(kData) == 80u);       // every 16 MB reservation succeeded
    assert(rd(kData + 4u) == 0u);   // reused range reads zero after MEM_RELEASE
    const uint32_t first = rd(kData + 0x20u + 4u * 10u);
    assert(first != 0u && (first & 0xFFFFu) == 0u);
    for (uint32_t i = 1; i <= 10; ++i) assert(rd(kData + 0x20u + 4u * i) == first); // same range each cycle
    std::cout << "[test_x86_hybrid] VirtualAlloc(NULL): whole window (80 x 16 MB) + MEM_RELEASE reuse, zeroed OK.\n";
}

/**
 * VirtualAlloc address space does not leak and reaches past 2 GB when Large Address Aware.
 * Sims2EP9's general allocator (VirtualAlloc call at 0x1ec2dfb) reserves 16 MB segments, commits
 * them 4 MB at a time inside the reservation (0x1ec2e5b, 0x1ed3a1d), decommits 2 MB spans
 * (0x1ec7ad9) and releases by base. TheSims2.app ran out at 83 such segments (1.3 GB, all
 * committed) + 363 MB of HeapAlloc blocks: real demand, not a leak, so the guest gets the rest of
 * the 2 GB user space (low arena) and, LAA only, 1.25 GB above 0x81000000.
 *  1. 200 x (MEM_RESERVE 16 MB -> MEM_COMMIT 4 MB inside -> MEM_DECOMMIT -> MEM_RELEASE)
 *     = 3.2 GB: same base every cycle, recommitted pages read zero, and afterwards exactly as
 *     many 16 MB reservations fit as in a fresh executor (zero leak).
 *  2. LAA: more than 2 GB reserved and written at once, no block on PEB.ProcessHeap/HMODULEs/
 *     trampolines/TEB (0x7D000000..0x81000000) nor at/above 0xD0000000 (return sentinels),
 *     and a released upper block is PROT_NONE, unmapped for the interpreter, and zero when reused.
 */
namespace valloc_test {
constexpr uint32_t kIatAlloc = 0x00403060u, kIatFree = 0x00403064u;
constexpr uint32_t kCount = 0x00402000u, kFirst = 0x00402004u, kMismatch = 0x00402008u, kCommits = 0x0040200Cu,
                   kStale = 0x00402010u, kCycles = 0x00402014u, kLast = 0x00402018u, kAgain = 0x0040201Cu,
                   kAgainVal = 0x00402020u, kLastIdx = 0x00402024u, kTable = 0x00402400u; // 256 slots, still inside the main window
constexpr uint32_t k16M = 0x01000000u, k4M = 0x00400000u;

struct Asm {
    std::vector<uint8_t> c;
    void b(std::initializer_list<uint8_t> v) { c.insert(c.end(), v); }
    void d(uint32_t v) { PushU32(c, v); }
    void call_alloc(uint32_t type, uint32_t size) { b({0x6A, 0x04, 0x68}); d(type); b({0x68}); d(size); b({0x6A, 0x00, 0xFF, 0x15}); d(kIatAlloc); }
    size_t jcc32(uint8_t op) { b({0x0F, op}); d(0); return c.size(); } // returns the end of the rel32
    void patch_to_here(size_t end) { const uint32_t rel = static_cast<uint32_t>(c.size() - end); std::memcpy(&c[end - 4], &rel, 4); }
    void jcc32_back(uint8_t op, size_t target) { b({0x0F, op}); d(static_cast<uint32_t>(static_cast<int32_t>(target) - static_cast<int32_t>(c.size() + 4))); }
};

void EmitCycles(Asm& a, uint32_t cycles) {
    a.b({0xBF}); a.d(cycles);                              // mov edi, cycles
    const size_t loop = a.c.size();
    a.call_alloc(0x2000u, k16M);                           // VirtualAlloc(NULL, 16 MB, MEM_RESERVE)
    a.b({0x89, 0xC6, 0x85, 0xC0});                         // mov esi, eax; test eax, eax
    const size_t to_done = a.jcc32(0x84);                  // jz done
    a.b({0x83, 0x3D}); a.d(kFirst); a.b({0x00, 0x75, 0x05}); // cmp dword [kFirst], 0; jnz +5
    a.b({0xA3}); a.d(kFirst);                              // mov [kFirst], eax
    a.b({0x3B, 0x05}); a.d(kFirst); a.b({0x74, 0x06});     // cmp eax, [kFirst]; jz +6
    a.b({0xFF, 0x05}); a.d(kMismatch);                     // inc dword [kMismatch]
    a.b({0x6A, 0x04, 0x68}); a.d(0x1000u); a.b({0x68}); a.d(k4M); // MEM_COMMIT, 4 MB
    a.b({0x8D, 0x86}); a.d(k4M); a.b({0x50, 0xFF, 0x15}); a.d(kIatAlloc); // push esi + 4 MB; call [VirtualAlloc]
    a.b({0x85, 0xC0, 0x74, 0x06, 0xFF, 0x05}); a.d(kCommits); // test eax, eax; jz +6; inc dword [kCommits]
    a.b({0x8B, 0x8E}); a.d(k4M);                           // mov ecx, [esi + 4 MB]
    a.b({0x0B, 0x8E}); a.d(2 * k4M - 4u);                  // or ecx, [esi + 8 MB - 4]
    a.b({0x09, 0x0D}); a.d(kStale);                        // or [kStale], ecx
    a.b({0xC7, 0x86}); a.d(k4M); a.d(0x5A5A5A5Au);         // dirty both ends of the commit
    a.b({0xC7, 0x86}); a.d(2 * k4M - 4u); a.d(0x5A5A5A5Au);
    a.b({0x68}); a.d(0x4000u); a.b({0x68}); a.d(k4M);      // MEM_DECOMMIT, 4 MB
    a.b({0x8D, 0x86}); a.d(k4M); a.b({0x50, 0xFF, 0x15}); a.d(kIatFree); // push esi + 4 MB; call [VirtualFree]
    a.b({0x68}); a.d(0x8000u); a.b({0x6A, 0x00, 0x56, 0xFF, 0x15}); a.d(kIatFree); // VirtualFree(esi, 0, MEM_RELEASE)
    a.b({0xFF, 0x05}); a.d(kCycles);                       // inc dword [kCycles]
    a.b({0x4F}); a.jcc32_back(0x85, loop);                 // dec edi; jnz loop
    a.patch_to_here(to_done);
}

// Reserves + commits 16 MB blocks until VirtualAlloc fails (at most 256): table[i] = base,
// [base] = 0xA5A5A5A5, last dword = i. Then releases the last block at or above release_from
// (kLast, kLastIdx), reserves 16 MB again into kAgain (its first dword into kAgainVal) and
// releases that too.
void EmitFill(Asm& a, uint32_t release_from) {
    a.b({0x31, 0xDB});                                     // xor ebx, ebx
    const size_t loop = a.c.size();
    a.call_alloc(0x3000u, k16M);
    a.b({0x85, 0xC0});
    const size_t to_done = a.jcc32(0x84);                  // jz done
    a.b({0xC7, 0x00}); a.d(0xA5A5A5A5u);                   // mov dword [eax], 0xA5A5A5A5
    a.b({0x89, 0x98}); a.d(k16M - 4u);                     // mov [eax + 16 MB - 4], ebx
    a.b({0x89, 0x04, 0x9D}); a.d(kTable);                  // mov [ebx*4 + kTable], eax
    a.b({0x43, 0x81, 0xFB}); a.d(256u);                    // inc ebx; cmp ebx, 256
    a.jcc32_back(0x82, loop);                              // jb loop
    a.patch_to_here(to_done);
    a.b({0x89, 0x1D}); a.d(kCount);                        // mov [kCount], ebx
    a.b({0x89, 0xD9});                                     // mov ecx, ebx
    const size_t scan = a.c.size();                        // last block at or above `release_from`
    a.b({0x49, 0x8B, 0x04, 0x8D}); a.d(kTable);            // dec ecx; mov eax, [ecx*4 + kTable]
    a.b({0x3D}); a.d(release_from);                        // cmp eax, release_from
    a.jcc32_back(0x82, scan);                              // jb scan
    a.b({0x89, 0x0D}); a.d(kLastIdx);                      // mov [kLastIdx], ecx
    a.b({0xA3}); a.d(kLast);                               // mov [kLast], eax
    a.b({0x68}); a.d(0x8000u); a.b({0x6A, 0x00, 0x50, 0xFF, 0x15}); a.d(kIatFree); // VirtualFree(eax, 0, MEM_RELEASE)
    a.call_alloc(0x2000u, k16M);
    a.b({0xA3}); a.d(kAgain);                              // mov [kAgain], eax
    a.b({0x8B, 0x08, 0x89, 0x0D}); a.d(kAgainVal);         // mov ecx, [eax]; mov [kAgainVal], ecx
    a.b({0x68}); a.d(0x8000u); a.b({0x6A, 0x00, 0x50, 0xFF, 0x15}); a.d(kIatFree); // VirtualFree(eax, 0, MEM_RELEASE)
}

struct Run {
    std::unique_ptr<macky::X86HybridExecutor> exec;
    uint32_t rd(uint32_t va) const { uint32_t v = 0; assert(exec->ReadGuestU32(va, v)); return v; }
};

Run RunProgram(uint32_t cycles, bool laa) {
    Asm a;
    if (cycles) EmitCycles(a, cycles);
    EmitFill(a, laa ? 0x81000000u : 0u);
    a.b({0x31, 0xC0, 0xC3});                               // xor eax, eax; ret
    static std::vector<std::unique_ptr<macky::PeImage>> images; // the executor keeps a pointer to its PE
    images.push_back(std::make_unique<macky::PeImage>());
    assert(images.back()->LoadFromBytes(BuildImportPe32(a.c, {"VirtualAlloc", "VirtualFree"})));
    Run r{std::make_unique<macky::X86HybridExecutor>()};
    r.exec->SetLargeAddressAware(laa);
    assert(r.exec->LoadPe(*images.back(), 0x70000000u)); // TheSims2.app's window
    assert(r.exec->LargeAddressAware() == laa);
    auto res = r.exec->RunFromEntry(2000000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] valloc arenas: " << res.error << "\n";
    assert(res.halted_cleanly);
    return r;
}
} // namespace valloc_test

void TestVirtualAllocNoLeakAndLargeAddressAware() {
    using namespace valloc_test;
    const Run fresh = RunProgram(0, false);
    const uint32_t fresh_count = fresh.rd(kCount);

    const Run cyc = RunProgram(200, false);
    assert(cyc.rd(kCycles) == 200u && cyc.rd(kCommits) == 200u);
    assert(cyc.rd(kMismatch) == 0u); // the same 16 MB comes back every cycle
    assert(cyc.rd(kStale) == 0u);    // decommitted + released pages read zero when committed again
    assert(cyc.rd(kCount) == fresh_count); // 3.2 GB of cycles leaked nothing

    // Without LAA: the whole 2 GB user space up to the arena end, never above it.
    assert(static_cast<uint64_t>(fresh_count) * k16M > 0x70000000ull); // more than the old 1.75 GB window
    for (uint32_t i = 0; i < fresh_count; ++i) assert(fresh.rd(kTable + 4u * i) + k16M <= macky::X86HybridExecutor::kLowArenaEnd);

    const Run laa = RunProgram(0, true);
    const uint32_t n = laa.rd(kCount);
    assert(n < 256u && static_cast<uint64_t>(n) * k16M > 0x80000000ull); // > 2 GB at once
    std::vector<uint32_t> bases;
    uint32_t upper = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t base = laa.rd(kTable + 4u * i);
        const uint64_t end = static_cast<uint64_t>(base) + k16M;
        assert(base != 0u && (base & 0xFFFFu) == 0u);
        assert(end <= 0x7D000000u || base >= 0x81000000u); // PEB.ProcessHeap, HMODULEs, trampolines, TEB
        assert(end <= 0xD0000000u);                        // return sentinels 0xDEAD0000 / 0xDEAE0000+
        if (base >= 0x81000000u) ++upper;
        if (i != laa.rd(kLastIdx)) { // still mapped: written by the guest, read back by the host
            assert(laa.rd(base) == 0xA5A5A5A5u && laa.rd(base + k16M - 4u) == i);
            assert(laa.exec->TranslateGuestPtr(base + k16M - 4u, 4) != nullptr);
        }
        bases.push_back(base);
    }
    std::sort(bases.begin(), bases.end());
    for (size_t i = 1; i < bases.size(); ++i) assert(static_cast<uint64_t>(bases[i - 1]) + k16M <= bases[i]); // no overlap
    assert(upper > 0u);
    // IsGuestRangeMapped remembers the last live reservation it hit: a warm hit answers the same as the map
    // walk, and an access that leaves an arena region (no neighbour; the main window below 0x70000000 is always mapped) is still refused (the cache is exact, not a page check).
    {
        const uint32_t skip = laa.rd(kTable + 4u * laa.rd(kLastIdx)); // released at the end of the run
        for (size_t i = 0; i < bases.size(); ++i) {
            if (bases[i] == skip) continue;
            for (int rep = 0; rep < 3; ++rep) assert(laa.exec->IsGuestRangeMapped(bases[i], 4) && laa.exec->IsGuestRangeMapped(bases[i] + k16M - 4u, 4));
            const bool gap = i + 1 == bases.size() || static_cast<uint64_t>(bases[i]) + k16M < bases[i + 1];
            if (gap && bases[i] >= 0x70000000u) assert(!laa.exec->IsGuestRangeMapped(bases[i] + k16M - 2u, 4));
        }
    }
    const uint32_t last = laa.rd(kLast);
    const uint32_t last_idx = laa.rd(kLastIdx);
    assert(last >= 0x81000000u && last_idx < n && last == laa.rd(kTable + 4u * last_idx));
    // Arenas before the bump heap (0x38000000..0x6FE00000), which HeapAlloc needs for itself.
    for (uint32_t i = 0; i < last_idx; ++i) { const uint32_t b = laa.rd(kTable + 4u * i); assert(b < 0x38000000u || b >= 0x70000000u); }
    assert(laa.rd(kAgain) == last);     // the released range is handed out again
    assert(laa.rd(kAgainVal) == 0u);    // and reads zero
    assert(!laa.exec->IsGuestRangeMapped(last, 4)); // released twice: unmapped (PROT_NONE) for interpreter and lifted code
    std::cout << "[test_x86_hybrid] VirtualAlloc: 200 x reserve/commit/decommit/release 16 MB, zero leak (" << fresh_count
              << " x 16 MB); LAA " << n << " x 16 MB (" << upper << " above 0x81000000) OK.\n";
}

/**
 * EA's re-release of The Sims 2 is based at 0xA0000000. Its memory still has to come from the first
 * 2 GB, as on Windows: D3DX9 keeps handles as negated pointers, so a heap above 0x80000000 turns a
 * handle into a "string" at a random address (SIGBUS when choosing a neighborhood).
 */
void TestHighImageAllocatesLow() {
    const std::vector<uint8_t> code = {
        0x6A, 0x40, 0x6A, 0x00, 0x68, 0x00, 0x00, 0x00, 0x7D, // push 64; push 0; push ProcessHeap
        0xFF, 0x15, 0x60, 0x30, 0x00, 0xA0,                   // call [HeapAlloc]
        0xA3, 0x00, 0x20, 0x00, 0xA0,                         // mov [0xA0002000], eax
        0xC7, 0x00, 0x78, 0x56, 0x34, 0x12,                   // mov dword [eax], 0x12345678
        0x6A, 0x04, 0x68, 0x00, 0x30, 0x00, 0x00,             // PAGE_READWRITE; MEM_COMMIT | MEM_RESERVE
        0x68, 0x00, 0x00, 0x00, 0x01, 0x6A, 0x00,             // 16 MB; NULL
        0xFF, 0x15, 0x64, 0x30, 0x00, 0xA0,                   // call [VirtualAlloc]
        0xA3, 0x04, 0x20, 0x00, 0xA0,                         // mov [0xA0002004], eax
        0xC7, 0x00, 0x21, 0x43, 0x65, 0x87,                   // mov dword [eax], 0x87654321
        0x89, 0x25, 0x08, 0x20, 0x00, 0xA0,                   // mov [0xA0002008], esp
        0x31, 0xC0, 0xC3,                                     // xor eax, eax; ret
    };
    for (const bool laa : {false, true}) {
        auto bytes = BuildImportPe32(code, {"HeapAlloc", "VirtualAlloc"});
        WriteU32(bytes, 0x98 + 28, 0xA0000000u);
        macky::PeImage pe;
        assert(pe.LoadFromBytes(bytes));
        macky::X86HybridExecutor exec;
        exec.SetLargeAddressAware(laa);
        assert(exec.LoadPe(pe, 0x70000000u));
        const auto res = exec.RunFromEntry(100000);
        if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] high image: " << res.error << "\n";
        assert(res.halted_cleanly);
        uint32_t heap = 0, block = 0, esp = 0, v = 0;
        assert(exec.ReadGuestU32(0xA0002000u, heap) && exec.ReadGuestU32(0xA0002004u, block) && exec.ReadGuestU32(0xA0002008u, esp));
        assert(heap >= 0x10000u && heap < 0x7D000000u && exec.ReadGuestU32(heap, v) && v == 0x12345678u);
        assert(block >= 0x10000u && block < 0x7D000000u && exec.ReadGuestU32(block, v) && v == 0x87654321u);
        assert(esp > 0xA0004000u && exec.IsGuestRangeMapped(esp, 4)); // the main stack stays next to the image
        // The usual home of a DLL stays free; the heap has the room a low image gives it.
        for (const uint32_t home : {0x10000000u, 0x38000000u, 0x3B400000u}) assert(!exec.IsGuestRangeMapped(home, 4));
        uint32_t big = 0;
        for (uint32_t i = 0; i < 50; ++i) { big = exec.HeapAllocBlock(0x01000000u, false); assert(big && big < 0x7D000000u); }
        assert(!exec.IsGuestRangeMapped(0x80000000u, 4) && !exec.IsGuestRangeMapped(0xB0000000u, 4));
    }
    std::cout << "[test_x86_hybrid] Image at 0xA0000000: heap and VirtualAlloc below 2 GB OK.\n";
}

namespace {
void Put16(std::vector<uint8_t>& v, uint32_t x) { v.push_back(x & 0xFF); v.push_back((x >> 8) & 0xFF); }
void Put32(std::vector<uint8_t>& v, uint32_t x) { Put16(v, x & 0xFFFF); Put16(v, x >> 16); }
void PutTag(std::vector<uint8_t>& v, const char* t) { v.insert(v.end(), t, t + 4); }

// A 2x2 32-bit .cur whose pixels are all `rgb` (alpha 0xFF), hotspot (hx, hy).
std::vector<uint8_t> MakeCur2x2(uint32_t rgb, uint32_t hx, uint32_t hy) {
    std::vector<uint8_t> f;
    Put16(f, 0); Put16(f, 2); Put16(f, 1);                     // ICONDIR: cursor, 1 entry
    f.push_back(2); f.push_back(2); f.push_back(0); f.push_back(0);
    Put16(f, hx); Put16(f, hy);                                // CURSORDIRENTRY hotspot
    const uint32_t dib = 40 + 2 * 2 * 4 + 2 * 4;               // header + XOR 2x2x4 + AND 2 rows x 4
    Put32(f, dib); Put32(f, 22);
    Put32(f, 40); Put32(f, 2); Put32(f, 4); Put16(f, 1); Put16(f, 32);
    Put32(f, 0); Put32(f, 0); Put32(f, 0); Put32(f, 0); Put32(f, 0); Put32(f, 0);
    for (int i = 0; i < 4; ++i) Put32(f, 0xFF000000u | rgb);   // XOR, alpha FF
    Put32(f, 0); Put32(f, 0);                                  // AND rows: all 0
    return f;
}

// RIFF ACON with the given colors as frames; `seq`/`rates` (jiffies) optional.
std::vector<uint8_t> MakeAni(const std::vector<uint32_t>& colors, const std::vector<uint32_t>& seq,
                             const std::vector<uint32_t>& rates, uint32_t jif) {
    std::vector<uint8_t> body;
    PutTag(body, "ACON");
    PutTag(body, "anih"); Put32(body, 36);
    Put32(body, 36); Put32(body, static_cast<uint32_t>(colors.size()));
    Put32(body, static_cast<uint32_t>(seq.empty() ? colors.size() : seq.size()));
    Put32(body, 0); Put32(body, 0); Put32(body, 32); Put32(body, 1); Put32(body, jif);
    Put32(body, seq.empty() ? 1u : 3u);
    if (!rates.empty()) { PutTag(body, "rate"); Put32(body, static_cast<uint32_t>(rates.size() * 4)); for (uint32_t r : rates) Put32(body, r); }
    if (!seq.empty()) { PutTag(body, "seq "); Put32(body, static_cast<uint32_t>(seq.size() * 4)); for (uint32_t q : seq) Put32(body, q); }
    std::vector<uint8_t> list;
    PutTag(list, "fram");
    for (uint32_t c : colors) {
        const auto cur = MakeCur2x2(c, 1, 0);
        PutTag(list, "icon"); Put32(list, static_cast<uint32_t>(cur.size()));
        list.insert(list.end(), cur.begin(), cur.end());
        if (cur.size() & 1u) list.push_back(0);
    }
    PutTag(body, "LIST"); Put32(body, static_cast<uint32_t>(list.size()));
    body.insert(body.end(), list.begin(), list.end());
    std::vector<uint8_t> f;
    PutTag(f, "RIFF"); Put32(f, static_cast<uint32_t>(body.size()));
    f.insert(f.end(), body.begin(), body.end());
    return f;
}
} // namespace

/**
 * Cursor family (Sims2EP9 cursor manager 0xeb9ea0 + apply 0xeb9534). The game's stock cursors are
 * LoadCursorA(NULL, IDC_*) handles chosen per kind (0xeb9d67); each kind must reach the host as its
 * own system cursor, an animated .ani as timed steps, and the device (D3D9) cursor must hand the
 * pointer back to USER32 when the game calls SetCursor after it (last writer wins).
 */
void TestCursorFamily() {
    // IDC_* -> system cursor kinds (the 14 ids LoadCursorA accepts).
    using K = macky::SystemCursorKind;
    assert(macky::IsSystemCursorId(0x7F00) && macky::IsSystemCursorId(0x7F8B) && !macky::IsSystemCursorId(0x7F05));
    assert(macky::SystemCursorKindFor(0x7F00) == K::Arrow && macky::SystemCursorKindFor(0x7F02) == K::Wait);
    assert(macky::SystemCursorKindFor(0x7F89) == K::Hand && macky::SystemCursorKindFor(0x7F03) == K::Crosshair);
    assert(macky::SystemCursorKindFor(0x7F8A) == K::WaitArrow && macky::SystemCursorKindFor(0x7F88) == K::No);
    assert(macky::SystemCursorKindFor(0x7F84) == K::SizeWE && macky::SystemCursorKindFor(0x7F85) == K::SizeNS);
    assert(macky::SystemCursorKindFor(0x7F4242) == K::Arrow);

    // System cursors change the published state (and only when they differ).
    macky::PublishHostSystemCursor(macky::kIdcArrow, true);
    uint64_t seq = macky::HostCursorSeq();
    macky::PublishHostSystemCursor(0x7F02, true); // hourglass
    auto st = macky::GetHostCursor();
    assert(!st.custom && st.system_id == 0x7F02 && st.visible && macky::HostCursorSeq() > seq);
    seq = macky::HostCursorSeq();
    macky::PublishHostSystemCursor(0x7F02, true);
    assert(macky::HostCursorSeq() == seq);
    macky::PublishHostSystemCursor(0x7F89, true); // hand
    assert(macky::GetHostCursor().system_id == 0x7F89);

    // A device cursor owns the pointer while shown; the game calling SetCursor afterwards takes it back.
    macky::HostCursorImage img;
    const std::vector<uint8_t> px(16, 0xFF);
    assert(macky::HostCursorFromA8R8G8B8(px.data(), px.size(), 2, 2, 8, 0, 0, img));
    macky::PublishD3DCursorImage(&img);
    macky::PublishD3DCursorVisibility(true);
    assert(macky::GetHostCursor().custom);
    const uint64_t gen = macky::HostCursorD3DGeneration();
    macky::PublishHostSystemCursor(0x7F02, true);
    st = macky::GetHostCursor();
    assert(!st.custom && st.system_id == 0x7F02 && st.visible);
    macky::PublishD3DCursorImage(&img); // the next device cursor takes it again
    assert(macky::GetHostCursor().custom && macky::HostCursorD3DGeneration() > gen);
    macky::PublishD3DCursorVisibility(false);
    macky::PublishD3DCursorImage(nullptr);
    macky::PublishHostSystemCursor(macky::kIdcArrow, true);

    // .ani: steps in "seq " order with "rate" jiffies (1/60 s) converted to ms.
    macky::DecodedWinCursor ani;
    const auto file = MakeAni({0x0000FF, 0x00FF00, 0xFF0000}, {2, 0, 1, 1}, {6, 12, 3, 0}, 10);
    assert(macky::DecodeWindowsCursor(file.data(), file.size(), ani));
    assert(ani.steps.size() == 4);
    assert(ani.steps[0].image.rgba[0] == 0xFF && ani.steps[0].image.rgba[2] == 0x00); // frame 2: R=FF
    assert(ani.steps[1].image.rgba[2] == 0xFF);                                       // frame 0: B=FF
    assert(ani.steps[2].image.rgba[1] == 0xFF);                                       // frame 1: G=FF
    assert(ani.steps[0].ms == 100 && ani.steps[1].ms == 200 && ani.steps[2].ms == 50 && ani.steps[3].ms == 1);
    assert(ani.image.hot_x == 1 && ani.image.hot_y == 0 && ani.image.rgba == ani.steps[0].image.rgba);
    // No "seq "/"rate": frames in order, every step jifRate long.
    macky::DecodedWinCursor plain;
    const auto f2 = MakeAni({0x0000FF, 0x00FF00}, {}, {}, 30);
    assert(macky::DecodeWindowsCursor(f2.data(), f2.size(), plain));
    assert(plain.steps.size() == 2 && plain.steps[0].ms == 500 && plain.steps[1].ms == 500);
    // A one-frame .ani is just a static cursor; a plain .cur has no steps.
    macky::DecodedWinCursor one;
    const auto f1 = MakeAni({0x0000FF}, {}, {}, 10);
    assert(macky::DecodeWindowsCursor(f1.data(), f1.size(), one) && one.steps.empty());
    macky::DecodedWinCursor stat;
    const auto cur = MakeCur2x2(0x123456, 1, 1);
    assert(macky::DecodeWindowsCursor(cur.data(), cur.size(), stat) && stat.steps.empty());

    // Animated publish reaches the host with its steps; the same animation does not bump seq.
    macky::PublishHostCursorDecoded(ani, true);
    st = macky::GetHostCursor();
    assert(st.custom && st.steps.size() == 4 && st.visible);
    seq = macky::HostCursorSeq();
    macky::PublishHostCursorDecoded(ani, true);
    assert(macky::HostCursorSeq() == seq);
    macky::PublishHostCursorDecoded(plain, true); // a different animation does
    assert(macky::HostCursorSeq() > seq && macky::GetHostCursor().steps.size() == 2);
    macky::PublishHostSystemCursor(macky::kIdcArrow, true);
    assert(macky::GetHostCursor().steps.empty());
    std::cout << "[test_x86_hybrid] Cursor family: IDC_* kinds, system cursors, .ani steps/rates, D3D9 vs USER32 ownership OK.\n";
}

/**
 * D3D9 hardware cursor -> host_cursor. IDirect3DDevice9::SetCursorProperties hands an A8R8G8B8
 * surface (bytes B,G,R,A) that must reach the host as RGBA with the hotspot clamped inside it;
 * IDirect3DDevice9::ShowCursor(TRUE) shows it even while USER32 ShowCursor keeps its counter at -1
 * (Sims2EP9 hides the USER32 cursor when it switches to the D3D9 one, 0xeb961c). Before the game
 * publishes any cursor, a USER32 hide keeps the macOS arrow (Mac deviation). Runs first: the
 * host cursor slot is process-wide.
 */
void TestD3d9CursorToHost() {
    // 2x2 bitmap, pitch 12 (4 bytes of row padding). Pixels as A8R8G8B8 in memory: B,G,R,A.
    const std::vector<uint8_t> bgra = {
        0x10, 0x20, 0x30, 0xFF, 0x00, 0x00, 0xFF, 0x80, 0xEE, 0xEE, 0xEE, 0xEE,
        0x00, 0xFF, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x01, 0xEE, 0xEE, 0xEE, 0xEE,
    };
    macky::HostCursorImage img;
    assert(macky::HostCursorFromA8R8G8B8(bgra.data(), bgra.size(), 2, 2, 12, 7, 1, img));
    assert(img.width == 2 && img.height == 2);
    assert(img.hot_x == 1 && img.hot_y == 1); // (7,1) clamped to the 2x2 bitmap
    const std::vector<uint8_t> rgba = {
        0x30, 0x20, 0x10, 0xFF, 0xFF, 0x00, 0x00, 0x80,
        0x00, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x01,
    };
    assert(img.rgba == rgba);
    macky::HostCursorImage bad;
    assert(!macky::HostCursorFromA8R8G8B8(bgra.data(), 19, 2, 2, 12, 0, 0, bad)); // short: needs 12 + 8
    assert(macky::HostCursorFromA8R8G8B8(bgra.data(), 20, 2, 2, 12, 0, 0, bad));  // last row unpadded
    assert(!macky::HostCursorFromA8R8G8B8(bgra.data(), bgra.size(), 2, 2, 4, 0, 0, bad)); // pitch < w*4
    assert(!macky::HostCursorFromA8R8G8B8(bgra.data(), bgra.size(), 0, 2, 12, 0, 0, bad));

    // No custom cursor yet: a USER32 hide must not take the pointer away.
    macky::PublishHostCursorVisibility(false);
    auto st = macky::GetHostCursor();
    assert(!st.custom && st.visible);

    // The D3D9 cursor alone (bShow still FALSE) changes nothing on screen, but now the game owns
    // the cursor: the USER32 hide applies.
    uint64_t seq = macky::HostCursorSeq();
    macky::PublishD3DCursorImage(&img);
    st = macky::GetHostCursor();
    assert(!st.custom && !st.visible);
    assert(macky::HostCursorSeq() > seq);

    // ShowCursor(TRUE): the D3D9 image is published and visible despite the USER32 counter.
    macky::PublishD3DCursorVisibility(true);
    st = macky::GetHostCursor();
    assert(st.custom && st.visible);
    assert(st.image.rgba == rgba && st.image.hot_x == 1 && st.image.hot_y == 1);

    // Repeating the same state does not bump seq (no native cursor rebuilt every frame).
    seq = macky::HostCursorSeq();
    macky::PublishD3DCursorVisibility(true);
    macky::PublishD3DCursorImage(&img);
    assert(macky::HostCursorSeq() == seq);

    // ShowCursor(FALSE) with the USER32 cursor also hidden: the game asked for no cursor.
    macky::PublishD3DCursorVisibility(false);
    st = macky::GetHostCursor();
    assert(!st.visible);

    // USER32 shows its arrow again: the arrow comes back.
    macky::PublishHostCursorVisibility(true);
    st = macky::GetHostCursor();
    assert(!st.custom && st.visible);

    // Back to the D3D9 cursor; forgetting its image falls back to USER32.
    macky::PublishD3DCursorVisibility(true);
    assert(macky::GetHostCursor().custom);
    macky::PublishD3DCursorImage(nullptr);
    st = macky::GetHostCursor();
    assert(!st.custom && st.visible);
    macky::PublishD3DCursorVisibility(false);
    std::cout << "[test_x86_hybrid] D3D9 cursor: BGRA->RGBA, hotspot clamp, layering with USER32 OK.\n";
}

/**
 * LoadLibrary by name (docs/directx-arquitectura.md, point 4): a DLL macky-core does not provide
 * gives NULL + ERROR_MOD_NOT_FOUND (126), as on Windows, so tarzan-mac falls back from
 * glide2x.dll. Known modules give a non-NULL handle whatever the case, path or ".dll" suffix,
 * distinct per module and the same for every spelling; the exe's own name is ImageBase.
 */
void TestLoadLibraryByName() {
    constexpr uint32_t kOut = 0x00402000u, kIatLoad = 0x00403060u, kIatErr = 0x00403064u, kIatLoadW = 0x00403068u;
    constexpr uint32_t kStr = 0x00402100u; // strings, 0x20 bytes apart
    const char* names[] = {"glide2x.dll", "ddraw.dll", "C:\\WINDOWS\\system32\\DDRAW.DLL", "DDraw", "d3d9.dll",
                           "Glide3x", "api-ms-win-crt-runtime-l1-1-0.dll", "Sims2EP9.EXE"};
    constexpr uint32_t kNames = sizeof(names) / sizeof(names[0]);
    std::vector<uint8_t> code;
    auto u32 = [&](uint32_t v) { PushU32(code, v); };
    for (uint32_t i = 0; i < kNames; ++i) {
        PushU8(code, 0x68); u32(kStr + i * 0x20u);              // push name
        PushU8(code, 0xFF); PushU8(code, 0x15); u32(kIatLoad);  // call [LoadLibraryA]
        PushU8(code, 0xA3); u32(kOut + i * 8u);                 // mov [out+8i], eax
        PushU8(code, 0xFF); PushU8(code, 0x15); u32(kIatErr);   // call [GetLastError]
        PushU8(code, 0xA3); u32(kOut + i * 8u + 4u);            // mov [out+8i+4], eax
    }
    // LoadLibraryW(L"GLIDE2X") and LoadLibraryW(L"dsound.dll")
    PushU8(code, 0x68); u32(kStr + 0x200u);
    PushU8(code, 0xFF); PushU8(code, 0x15); u32(kIatLoadW);
    PushU8(code, 0xA3); u32(kOut + 0x80u);
    PushU8(code, 0x68); u32(kStr + 0x240u);
    PushU8(code, 0xFF); PushU8(code, 0x15); u32(kIatLoadW);
    PushU8(code, 0xA3); u32(kOut + 0x84u);
    PushU8(code, 0x31); PushU8(code, 0xC0); PushU8(code, 0xC3); // xor eax, eax; ret

    auto pe_bytes = BuildImportPe32(code, {"LoadLibraryA", "GetLastError", "LoadLibraryW"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    for (uint32_t i = 0; i < kNames; ++i) {
        assert(exec.WriteGuestBytes(kStr + i * 0x20u, names[i], std::strlen(names[i]) + 1));
    }
    auto put_wide = [&](uint32_t va, const char* s) {
        for (size_t i = 0;; ++i) {
            const uint16_t ch = static_cast<uint8_t>(s[i]);
            assert(exec.WriteGuestBytes(va + static_cast<uint32_t>(i * 2), &ch, 2));
            if (!ch) break;
        }
    };
    put_wide(kStr + 0x200u, "GLIDE2X");
    put_wide(kStr + 0x240u, "dsound.dll");
    macky::SetLastError(0u);
    auto res = exec.RunFromEntry(100000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] LoadLibrary: " << res.error << "\n";
    assert(res.halted_cleanly); // stack balanced across every stdcall LoadLibrary
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto handle = [&](uint32_t i) { return rd(kOut + i * 8u); };
    auto error = [&](uint32_t i) { return rd(kOut + i * 8u + 4u); };
    assert(handle(0) == 0u && error(0) == 126u);                  // glide2x.dll: ERROR_MOD_NOT_FOUND
    assert(handle(1) != 0u);                                      // ddraw.dll
    assert(handle(2) == handle(1) && handle(3) == handle(1));     // path, case and suffix ignored
    assert(handle(4) != 0u && handle(4) != handle(1));            // d3d9: its own module
    assert(handle(5) == 0u && error(5) == 126u);                  // Glide3x
    assert(handle(6) != 0u);                                      // API set
    assert(handle(7) == 0x00400000u);                             // the exe itself: ImageBase
    assert(rd(kOut + 0x80u) == 0u);                               // LoadLibraryW(L"GLIDE2X")
    assert(rd(kOut + 0x84u) != 0u && rd(kOut + 0x84u) != handle(1)); // LoadLibraryW(L"dsound.dll")
    std::cout << "[test_x86_hybrid] LoadLibrary: glide2x -> NULL + 126, ddraw/d3d9/dsound distinct handles OK.\n";
}
/**
 * A change-notification handle is waitable and stays unsignaled while nothing touches the
 * folder: the watcher thread blocks in WaitForMultipleObjects({change, stop}, INFINITE) until
 * the stop event. Sims2EP9's folder watcher (0x7c0086/0x7c00b8) has this exact shape. Before the
 * fix the handle was unknown to the sync table and counted as signaled, so each wait returned
 * WAIT_OBJECT_0 at once and every pass posted a message: 1.97 GB of guest heap by step ~82.6B.
 * Here the old behavior shows up as a runaway counter and a join that never finishes.
 */
void TestChangeNotificationBlocksUntilStop() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_change_notif_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "W");
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();
    // IAT: 0x403060 CreateThread, 64 FindFirstChangeNotificationA, 68 CreateEventA,
    // 6C WaitForMultipleObjects, 70 FindNextChangeNotification, 74 SetEvent,
    // 78 WaitForSingleObject, 7C Sleep, 80 FindCloseChangeNotification
    std::vector<uint8_t> code = {
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00,       // push 0, 0, 0
        0x68, 0x00, 0x11, 0x40, 0x00,             // push 0x401100 (watcher)
        0x6A, 0x00, 0x6A, 0x00,                   // push 0, 0
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [CreateThread]
        0x8B, 0xF0,                               // mov esi, eax
        0x6A, 0x0A,                               // push 10
        0xFF, 0x15, 0x7C, 0x30, 0x40, 0x00,       // call [Sleep]   (the watcher arms and waits)
        0xFF, 0x35, 0x14, 0x20, 0x40, 0x00,       // push [0x402014] (stop event)
        0xFF, 0x15, 0x74, 0x30, 0x40, 0x00,       // call [SetEvent]
        0x6A, 0xFF, 0x56,                         // push INFINITE, push esi
        0xFF, 0x15, 0x78, 0x30, 0x40, 0x00,       // call [WaitForSingleObject] (join)
        0x6A, 0x18, 0x6A, 0x01,                   // push filter, push TRUE
        0x68, 0x20, 0x21, 0x40, 0x00,             // push 0x402120 ("C:\nope")
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [FindFirstChangeNotificationA]
        0xA3, 0x04, 0x20, 0x40, 0x00,             // mov [0x402004], eax
        0xA1, 0x00, 0x20, 0x40, 0x00,             // mov eax, [0x402000] (passes that saw a "change")
        0xC3,                                     // ret
    };
    code.resize(0x100, 0xCC);
    const std::vector<uint8_t> watcher = {        // 0x401100
        0x6A, 0x18, 0x6A, 0x01,                   // push 0x18 (SIZE|LAST_WRITE), push TRUE
        0x68, 0x00, 0x21, 0x40, 0x00,             // push 0x402100 ("C:\W")
        0xFF, 0x15, 0x64, 0x30, 0x40, 0x00,       // call [FindFirstChangeNotificationA]
        0xA3, 0x10, 0x20, 0x40, 0x00,             // mov [0x402010], eax
        0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x01, 0x6A, 0x00, // CreateEventA(NULL, TRUE, FALSE, NULL)
        0xFF, 0x15, 0x68, 0x30, 0x40, 0x00,
        0xA3, 0x14, 0x20, 0x40, 0x00,             // mov [0x402014], eax
        // loop:
        0x6A, 0xFF, 0x6A, 0x00,                   // push INFINITE, push FALSE
        0x68, 0x10, 0x20, 0x40, 0x00, 0x6A, 0x02, // push handles, push 2
        0xFF, 0x15, 0x6C, 0x30, 0x40, 0x00,       // call [WaitForMultipleObjects]
        0x85, 0xC0, 0x75, 0x14,                   // test eax, eax; jnz done
        0xFF, 0x05, 0x00, 0x20, 0x40, 0x00,       // inc dword [0x402000]
        0xFF, 0x35, 0x10, 0x20, 0x40, 0x00,       // push [0x402010]
        0xFF, 0x15, 0x70, 0x30, 0x40, 0x00,       // call [FindNextChangeNotification]
        0xEB, 0xD7,                               // jmp loop
        // done:
        0xFF, 0x35, 0x10, 0x20, 0x40, 0x00,       // push [0x402010]
        0xFF, 0x15, 0x80, 0x30, 0x40, 0x00,       // call [FindCloseChangeNotification]
        0x33, 0xC0, 0xC2, 0x04, 0x00,             // xor eax, eax; ret 4
    };
    code.insert(code.end(), watcher.begin(), watcher.end());
    auto bytes = BuildImportPe32(code, {"CreateThread", "FindFirstChangeNotificationA", "CreateEventA", "WaitForMultipleObjects",
                                        "FindNextChangeNotification", "SetEvent", "WaitForSingleObject", "Sleep",
                                        "FindCloseChangeNotification"});
    std::memcpy(bytes.data() + 0x600 + 0x100, "C:\\W", 5);
    std::memcpy(bytes.data() + 0x600 + 0x120, "C:\\nope", 8);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(30000000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] change notification: " << res.error << "\n";
    assert(res.halted_cleanly);   // the watcher saw the stop event and the join finished
    assert(res.exit_eax == 0u);   // no phantom "folder changed" passes
    uint32_t h = 0, missing = 0;
    assert(exec.ReadGuestU32(0x00402010u, h) && h != 0u && h != 0xFFFFFFFFu);
    assert(exec.ReadGuestU32(0x00402004u, missing) && missing == 0xFFFFFFFFu); // missing folder: INVALID_HANDLE_VALUE
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] FindFirstChangeNotification: unsignaled until stop, no phantom changes OK.\n";
}

/**
 * FNSTENV/FLDENV and FNSAVE/FRSTOR, as Sims2EP9's CRT uses them: 0xe6dab3 stores the
 * environment, ORs C0/C1/C3 into the saved status word and reloads it; 0xe5ebcd saves the
 * whole FPU around a helper call and restores it. Before the fix every one of the four was
 * "Unsupported x87". Also checks the 80-bit round trip of +infinity (FSTP/FLD m80).
 */
void TestX87EnvironmentAndSave() {
    const std::vector<uint8_t> code = {
        0x66, 0xC7, 0x05, 0x80, 0x21, 0x40, 0x00, 0x60, 0x03,       // mov word [0x402180], 0x0360
        0xD9, 0x2D, 0x80, 0x21, 0x40, 0x00,                         // fldcw [0x402180]
        0xD9, 0xE8,                                                 // fld1
        0xD9, 0xEB,                                                 // fldpi (TOP = 6)
        0xD9, 0x35, 0x00, 0x20, 0x40, 0x00,                         // fnstenv [0x402000]
        0xD9, 0x3D, 0x00, 0x21, 0x40, 0x00,                         // fnstcw [0x402100]  (masked: 0x037F)
        0x81, 0x0D, 0x04, 0x20, 0x40, 0x00, 0x00, 0x43, 0x00, 0x00, // or dword [0x402004], 0x4300
        0xD9, 0x25, 0x00, 0x20, 0x40, 0x00,                         // fldenv [0x402000]
        0xDF, 0xE0,                                                 // fnstsw ax
        0xA3, 0x04, 0x21, 0x40, 0x00,                               // mov [0x402104], eax
        0xD9, 0x3D, 0x08, 0x21, 0x40, 0x00,                         // fnstcw [0x402108]  (restored 0x0360)
        0xDD, 0x35, 0x40, 0x20, 0x40, 0x00,                         // fnsave [0x402040]
        0xDF, 0xE0,                                                 // fnstsw ax (after FNINIT: 0)
        0xA3, 0x0C, 0x21, 0x40, 0x00,                               // mov [0x40210C], eax
        0xD9, 0x3D, 0x10, 0x21, 0x40, 0x00,                         // fnstcw [0x402110]  (0x037F)
        0xD9, 0xEE, 0xD9, 0xEE,                                     // fldz; fldz (clobber)
        0xDD, 0x25, 0x40, 0x20, 0x40, 0x00,                         // frstor [0x402040]
        0xDD, 0x1D, 0x20, 0x21, 0x40, 0x00,                         // fstp qword [0x402120] (pi)
        0xDD, 0x1D, 0x28, 0x21, 0x40, 0x00,                         // fstp qword [0x402128] (1.0)
        0xD9, 0x3D, 0x14, 0x21, 0x40, 0x00,                         // fnstcw [0x402114]  (0x0360 again)
        0xD9, 0xE8, 0xD9, 0xEE,                                     // fld1; fldz
        0xDE, 0xF9,                                                 // fdivp st(1), st -> +inf
        0xDB, 0x3D, 0x40, 0x21, 0x40, 0x00,                         // fstp tbyte [0x402140]
        0xDB, 0x2D, 0x40, 0x21, 0x40, 0x00,                         // fld tbyte [0x402140]
        0xDD, 0x1D, 0x50, 0x21, 0x40, 0x00,                         // fstp qword [0x402150]
        0xDF, 0xE0,                                                 // fnstsw ax
        0xC3,                                                       // ret
    };
    auto bytes = BuildPlainPe32(code);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry();
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] x87 env/save: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto rd16 = [&](uint32_t va) { return rd(va) & 0xFFFFu; };
    auto rdf = [&](uint32_t va) { double d = 0; assert(exec.ReadGuestBytes(va, &d, 8)); return d; };
    // FNSTENV image: FCW, FSW (TOP = 6, condition codes added by the OR), FTW (pi and 1.0 in
    // physical 6/7 are valid = 00, the six zero registers are tagged 01).
    assert(rd16(0x402000) == 0x0360u);
    assert(rd16(0x402004) == (0x4300u | (6u << 11)));
    assert(rd16(0x402008) == 0x0555u);
    assert(rd16(0x402100) == 0x037Fu);                  // FNSTENV masked every exception
    assert(rd16(0x402104) == (0x4300u | (6u << 11)));   // FLDENV took the edited FSW
    assert(rd16(0x402108) == 0x0360u);                  // ... and the saved FCW
    // FNSAVE: environment + ST(0)..ST(7); ST(1) = 1.0 as an 80-bit real; then FNINIT.
    assert(rd16(0x402040) == 0x0360u);
    uint8_t one80[10]{};
    assert(exec.ReadGuestBytes(0x402040 + 28 + 10, one80, 10));
    const uint8_t one80_ref[10] = {0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F};
    assert(std::memcmp(one80, one80_ref, 10) == 0);
    assert(rd16(0x40210C) == 0u);
    assert(rd16(0x402110) == 0x037Fu);
    // FRSTOR brought back the exact stack, FCW and condition codes.
    assert(rdf(0x402120) == 3.14159265358979323846);
    assert(rdf(0x402128) == 1.0);
    assert(rd16(0x402114) == 0x0360u);
    // +inf survives the 80-bit format: exponent 0x7FFF, integer bit only.
    uint8_t inf80[10]{};
    assert(exec.ReadGuestBytes(0x402140, inf80, 10));
    const uint8_t inf80_ref[10] = {0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x7F};
    assert(std::memcmp(inf80, inf80_ref, 10) == 0);
    assert(std::isinf(rdf(0x402150)) && rdf(0x402150) > 0);
    assert((res.exit_eax & 0x3800u) == 0u);             // the stack is balanced again (TOP = 0)
    std::cout << "[test_x86_hybrid] x87 FNSTENV/FLDENV, FNSAVE/FRSTOR and 80-bit infinity OK.\n";
}

/**
 * IDirect3D9::QueryInterface answers IID_IUnknown and IID_IDirect3D9 with itself (AddRef'd),
 * any other IID with E_NOINTERFACE and *ppv = NULL, and a NULL ppv with E_POINTER. Before the
 * fix it returned D3D_OK and `self` for any IID, with no AddRef.
 */
void TestD3d9QueryInterface() {
    std::vector<uint8_t> code = {
        0x6A, 0x20,                               // push 32 (D3D_SDK_VERSION)
        0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // call [Direct3DCreate9]
        0x8B, 0xF0,                               // mov esi, eax
        0x89, 0x35, 0x00, 0x20, 0x40, 0x00,       // mov [0x402000], esi
    };
    auto qi = [&](uint32_t ppv, uint32_t iid, uint32_t hr_out) {
        if (ppv) { code.push_back(0x68); PushU32(code, ppv); } else { code.push_back(0x6A); code.push_back(0x00); }
        code.push_back(0x68); PushU32(code, iid);
        code.insert(code.end(), {0x56, 0x8B, 0x06, 0xFF, 0x10});  // push esi; mov eax, [esi]; call [eax]
        code.push_back(0xA3); PushU32(code, hr_out);
    };
    qi(0x402010, 0x402080, 0x402020);   // IID_IDirect3D9
    qi(0x402014, 0x402090, 0x402024);   // IID_IUnknown
    qi(0x402018, 0x4020A0, 0x402028);   // IID_IDirect3DDevice9: not this object
    qi(0, 0x402080, 0x40202C);          // NULL ppv
    code.insert(code.end(), {0x56, 0x8B, 0x06, 0xFF, 0x50, 0x04}); // AddRef
    code.push_back(0xA3); PushU32(code, 0x402030);
    code.insert(code.end(), {0x31, 0xC0, 0xC3});
    auto bytes = BuildImportPe32(code, {"Direct3DCreate9"});
    const uint8_t iid_d3d9[16] = {0xCA, 0xCB, 0xBD, 0x81, 0xD4, 0x64, 0x6D, 0x42, 0xAE, 0x8D, 0xAD, 0x01, 0x47, 0xF4, 0x27, 0x5C};
    const uint8_t iid_unk[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    const uint8_t iid_dev9[16] = {0x96, 0x3B, 0x22, 0xD0, 0x7A, 0xBF, 0xFD, 0x43, 0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB};
    std::memcpy(bytes.data() + 0x600 + 0x80, iid_d3d9, 16);
    std::memcpy(bytes.data() + 0x600 + 0x90, iid_unk, 16);
    std::memcpy(bytes.data() + 0x600 + 0xA0, iid_dev9, 16);
    WriteU32(bytes, 0x600 + 0x18, 0xDEADBEEFu);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(100000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] D3D9 QI: " << res.error << "\n";
    assert(res.halted_cleanly);
    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    const uint32_t obj = rd(0x402000);
    assert(obj != 0u);
    assert(rd(0x402020) == 0u && rd(0x402010) == obj);           // IID_IDirect3D9
    assert(rd(0x402024) == 0u && rd(0x402014) == obj);           // IID_IUnknown
    assert(rd(0x402028) == 0x80004002u && rd(0x402018) == 0u);   // E_NOINTERFACE, *ppv = NULL
    assert(rd(0x40202C) == 0x80004003u);                         // E_POINTER
    assert(rd(0x402030) == 4u);                                  // 1 (create) + 2 QI + this AddRef
    std::cout << "[test_x86_hybrid] IDirect3D9::QueryInterface: IUnknown/IDirect3D9, E_NOINTERFACE, E_POINTER OK.\n";
}
} // namespace

/**
 * The game's HKCU write (0x109ff40): RegCreateKeyExA(HKCU, "Software\\EA Games\\The Sims 2\\Opts") +
 * RegSetValueExA(REG_SZ) and then RegCloseKey, or never a close at all. Driven through the guest
 * imports. The file must exist right after the write (write-through), also without RegCloseKey,
 * and a new process state must read the value back. RegFlushKey must be a known import.
 */
void TestGuestHkcuWriteIsPersisted() {
    const fs::path dir = fs::temp_directory_path() / ("macky_x86_hkcu_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    const std::string path = (dir / "registry_hkcu.json").string();
    auto& reg = macky::Win32Registry::Instance();
    reg.Clear();
    reg.EnableHkcuPersistence(path);

    constexpr uint32_t kOut = 0x00402000u, kSub = 0x00402040u, kVal = 0x00402100u, kData = 0x00402140u;
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    std::vector<uint8_t> code;
    auto push_imm = [&](uint32_t v) { PushU8(code, 0x68); PushU32(code, v); };
    auto push_mem = [&](uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); };
    auto call_iat = [&](uint32_t i) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, iat(i)); };
    auto store_eax = [&](uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); };
    // RegCreateKeyExA(HKCU, sub, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &out, &disp)
    push_imm(kOut + 8); push_imm(kOut); push_imm(0); push_imm(0xF003F); push_imm(0); push_imm(0); push_imm(0);
    push_imm(kSub); push_imm(0x80000001u); call_iat(0); store_eax(kOut + 0x10);
    // RegSetValueExA(out, "Opt", 0, REG_SZ, "yes", 4)  -- and no RegCloseKey
    push_imm(4); push_imm(kData); push_imm(1); push_imm(0); push_imm(kVal); push_mem(kOut); call_iat(1); store_eax(kOut + 0x14);
    push_mem(kOut); call_iat(2); store_eax(kOut + 0x18); // RegFlushKey(out)
    code.insert(code.end(), {0x31, 0xC0, 0xC3});

    auto bytes = BuildImportPe32(code, {"RegCreateKeyExA", "RegSetValueExA", "RegFlushKey"});
    auto put = [&](uint32_t va, const char* str) { std::memcpy(bytes.data() + 0x600 + (va - 0x00402000u), str, std::strlen(str) + 1); };
    put(kSub, "Software\\EA Games\\The Sims 2\\Opts");
    put(kVal, "Opt");
    put(kData, "yes");
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    auto res = exec.RunFromEntry(200000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] hkcu: " << res.error << "\n";
    assert(res.halted_cleanly);
    uint32_t v = 0;
    assert(exec.ReadGuestU32(kOut + 0x10, v) && v == 0u); // RegCreateKeyExA
    assert(exec.ReadGuestU32(kOut + 0x14, v) && v == 0u); // RegSetValueExA
    assert(exec.ReadGuestU32(kOut + 0x18, v) && v == 0u); // RegFlushKey
    assert(fs::exists(path));                              // written without any RegCloseKey

    reg.Clear();
    assert(reg.EnableHkcuPersistence(path));
    macky::HKEY hk = nullptr;
    assert(macky::RegOpenKeyExA(macky::HKEY_CURRENT_USER, "Software\\EA Games\\The Sims 2\\Opts", 0, macky::KEY_READ, &hk) == 0);
    char buf[8] = {};
    macky::DWORD size = sizeof(buf), type = 0;
    assert(macky::RegQueryValueExA(hk, "Opt", nullptr, &type, reinterpret_cast<macky::BYTE*>(buf), &size) == 0);
    assert(std::string(buf) == "yes");
    reg.EnableHkcuPersistence("");
    reg.Clear();
    fs::remove_all(dir);
    std::cout << "[test_x86_hybrid] guest HKCU write (no CloseKey) persisted and reloaded OK.\n";
}

// A hand-written "lifted module" with the shape X86StaticLifter emits for `call W` when W is
// not lifted: push the return address, s.interp(W), then RetCheck. W is a guest longjmp: it
// restores main's ESP and jumps into main, so X's frame is left without RET (LiftedAbandon).
namespace hand_lifted {
constexpr uint32_t kX = 0x00401040u, kXRet = 0x00401045u, kW = 0x00401080u;
int retchecks = 0; // X's RetCheck saw an EIP other than its return address

void X(macky_lifted::X86State& s) {
    const uint32_t frame_esp = s.esp;
    s.icount += 1;                                                  // call W
    s.esp -= 4u;
    std::memcpy(s.guest_mem + s.esp, &kXRet, 4);
    s.interp(s, kW, s.esp);
    if (s.eip != kXRet) { ++retchecks; s.interp(s, s.eip, frame_esp); return; }
    s.icount += 1;                                                  // ret
    std::memcpy(&s.eip, s.guest_mem + s.esp, 4);
    s.esp += 4u;
}

bool Call(macky_lifted::X86State* s, uint32_t va) {
    if (va != kX) return false;
    X(*s);
    return true;
}
} // namespace hand_lifted

/**
 * Unwind by return: the abandon goes back through the lifted frame by plain returns (the hook
 * hands back an EIP no RetCheck matches, X hands it to s.interp, which returns at once) instead
 * of a host C++ exception. Same guest result both ways; MACKY_UNWIND_RETURNS=0 = the old throw.
 */
void TestLiftedAbandonByReturn() {
    std::vector<uint8_t> code(0x93, 0xCC);
    const uint8_t main_code[] = {
        0x89, 0x25, 0x00, 0x20, 0x40, 0x00,                         // mov [0x402000], esp
        0xE8, 0x35, 0x00, 0x00, 0x00,                               // call X (0x401040)
        0xC7, 0x05, 0x08, 0x20, 0x40, 0x00, 0x01, 0x00, 0x00, 0x00, // mov dword [0x402008], 1 (never)
        0xA3, 0x04, 0x20, 0x40, 0x00,                               // cont: mov [0x402004], eax
        0xC3};                                                      //       ret
    const uint8_t x_code[] = {0xE8, 0x3B, 0x00, 0x00, 0x00, 0xC3};  // X: call W; ret
    const uint8_t w_code[] = {
        0x8B, 0x25, 0x00, 0x20, 0x40, 0x00,                         // W: mov esp, [0x402000]
        0xB8, 0x5A, 0x00, 0x00, 0x00,                               //    mov eax, 0x5A
        0xE9, 0x85, 0xFF, 0xFF, 0xFF};                              //    jmp cont (0x401015)
    std::memcpy(code.data(), main_code, sizeof(main_code));
    std::memcpy(code.data() + 0x40, x_code, sizeof(x_code));
    std::memcpy(code.data() + 0x80, w_code, sizeof(w_code));
    auto bytes = BuildImportPe32(code, {"GetTickCount"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    for (const bool by_return : {true, false}) {
        hand_lifted::retchecks = 0;
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        exec.SetUnwindByReturn(by_return);
        exec.RegisterLiftedFunctions(&hand_lifted::Call, {hand_lifted::kX});
        auto res = exec.RunFromEntry(100000);
        if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] abandon by return: " << res.error << "\n";
        assert(res.halted_cleanly && res.error.empty());
        uint32_t got = 0, never = 0;
        assert(exec.ReadGuestU32(0x00402004u, got) && exec.ReadGuestU32(0x00402008u, never));
        assert(got == 0x5Au && never == 0u && res.exit_eax == 0x5Au);
        const auto& st = exec.GetLiftedStats();
        assert(st.native_calls == 1 && st.interp_handoffs == 1);
        assert(st.abandon_returns == (by_return ? 1u : 0u) && st.abandon_throws == (by_return ? 0u : 1u));
        assert(hand_lifted::retchecks == (by_return ? 1 : 0)); // the throw skips X's RetCheck
    }
    std::cout << "[test_x86_hybrid] LiftedAbandon by plain return through a lifted frame (and by host throw) OK.\n";
}

// SecuROM-style indirect jump (`jmp [slot]`) from the middle of a lifted function (esp != frame_esp)
// into another lifted entry: InterpFromLifted dispatches directly to native with the same sentinel
// (no nested RunLoop), handles nested direct jumps with distinct sentinels, and still falls back to
// RunNested if the native target returns before reaching frame_esp's sentinel.
namespace securom_direct {
constexpr uint32_t kOuter = 0x00401040u;
constexpr uint32_t kMid = 0x00401060u;
constexpr uint32_t kInner = 0x00401080u;
constexpr uint32_t kPartialOuter = 0x004010A0u;
constexpr uint32_t kPartialTarget = 0x004010C0u;
constexpr uint32_t kPartialAfter = 0x004010D0u;

void Outer(macky_lifted::X86State& s) {
    const uint32_t frame_esp = s.esp;
    // Push a saved value (esp != frame_esp), then hand off to kMid via s.interp.
    s.esp -= 4u;
    const uint32_t saved = 0x11223344u;
    std::memcpy(s.guest_mem + s.esp, &saved, 4);
    s.icount += 1;
    s.interp(s, kMid, frame_esp);
}

void Mid(macky_lifted::X86State& s) {
    const uint32_t frame_esp = s.esp + 4u; // caller pushed 1 word above original frame_esp
    // Push another word and chain directly into kInner (tests nested_depth_ sentinel separation).
    s.esp -= 4u;
    const uint32_t saved2 = 0x55667788u;
    std::memcpy(s.guest_mem + s.esp, &saved2, 4);
    s.icount += 1;
    s.interp(s, kInner, frame_esp);
}

void Inner(macky_lifted::X86State& s) {
    // Verify the two pushed values are intact, pop both, set eax, and RET through frame_esp's sentinel.
    uint32_t v2 = 0, v1 = 0;
    std::memcpy(&v2, s.guest_mem + s.esp, 4);
    s.esp += 4u;
    std::memcpy(&v1, s.guest_mem + s.esp, 4);
    s.esp += 4u;
    s.eax = (v1 == 0x11223344u && v2 == 0x55667788u) ? 0x1337CAFEu : 0xBAD00001u;
    s.icount += 3;
    std::memcpy(&s.eip, s.guest_mem + s.esp, 4);
    s.esp += 4u;
}

void PartialOuter(macky_lifted::X86State& s) {
    const uint32_t frame_esp = s.esp;
    // Push a local return address pointing to interpreted tail kPartialAfter, then jump to kPartialTarget.
    s.esp -= 4u;
    std::memcpy(s.guest_mem + s.esp, &kPartialAfter, 4);
    s.icount += 1;
    s.interp(s, kPartialTarget, frame_esp);
}

void PartialTarget(macky_lifted::X86State& s) {
    // Returns to kPartialAfter (not frame_esp's sentinel): InterpFromLifted must continue in RunNested.
    s.eax = 0x40u;
    s.icount += 2;
    std::memcpy(&s.eip, s.guest_mem + s.esp, 4);
    s.esp += 4u;
}

bool Call(macky_lifted::X86State* s, uint32_t va) {
    if (va == kOuter) { Outer(*s); return true; }
    if (va == kMid) { Mid(*s); return true; }
    if (va == kInner) { Inner(*s); return true; }
    if (va == kPartialOuter) { PartialOuter(*s); return true; }
    if (va == kPartialTarget) { PartialTarget(*s); return true; }
    return false;
}
} // namespace securom_direct

void TestInterpFromLiftedDirectNativeJump() {
    std::vector<uint8_t> code(0xE0, 0xCC);
    // Entry 0x401000: call kOuter (0x401040); mov [0x402000], eax; call kPartialOuter (0x4010A0); ret
    const uint8_t main_code[] = {
        0xE8, 0x3B, 0x00, 0x00, 0x00,       // call 0x401040
        0xA3, 0x00, 0x20, 0x40, 0x00,       // mov [0x402000], eax
        0xE8, 0x91, 0x00, 0x00, 0x00,       // call 0x4010A0
        0xC3};                              // ret
    // Interpreted tail at 0x4010D0: add eax, 2; ret (pops frame_esp's sentinel)
    const uint8_t tail_code[] = {0x83, 0xC0, 0x02, 0xC3};
    std::memcpy(code.data(), main_code, sizeof(main_code));
    std::memcpy(code.data() + 0xD0, tail_code, sizeof(tail_code));
    auto bytes = BuildImportPe32(code, {"GetTickCount"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.RegisterLiftedFunctions(
        &securom_direct::Call,
        {securom_direct::kOuter, securom_direct::kMid, securom_direct::kInner,
         securom_direct::kPartialOuter, securom_direct::kPartialTarget});
    auto res = exec.RunFromEntry(10000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] securom direct jump: " << res.error << "\n";
    assert(res.halted_cleanly && res.error.empty());
    uint32_t out1 = 0;
    assert(exec.ReadGuestU32(0x00402000u, out1));
    assert(out1 == 0x1337CAFEu);
    assert(res.exit_eax == 0x42u);
    const auto& st = exec.GetLiftedStats();
    // All 5 lifted functions ran natively (kMid, kInner, kPartialTarget via direct dispatch in InterpFromLifted).
    assert(st.native_calls == 5);
    assert(st.interp_handoffs == 3);
    std::cout << "[test_x86_hybrid] InterpFromLifted direct native jump (esp != frame_esp + nested + partial tail) OK.\n";
}

/**
 * ReadFile on a FILE_FLAG_OVERLAPPED handle leaves OVERLAPPED.hEvent signaled (success and EOF), so
 * WaitForSingleObject(hEvent, INFINITE) does not block; GetOverlappedResult reports the bytes, or
 * FALSE + ERROR_HANDLE_EOF at the end. ReadFileEx only queues its completion routine as a user APC:
 * SleepEx(0, FALSE) does not run it, SleepEx(INFINITE, TRUE) runs it with (error, bytes, lpOverlapped)
 * and returns WAIT_IO_COMPLETION.
 */
void TestOverlappedEventResultAndReadFileEx() {
    const fs::path root = fs::temp_directory_path() / ("macky_x86_overlapped_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "R");
    std::ofstream(root / "R" / "data.bin", std::ios::binary) << "0123456789abcdef";
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    constexpr uint32_t kOut = 0x00402000u, kPath = 0x00402100u, kOv = 0x00402120u, kOv2 = 0x00402140u,
                       kOv3 = 0x00402160u, kBuf = 0x00402180u;
    // Imports: 0 CreateFileA, 1 ReadFile, 2 CreateEventA, 3 WaitForSingleObject, 4 GetOverlappedResult,
    //          5 ReadFileEx, 6 SleepEx, 7 GetLastError
    const std::vector<std::string> imports = {"CreateFileA", "ReadFile", "CreateEventA", "WaitForSingleObject",
                                              "GetOverlappedResult", "ReadFileEx", "SleepEx", "GetLastError"};
    auto iat = [](uint32_t i) { return 0x00403060u + 4u * i; };
    struct Asm {
        std::vector<uint8_t> code;
        void push_imm(uint32_t v) { PushU8(code, 0x68); PushU32(code, v); }
        void push_mem(uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x35); PushU32(code, va); }
        void call_iat(uint32_t va) { PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, va); }
        void store_eax(uint32_t va) { PushU8(code, 0xA3); PushU32(code, va); }
        void load_eax(uint32_t va) { PushU8(code, 0xA1); PushU32(code, va); }
    };
    auto open_overlapped = [&](Asm& a, uint32_t slot) {
        a.push_imm(0); a.push_imm(0x40000080u); a.push_imm(3); a.push_imm(0); a.push_imm(1);
        a.push_imm(0x80000000u); a.push_imm(kPath);
        a.call_iat(iat(0)); a.store_eax(slot);
    };
    auto put_into = [&](std::vector<uint8_t>& bytes, uint32_t va, const void* src, size_t n) {
        std::memcpy(bytes.data() + 0x600 + (va - 0x00402000u), src, n);
    };

    { // Part 1: hEvent + GetOverlappedResult
        Asm a;
        open_overlapped(a, kOut);                                        // h
        a.push_imm(0); a.push_imm(0); a.push_imm(1); a.push_imm(0); a.call_iat(iat(2)); // CreateEventA(manual, unsignaled)
        a.store_eax(kOut + 4); a.store_eax(kOv + 16); a.store_eax(kOv3 + 16);
        a.push_imm(kOv); a.push_imm(kOut + 8); a.push_imm(4); a.push_imm(kBuf); a.push_mem(kOut);
        a.call_iat(iat(1)); a.store_eax(kOut + 12);                      // ReadFile ov (offset 6) -> TRUE
        a.push_imm(0xFFFFFFFFu); a.push_mem(kOut + 4); a.call_iat(iat(3)); a.store_eax(kOut + 16); // wait(hEvent)
        a.push_imm(0); a.push_imm(kOut + 20); a.push_imm(kOv); a.push_mem(kOut);
        a.call_iat(iat(4)); a.store_eax(kOut + 24);                      // GetOverlappedResult -> TRUE, 4
        a.push_imm(kOv3); a.push_imm(kOut + 28); a.push_imm(4); a.push_imm(kBuf + 8); a.push_mem(kOut);
        a.call_iat(iat(1)); a.store_eax(kOut + 32);                      // ReadFile at EOF -> FALSE, event signaled
        a.push_imm(0xFFFFFFFFu); a.push_mem(kOut + 4); a.call_iat(iat(3)); a.store_eax(kOut + 36);
        a.push_imm(0); a.push_imm(kOut + 40); a.push_imm(kOv3); a.push_mem(kOut);
        a.call_iat(iat(4)); a.store_eax(kOut + 44);                      // GetOverlappedResult -> FALSE
        a.call_iat(iat(7)); a.store_eax(kOut + 48);                      // GetLastError -> 38
        a.code.insert(a.code.end(), {0x31, 0xC0, 0xC3});
        assert(a.code.size() < 0x200);
        auto bytes = BuildImportPe32(a.code, imports);
        put_into(bytes, kPath, "C:\\R\\data.bin", 14);
        const uint32_t ov1[5] = {0xFFFFFFFFu, 0xFFFFFFFFu, 6u, 0u, 0u};
        const uint32_t ov3[5] = {0xFFFFFFFFu, 0xFFFFFFFFu, 16u, 0u, 0u};
        put_into(bytes, kOv, ov1, sizeof(ov1));
        put_into(bytes, kOv3, ov3, sizeof(ov3));
        macky::PeImage pe;
        assert(pe.LoadFromBytes(bytes));
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        auto res = exec.RunFromEntry(200000);
        if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] overlapped: " << res.error << "\n";
        assert(res.halted_cleanly);
        auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
        assert(rd(kOut + 12) == 1u && rd(kOut + 8) == 4u);
        assert(rd(kOut + 16) == 0u);                                     // WAIT_OBJECT_0, no hang
        assert(rd(kOut + 24) == 1u && rd(kOut + 20) == 4u);
        assert(rd(kOut + 32) == 0u);
        assert(rd(kOut + 36) == 0u);
        assert(rd(kOut + 44) == 0u && rd(kOut + 40) == 0u && rd(kOut + 48) == 38u);
    }
    { // Part 2: ReadFileEx completion routine runs only in an alertable wait
        constexpr uint32_t kApc = kOut + 64, kSnap = kOut + 80;
        Asm a;
        open_overlapped(a, kOut);
        a.push_imm(0x00401180u); a.push_imm(kOv2); a.push_imm(4); a.push_imm(kBuf); a.push_mem(kOut);
        a.call_iat(iat(5)); a.store_eax(kOut + 4);                       // ReadFileEx -> TRUE
        a.push_imm(0); a.push_imm(0); a.call_iat(iat(6));                // SleepEx(0, FALSE)
        a.load_eax(kApc + 8); a.store_eax(kSnap);                        // routine must not have run
        a.push_imm(1); a.push_imm(0xFFFFFFFFu); a.call_iat(iat(6));      // SleepEx(INFINITE, TRUE)
        a.store_eax(kOut + 8);                                           // 0xC0
        a.code.insert(a.code.end(), {0x31, 0xC0, 0xC3});
        assert(a.code.size() < 0x180);
        a.code.resize(0x180, 0xCC);
        const std::vector<uint8_t> routine = {                           // 0x401180: (err, bytes, ov)
            0x8B, 0x44, 0x24, 0x04, 0xA3, 0x40, 0x20, 0x40, 0x00,       // [kApc]   = err
            0x8B, 0x44, 0x24, 0x08, 0xA3, 0x44, 0x20, 0x40, 0x00,       // [kApc+4] = bytes
            0x8B, 0x44, 0x24, 0x0C, 0xA3, 0x48, 0x20, 0x40, 0x00,       // [kApc+8] = ov
            0xC2, 0x0C, 0x00};
        a.code.insert(a.code.end(), routine.begin(), routine.end());
        auto bytes = BuildImportPe32(a.code, imports);
        put_into(bytes, kPath, "C:\\R\\data.bin", 14);
        const uint32_t ov[5] = {0xFFFFFFFFu, 0xFFFFFFFFu, 2u, 0u, 0u};
        put_into(bytes, kOv2, ov, sizeof(ov));
        macky::PeImage pe;
        assert(pe.LoadFromBytes(bytes));
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        auto res = exec.RunFromEntry(200000);
        if (!res.halted_cleanly) std::cerr << "[test_x86_hybrid] ReadFileEx: " << res.error << "\n";
        assert(res.halted_cleanly);
        auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
        assert(rd(kOut + 4) == 1u);
        assert(rd(kSnap) == 0u);                                         // SleepEx(0, FALSE) ran no APC
        assert(rd(kOut + 8) == 0xC0u);                                   // WAIT_IO_COMPLETION
        assert(rd(kApc) == 0u && rd(kApc + 4) == 4u && rd(kApc + 8) == kOv2);
        std::string got(4, '\0');
        assert(exec.ReadGuestBytes(kBuf, got.data(), 4) && got == "2345");
    }
    macky::Win32Vfs::Instance().SetGameRoot("");
    macky::Win32Vfs::Instance().ClearCache();
    fs::remove_all(root);
    std::cout << "[test_x86_hybrid] OVERLAPPED hEvent, GetOverlappedResult and ReadFileEx APC OK.\n";
}

void TestImportCoverage() {
    // Two imports, one handler: the other is reported up front as missing (it would fail when called).
    const std::vector<uint8_t> code = {0x31, 0xC0, 0xC3}; // xor eax, eax; ret
    auto bytes = BuildImportPe32(code, {"GetTickCount", "FooBarSinShim"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.RegisterImportHandler("GetTickCount", [](macky::HybridCpuState&, macky::X86HybridExecutor&) { return true; });
    const auto cov = exec.CheckImportCoverage();
    assert(cov.total == 2 && cov.dlls == 1);
    assert(cov.missing.size() == 1 && cov.missing[0] == "KERNEL32.dll!FooBarSinShim");
    assert(exec.RunFromEntry().halted_cleanly); // never called: the run is unaffected
    std::cout << "[test_x86_hybrid] import coverage line OK.\n";
}

int main() {
    TestImportCoverage();
    TestD3d9CursorToHost();
    TestCursorFamily();
    TestBitStringAndMovImm16();
    TestParityFlag();
    TestMmxPacked();
    TestSse2PackedDouble();
    TestSsePackedSingle();
    for (auto p : {macky::X86HybridExecutor::ClockPolicy::kDeterministic, macky::X86HybridExecutor::ClockPolicy::kWallSync}) {
        TestQueueUserApcWakesAlertableSleep(p);
        TestSleepOnlyBlocksCaller(p);
        TestSystemTimeAdvancesWithVirtualClock(p); // Sims 2 "Creating Pets" ID generator (0x407c7d)
        TestFastHostDoesNotRunClockAhead(p);
    }
    TestFastHostDoesNotDropAudio();
    TestNativeLoopDoesNotStarveAudioThread(true);
    TestNativeLoopDoesNotStarveAudioThread(false);
    TestBusyWaitOnQpcFollowsWall();
    TestTimedWaitsPacedByWall();
    TestFullAudioFifoDoesNotFreezeOtherThreads();
    TestHostHitchCatchUpIsCapped();
    TestWindowProcedureMessages();
    TestSehCatchThroughRtlUnwind();
    TestLiftedAbandonByReturn();
    TestInterpFromLiftedDirectNativeJump();
    TestSehContinueExecution();
    TestSehUnhandled();
    TestSehNestedCxxExceptions();
    TestSehCycleGuard();
    TestFindAndCopyFiles();
    TestSaveFileMutations();
    TestReadFileDirectAndOverlapped();
    TestMapViewOfFileContent();
    TestMapViewOfFileReadsBytes();
    TestVolumeInformationAndCursorCoordinates();
    TestGuestHkcuWriteIsPersisted();
    TestUnlimitedSteps();
    TestVirtualAllocWholeWindowAndRelease();
    TestVirtualAllocNoLeakAndLargeAddressAware();
    TestHighImageAllocatesLow();
    TestLoadLibraryByName();
    TestChangeNotificationBlocksUntilStop();
    TestX87EnvironmentAndSave();
    TestD3d9QueryInterface();
    TestOverlappedEventResultAndReadFileEx();

    auto pe_bytes = BuildEncryptedStubPe32();
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));

    const fs::path cache_dir = fs::temp_directory_path() / ("macky_hybrid_cache_test_" + std::to_string(::getpid()));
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
