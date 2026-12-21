// Tests for real PE32+ (x86-64) guest DLL loading in X64HybridExecutor (x64_guest_modules.cpp):
//  - mapping headers/sections, DIR64 base relocation when preferred base is already taken,
//  - export resolution by name and ordinal, DllMain(DLL_PROCESS_ATTACH) execution,
//  - lazy loading via DispatchImport from SetGuestDllDirectory.

#include "macky/prepare.hpp"
#include "macky/x64_recomp/x64_guest_dll_cache.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace macky;
namespace fs = std::filesystem;

void Put16(std::vector<uint8_t>& b, size_t off, uint16_t v) { std::memcpy(&b[off], &v, 2); }
void Put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(&b[off], &v, 4); }
void Put64(std::vector<uint8_t>& b, size_t off, uint64_t v) { std::memcpy(&b[off], &v, 8); }

// Builds a minimal valid PE32+ x64 DLL with:
//  - Preferred ImageBase = 0x180000000
//  - .text (RVA 0x1000): DllMain at 0x1000 writes 0xCAFEBABE to a relocated DIR64 global pointer;
//                        exported `AddBonus(rcx)` at 0x1040 returns rcx + *(uint32_t*)reloc_global.
//  - .rdata (RVA 0x2000): Export directory exporting `AddBonus` (ordinal 1) + 8-byte global pointer at 0x2200 -> 0x180002300.
//  - .reloc (RVA 0x3000): one DIR64 fixup for the pointer at RVA 0x2200.
std::vector<uint8_t> BuildSyntheticDll(const char* dll_name, uint32_t init_value) {
    std::vector<uint8_t> img(0x4000, 0);
    // DOS header
    img[0] = 'M'; img[1] = 'Z';
    Put32(img, 0x3C, 0x80);
    // PE signature + COFF header
    std::memcpy(&img[0x80], "PE\0\0", 4);
    Put16(img, 0x84, 0x8664); // AMD64
    Put16(img, 0x86, 3);      // 3 sections
    Put16(img, 0x94, 0xF0);   // SizeOfOptionalHeader
    Put16(img, 0x96, 0x2022); // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DLL
    // Optional header (PE32+ at 0x98)
    const size_t opt = 0x98;
    Put16(img, opt + 0x00, 0x20B);       // PE32+
    Put32(img, opt + 0x10, 0x1000);      // AddressOfEntryPoint (DllMain)
    Put64(img, opt + 0x18, 0x180000000ull); // ImageBase
    Put32(img, opt + 0x20, 0x1000);      // SectionAlignment
    Put32(img, opt + 0x24, 0x1000);      // FileAlignment
    Put32(img, opt + 0x38, 0x4000);      // SizeOfImage
    Put32(img, opt + 0x3C, 0x1000);      // SizeOfHeaders
    Put32(img, opt + 0x6C, 16);          // NumberOfRvaAndSizes
    // DataDirectory[0] = Export (RVA 0x2000, size 0x100)
    Put32(img, opt + 0x70 + 0 * 8, 0x2000);
    Put32(img, opt + 0x70 + 0 * 8 + 4, 0x100);
    // DataDirectory[5] = BaseReloc (RVA 0x3000, size 12)
    Put32(img, opt + 0x70 + 5 * 8, 0x3000);
    Put32(img, opt + 0x70 + 5 * 8 + 4, 12);

    // Section headers at 0x98 + 0xF0 = 0x188
    auto add_sect = [&](int idx, const char* name, uint32_t rva, uint32_t ch) {
        const size_t s = 0x188 + idx * 40;
        std::memcpy(&img[s], name, std::strlen(name));
        Put32(img, s + 8, 0x1000);
        Put32(img, s + 12, rva);
        Put32(img, s + 16, 0x1000);
        Put32(img, s + 20, rva);
        Put32(img, s + 36, ch);
    };
    add_sect(0, ".text", 0x1000, 0x60000020);
    add_sect(1, ".rdata", 0x2000, 0xC0000040); // writable so DllMain can store to 0x2300
    add_sect(2, ".reloc", 0x3000, 0x42000040);

    // .text @ 0x1000: DllMain(rcx=base, rdx=reason, r8=reserved)
    //   mov rax, [rip + disp_to_0x2200]  ; 48 8B 05 xx xx xx xx  (next rip = 0x1007, disp = 0x11F9)
    //   mov dword ptr [rax], init_value  ; C7 00 <imm32>
    //   mov eax, 1                       ; B8 01 00 00 00
    //   ret                              ; C3
    {
        uint8_t code[] = {0x48, 0x8B, 0x05, 0xF9, 0x11, 0x00, 0x00,
                          0xC7, 0x00, 0, 0, 0, 0,
                          0xB8, 0x01, 0x00, 0x00, 0x00,
                          0xC3};
        std::memcpy(&code[9], &init_value, 4);
        std::memcpy(&img[0x1000], code, sizeof(code));
    }
    // .text @ 0x1040: AddBonus(rcx=x)
    //   mov rax, [rip + disp_to_0x2200]  ; 48 8B 05 xx xx xx xx (next rip = 0x1047, disp = 0x11B9)
    //   mov eax, dword ptr [rax]         ; 8B 00
    //   add rax, rcx                     ; 48 01 C8
    //   ret                              ; C3
    {
        const uint8_t code[] = {0x48, 0x8B, 0x05, 0xB9, 0x11, 0x00, 0x00,
                                0x8B, 0x00,
                                0x48, 0x01, 0xC8,
                                0xC3};
        std::memcpy(&img[0x1040], code, sizeof(code));
    }

    // .text @ 0x1080 (address in the relocated pointer at 0x2208): CallThenAdd(rcx=fn, rdx=x): AddBonus(fn(x)), the second a direct call
    //   push rbx; sub rsp, 20h; mov rax, rcx; mov rcx, rdx; call rax; mov rcx, rax; call 0x1040; add rsp, 20h; pop rbx; ret
    {
        const uint8_t code[] = {0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xC8, 0x48, 0x89, 0xD1, 0xFF, 0xD0,
                                0x48, 0x89, 0xC1, 0xE8, 0xAB, 0xFF, 0xFF, 0xFF, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3};
        std::memcpy(&img[0x1080], code, sizeof(code));
    }

    // .rdata @ 0x2000: IMAGE_EXPORT_DIRECTORY
    Put32(img, 0x2000 + 12, 0x2060); // Name RVA
    Put32(img, 0x2000 + 16, 1);      // OrdinalBase
    Put32(img, 0x2000 + 20, 1);      // NumberOfFunctions
    Put32(img, 0x2000 + 24, 1);      // NumberOfNames
    Put32(img, 0x2000 + 28, 0x2030); // AddressOfFunctions
    Put32(img, 0x2000 + 32, 0x2040); // AddressOfNames
    Put32(img, 0x2000 + 36, 0x2050); // AddressOfNameOrdinals
    Put32(img, 0x2030, 0x1040);      // AddBonus RVA
    Put32(img, 0x2040, 0x2080);      // "AddBonus" RVA
    Put16(img, 0x2050, 0);           // ordinal index 0 -> ordinal 1
    std::memcpy(&img[0x2060], dll_name, std::strlen(dll_name) + 1);
    std::memcpy(&img[0x2080], "AddBonus", 9);

    // Relocated pointer at RVA 0x2200 -> VA 0x180002300 (preferred base + 0x2300)
    Put64(img, 0x2200, 0x180002300ull);

    Put64(img, 0x2208, 0x180001080ull);

    // .reloc @ 0x3000: page RVA 0x2000, block size 12, entries (DIR64=10 << 12) | 0x200 and | 0x208
    Put32(img, 0x3000, 0x2000);
    Put32(img, 0x3004, 12);
    Put16(img, 0x3008, static_cast<uint16_t>((10u << 12) | 0x200u));
    Put16(img, 0x300A, static_cast<uint16_t>((10u << 12) | 0x208u));

    return img;
}

} // namespace

int main(int argc, char** argv) {
    char tmpl[] = "/tmp/macky_x64_guest_dll_XXXXXX";
    const char* dir_c = ::mkdtemp(tmpl);
    assert(dir_c != nullptr);
    const fs::path dir(dir_c);

    // Write two synthetic PE32+ DLLs with the SAME preferred ImageBase (0x180000000) to exercise DIR64 relocation.
    const fs::path p1 = dir / "AlphaMod.dll";
    const fs::path p2 = dir / "BetaMod.dll";
    {
        const auto d1 = BuildSyntheticDll("AlphaMod.dll", 100);
        std::ofstream f1(p1, std::ios::binary);
        f1.write(reinterpret_cast<const char*>(d1.data()), static_cast<std::streamsize>(d1.size()));
        const auto d2 = BuildSyntheticDll("BetaMod.dll", 250);
        std::ofstream f2(p2, std::ios::binary);
        f2.write(reinterpret_cast<const char*>(d2.data()), static_cast<std::streamsize>(d2.size()));
    }

    X64HybridExecutor ex;
    assert(ex.Reset());
    ex.SetGuestDllDirectory(dir.string());

    // 1) Explicit LoadGuestDll: AlphaMod lands at preferred base 0x180000000, runs DllMain, writes 100.
    std::string err;
    const uint64_t b1 = ex.LoadGuestDll(p1.string(), &err, true);
    assert(b1 == 0x180000000ull && err.empty());
    const uint64_t fn1 = ex.FindGuestDllExport("alphamod.dll", "AddBonus");
    assert(fn1 == b1 + 0x1040);
    assert(ex.CallGuest(fn1, {23}) == 123 && !ex.GuestCallFailed());

    // 2) Lazy load via DispatchImport: calling trampoline "betamod.dll!AddBonus" loads BetaMod.dll,
    //    relocates it off 0x180000000 (applying DIR64 fixup!), runs DllMain (writing 250), and returns 250 + 7 = 257!
    const uint64_t tramp2 = ex.AddImportTrampoline("betamod.dll", "AddBonus");
    assert(ex.CallGuest(tramp2, {7}) == 257 && !ex.GuestCallFailed());
    const uint64_t b2 = ex.FindGuestDllBase("BetaMod.dll");
    assert(b2 != 0 && b2 != b1);
    assert(ex.FindGuestDllExport("betamod.dll", "#1") == b2 + 0x1040);
    // Repeated call through the same trampoline forwards cleanly without patching the main image's IAT.
    assert(ex.CallGuest(tramp2, {9}) == 259 && !ex.GuestCallFailed());

    // 3) kernel32 LoadLibrary / GetProcAddress / GetModuleFileName on a game DLL of the application
    //    directory (the MSVC delay-load helper path: LoadLibraryExA(name, NULL, 0) + GetProcAddress).
    {
        const fs::path p3 = dir / "GammaMod.dll";
        const auto d3 = BuildSyntheticDll("GammaMod.dll", 40);
        std::ofstream f3(p3, std::ios::binary);
        f3.write(reinterpret_cast<const char*>(d3.data()), static_cast<std::streamsize>(d3.size()));
    }
    {
        X64HybridExecutor gx;
        assert(gx.Reset());
        constexpr uint64_t kCode = 0x10000000ull, kData = 0x10010000ull;
        assert(gx.MapRegion(kCode, 0x1000, "code"));
        assert(gx.MapRegion(kData, 0x1000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(gx);
        gx.SetGuestDllDirectory(dir.string());
        const uint8_t ret = 0xC3;
        assert(gx.WriteMem(kCode, &ret, 1));
        assert(gx.Run(kCode, 0).reason == X64StopReason::Returned);
        auto put = [&gx](uint64_t va, const char* s) { gx.WriteMem(va, s, std::strlen(s) + 1); return va; };
        auto call = [&gx](const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
            const uint64_t r = gx.CallGuest(gx.AddImportTrampoline(dll, fn), args);
            assert(!gx.GuestCallFailed());
            return r;
        };
        auto last_error = [&]() { return static_cast<uint32_t>(call("kernel32.dll", "GetLastError", {})); };
        const uint64_t name = put(kData, "GAMMAMOD.DLL");
        // LOAD_LIBRARY_AS_DATAFILE never maps code: a module that is not loaded is not found.
        assert(call("kernel32.dll", "LoadLibraryExA", {name, 0, 2}) == 0 && last_error() == 126);
        assert(gx.FindGuestDllBase("gammamod.dll") == 0);
        const uint64_t h = call("kernel32.dll", "LoadLibraryExA", {name, 0, 0});
        assert(h != 0 && h == gx.FindGuestDllBase("gammamod.dll"));
        assert(call("kernel32.dll", "LoadLibraryA", {name}) == h);            // second load: same module
        assert(call("kernel32.dll", "GetModuleHandleA", {name}) == h);
        const uint64_t fn = call("kernel32.dll", "GetProcAddress", {h, put(kData + 0x40, "AddBonus")});
        assert(fn == h + 0x1040);
        assert(gx.CallGuest(fn, {2}) == 42 && !gx.GuestCallFailed());        // DllMain ran (wrote 40)
        assert(call("kernel32.dll", "GetProcAddress", {h, 1}) == fn);           // by ordinal
        assert(call("kernel32.dll", "GetProcAddress", {h, put(kData + 0x60, "Nope")}) == 0 && last_error() == 127);
        const uint64_t buf = kData + 0x100;
        const uint64_t n = call("kernel32.dll", "GetModuleFileNameA", {h, buf, 260});
        assert(gx.ReadCString(buf) == "C:\\Game\\GammaMod.dll" && n == std::strlen("C:\\Game\\GammaMod.dll"));
        // A DLL that is not in the application directory: NULL + ERROR_MOD_NOT_FOUND (what the delay-load helper raises on).
        assert(call("kernel32.dll", "LoadLibraryA", {put(kData + 0x80, "Absent.dll")}) == 0 && last_error() == 126);
    }

    // 4) Static TLS: each DLL gets a slot of its own (never slot 0, the main image's) and every thread its own copy.
    {
        auto with_tls = [&](const char* name, uint32_t value) {
            auto d = BuildSyntheticDll(name, 1);
            Put32(d, 0x98 + 0x70 + 9 * 8, 0x2400); // DataDirectory[9]: IMAGE_TLS_DIRECTORY64
            Put32(d, 0x98 + 0x70 + 9 * 8 + 4, 40);
            Put64(d, 0x2400, 0x180002480ull);      // StartAddressOfRawData
            Put64(d, 0x2408, 0x180002488ull);      // EndAddressOfRawData
            Put64(d, 0x2410, 0x180002490ull);      // AddressOfIndex
            Put32(d, 0x2420, 8);                   // SizeOfZeroFill
            Put32(d, 0x2480, value);
            const fs::path p = dir / name;
            std::ofstream f(p, std::ios::binary);
            f.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
            return p.string();
        };
        X64HybridExecutor tx;
        assert(tx.Reset());
        std::string e2;
        const uint64_t a = tx.LoadGuestDll(with_tls("TlsA.dll", 111), &e2, false), b = tx.LoadGuestDll(with_tls("TlsB.dll", 222), &e2, false);
        assert(a && b);
        uint32_t ia = 0, ib = 0;
        assert(tx.ReadU32(a + 0x2490, ia) && tx.ReadU32(b + 0x2490, ib) && ia == 1 && ib == 2);
        auto block = [&](uint64_t teb, uint32_t i) {
            uint64_t arr = 0, v = 0;
            assert(tx.ReadU64(teb + 0x58, arr) && tx.ReadU64(arr + 8ull * i, v));
            return v;
        };
        auto value = [&](uint64_t va) { uint32_t v = 0; assert(tx.ReadU32(va, v)); return v; };
        const uint64_t main_teb = X64HybridExecutor::kTebVa;
        assert(block(main_teb, 0) == 0 && value(block(main_teb, ia)) == 111 && value(block(main_teb, ib)) == 222);
        X64HybridExecutor::ThreadOptions suspended;
        suspended.suspended = true;
        const X64Thread* t = tx.CreateGuestThread(a + 0x1040, 0, suspended);
        assert(t && block(t->teb, ia) != block(main_teb, ia) && value(block(t->teb, ia)) == 111 && value(block(t->teb, ib)) == 222);
        assert(value(block(t->teb, ib) + 8) == 0); // the zero fill
    }

    // 5) Native modules of guest DLLs: macky_recomp builds each for a base of its own (both prefer 0x180000000), the loader
    //    maps the DLL there, and calls between two modules and back into the first stay native.
    if (argc < 2 || std::system("xcrun --find clang++ > /dev/null 2>&1") != 0) {
        std::puts("[test_x64_guest_modules] no macky_recomp or no clang++: native modules skipped");
    } else {
        const std::string cache = (dir / "cache").string();
        auto build = [&](const fs::path& dll) {
            return std::system(("'" + std::string(argv[1]) + "' '" + dll.string() + "' --dll-cache '" + cache + "' --jobs 2 > /dev/null").c_str());
        };
        assert(build(p1) == 0 && build(p2) == 0);
        const std::string sha1 = prepare::Sha256FileHex(p1.string()), sha2 = prepare::Sha256FileHex(p2.string());
        assert(fs::exists(X64GuestDllModulePath(cache, p1.string(), sha1)) && X64GuestDllModuleBase(sha1) != X64GuestDllModuleBase(sha2));
        auto calls = [&](X64HybridExecutor& nx, uint64_t& a, uint64_t& b) {
            std::string e;
            assert((a = nx.LoadGuestDll(p1.string(), &e, true)) && (b = nx.LoadGuestDll(p2.string(), &e, true)));
            assert(nx.CallGuest(a + 0x1080, {b + 0x1040, 7}) == 7 + 250 + 100 && !nx.GuestCallFailed());
            assert(nx.CallGuest(b + 0x1080, {a + 0x1040, 1}) == 1 + 100 + 250 && !nx.GuestCallFailed());
        };
        uint64_t a = 0, b = 0;
        X64HybridExecutor slow, fast, taken;
        assert(slow.Reset() && fast.Reset() && taken.Reset());
        slow.SetGuestDllModuleDirectory("");
        calls(slow, a, b);
        assert(!slow.HasNativeModule());
        fast.SetGuestDllModuleDirectory(cache);
        calls(fast, a, b);
        assert(a == X64GuestDllModuleBase(sha1) && b == X64GuestDllModuleBase(sha2));
        const auto ns = fast.GetNativeStats();
        assert(ns.disabled == 0 && ns.verified == 6 && ns.native_steps == slow.StepsExecuted() && fast.StepsExecuted() == slow.StepsExecuted());
        // Its range is taken: the DLL loads elsewhere, interpreted.
        taken.SetGuestDllModuleDirectory(cache);
        assert(taken.MapRegion(X64GuestDllModuleBase(sha1) + 0x1000, 0x1000, "taken"));
        calls(taken, a, b);
        assert(a != X64GuestDllModuleBase(sha1) && b == X64GuestDllModuleBase(sha2) && taken.GetNativeStats().native_steps > 0);
        // Another DLL under the name of a cached one (a game update) has no module.
        std::ofstream(p1, std::ios::binary | std::ios::app) << 'x';
        X64HybridExecutor other;
        assert(other.Reset());
        other.SetGuestDllModuleDirectory(cache);
        std::string e;
        assert(other.LoadGuestDll(p1.string(), &e, true) == 0x180000000ull && !other.HasNativeModule());
    }

    fs::remove_all(dir);
    std::puts("[test_x64_guest_modules] PE32+ LoadGuestDll, DIR64 relocation, DllMain, and lazy DispatchImport OK");
    return 0;
}
