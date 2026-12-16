#include "macky/pe_loader.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

constexpr uint64_t kBase = 0x140000000ull;

// File layout of the synthetic image: RVA -> raw offset per section.
constexpr uint32_t kTextRva = 0x1000, kTextRaw = 0x400;
constexpr uint32_t kRdataRva = 0x2000, kRdataRaw = 0x600;
constexpr uint32_t kPdataRva = 0x3000, kPdataRaw = 0xE00;
constexpr uint32_t kDataRva = 0x4000, kDataRaw = 0x1000;

template <typename T>
void Put(std::vector<uint8_t>& buf, size_t off, T v) {
    std::memcpy(buf.data() + off, &v, sizeof(T));
}

void PutStr(std::vector<uint8_t>& buf, size_t off, const char* s) {
    std::memcpy(buf.data() + off, s, std::strlen(s) + 1);
}

size_t RdataOff(uint32_t rva) { return kRdataRaw + (rva - kRdataRva); }

/**
 * Builds a PE32+ (AMD64) image with every table the loader parses:
 * imports (by name and by ordinal), delay-imports, exports (named, ordinal
 * hole, forwarder), .pdata, TLS callbacks, and a .data section whose virtual
 * size exceeds its raw size.
 */
std::vector<uint8_t> BuildSyntheticPe64() {
    std::vector<uint8_t> f(0x1200, 0);
    Put<uint16_t>(f, 0, 0x5A4D);
    Put<uint32_t>(f, 0x3C, 0x80);
    Put<uint32_t>(f, 0x80, 0x00004550);

    const size_t fh = 0x84;
    Put<uint16_t>(f, fh + 0, 0x8664);
    Put<uint16_t>(f, fh + 2, 4);     // sections
    Put<uint16_t>(f, fh + 16, 240);  // SizeOfOptionalHeader
    Put<uint16_t>(f, fh + 18, 0x0022);

    const size_t opt = fh + 20;
    Put<uint16_t>(f, opt + 0, 0x020B);
    Put<uint32_t>(f, opt + 16, kTextRva); // entry
    Put<uint64_t>(f, opt + 24, kBase);
    Put<uint32_t>(f, opt + 32, 0x1000);
    Put<uint32_t>(f, opt + 36, 0x200);
    Put<uint32_t>(f, opt + 56, 0x5000);   // SizeOfImage
    Put<uint32_t>(f, opt + 60, 0x400);    // SizeOfHeaders
    Put<uint16_t>(f, opt + 68, 2);        // GUI
    Put<uint16_t>(f, opt + 70, 0x8160);
    Put<uint64_t>(f, opt + 72, 0x100000);
    Put<uint64_t>(f, opt + 80, 0x1000);
    Put<uint32_t>(f, opt + 108, 16);
    auto dir = [&](int i, uint32_t rva, uint32_t size) {
        Put<uint32_t>(f, opt + 112 + i * 8, rva);
        Put<uint32_t>(f, opt + 116 + i * 8, size);
    };
    dir(0, 0x2500, 0xA0);   // export
    dir(1, 0x2000, 60);     // import
    dir(3, kPdataRva, 36);  // exception
    dir(9, 0x2600, 40);     // TLS
    dir(12, 0x2180, 0x30);  // IAT
    dir(13, 0x2200, 64);    // delay import

    const size_t st = opt + 240;
    auto sec = [&](int i, const char* name, uint32_t va, uint32_t vsize, uint32_t raw, uint32_t rsize, uint32_t ch) {
        const size_t o = st + i * 40;
        std::memcpy(f.data() + o, name, std::strlen(name));
        Put<uint32_t>(f, o + 8, vsize);
        Put<uint32_t>(f, o + 12, va);
        Put<uint32_t>(f, o + 16, rsize);
        Put<uint32_t>(f, o + 20, raw);
        Put<uint32_t>(f, o + 36, ch);
    };
    sec(0, ".text", kTextRva, 0x100, kTextRaw, 0x200, 0x60000020);
    sec(1, ".rdata", kRdataRva, 0x800, kRdataRaw, 0x800, 0x40000040);
    sec(2, ".pdata", kPdataRva, 36, kPdataRaw, 0x200, 0x40000040);
    sec(3, ".data", kDataRva, 0x1000, kDataRaw, 0x200, 0xC0000040);

    f[kTextRaw] = 0xC3; // ret

    // Import descriptors: KERNEL32 (by name) and WS2_32 (by ordinal).
    auto imp_desc = [&](int i, uint32_t oft, uint32_t name, uint32_t ft) {
        const size_t o = RdataOff(0x2000 + i * 20);
        Put<uint32_t>(f, o + 0, oft);
        Put<uint32_t>(f, o + 12, name);
        Put<uint32_t>(f, o + 16, ft);
    };
    imp_desc(0, 0x2100, 0x2300, 0x2180);
    imp_desc(1, 0x2120, 0x2310, 0x21A0);
    for (uint32_t table : {0x2100u, 0x2180u}) {
        Put<uint64_t>(f, RdataOff(table + 0), 0x2400);
        Put<uint64_t>(f, RdataOff(table + 8), 0x2410);
    }
    for (uint32_t table : {0x2120u, 0x21A0u}) {
        Put<uint64_t>(f, RdataOff(table), 0x8000000000000073ull); // ordinal 115
    }
    PutStr(f, RdataOff(0x2300), "KERNEL32.dll");
    PutStr(f, RdataOff(0x2310), "WS2_32.dll");
    PutStr(f, RdataOff(0x2320), "PartyWin.dll");
    PutStr(f, RdataOff(0x2330), "synth.exe");
    Put<uint16_t>(f, RdataOff(0x2400), 0x0123);
    PutStr(f, RdataOff(0x2402), "ExitProcess");
    Put<uint16_t>(f, RdataOff(0x2410), 7);
    PutStr(f, RdataOff(0x2412), "GetTickCount");
    PutStr(f, RdataOff(0x2432), "PartyInitialize");
    PutStr(f, RdataOff(0x2452), "PartyCleanup");

    // Delay-load descriptor: PartyWin.dll, IAT in .data.
    Put<uint32_t>(f, RdataOff(0x2200 + 0), 1);       // RvaBased
    Put<uint32_t>(f, RdataOff(0x2200 + 4), 0x2320);
    Put<uint32_t>(f, RdataOff(0x2200 + 8), 0x4000);  // module handle
    Put<uint32_t>(f, RdataOff(0x2200 + 12), 0x4010); // IAT
    Put<uint32_t>(f, RdataOff(0x2200 + 16), 0x2240); // INT
    Put<uint64_t>(f, RdataOff(0x2240), 0x2430);
    Put<uint64_t>(f, RdataOff(0x2248), 0x2450);

    // Exports: ordinal 1 "Alpha" -> .text, ordinal 2 hole, ordinal 3 "Fwd" forwarder.
    Put<uint32_t>(f, RdataOff(0x2500 + 12), 0x2330);
    Put<uint32_t>(f, RdataOff(0x2500 + 16), 1);
    Put<uint32_t>(f, RdataOff(0x2500 + 20), 3);
    Put<uint32_t>(f, RdataOff(0x2500 + 24), 2);
    Put<uint32_t>(f, RdataOff(0x2500 + 28), 0x2540);
    Put<uint32_t>(f, RdataOff(0x2500 + 32), 0x2560);
    Put<uint32_t>(f, RdataOff(0x2500 + 36), 0x2570);
    Put<uint32_t>(f, RdataOff(0x2540), kTextRva);
    Put<uint32_t>(f, RdataOff(0x2548), 0x2580);
    Put<uint32_t>(f, RdataOff(0x2560), 0x25B0);
    Put<uint32_t>(f, RdataOff(0x2564), 0x25C0);
    Put<uint16_t>(f, RdataOff(0x2570), 0);
    Put<uint16_t>(f, RdataOff(0x2572), 2);
    PutStr(f, RdataOff(0x2580), "KERNEL32.ExitProcess");
    PutStr(f, RdataOff(0x25B0), "Alpha");
    PutStr(f, RdataOff(0x25C0), "Fwd");

    // TLS directory with two callbacks.
    Put<uint64_t>(f, RdataOff(0x2600 + 0), kBase + 0x4100);
    Put<uint64_t>(f, RdataOff(0x2600 + 8), kBase + 0x4108);
    Put<uint64_t>(f, RdataOff(0x2600 + 16), kBase + 0x4110);
    Put<uint64_t>(f, RdataOff(0x2600 + 24), kBase + 0x2640);
    Put<uint64_t>(f, RdataOff(0x2640), kBase + 0x1010);
    Put<uint64_t>(f, RdataOff(0x2648), kBase + 0x1020);

    // .pdata: three functions with a gap between 0x1020 and 0x1040.
    const uint32_t pdata[3][3] = {{0x1000, 0x1010, 0x2700}, {0x1010, 0x1020, 0x2708}, {0x1040, 0x1080, 0x2710}};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            Put<uint32_t>(f, kPdataRaw + i * 12 + j * 4, pdata[i][j]);
        }
    }
    return f;
}

void TestSynthetic() {
    const std::vector<uint8_t> bytes = BuildSyntheticPe64();
    macky::Pe64Image pe;
    const bool ok = pe.LoadFromBytes(bytes);
    if (!ok) {
        std::cerr << "load failed: " << pe.Error() << "\n";
    }
    assert(ok);

    // Headers.
    assert(pe.Machine() == 0x8664);
    assert(pe.ImageBase() == kBase);
    assert(pe.EntryPointRva() == kTextRva);
    assert(pe.EntryPointVa() == kBase + kTextRva);
    assert(pe.SizeOfImage() == 0x5000);
    assert(pe.SizeOfHeaders() == 0x400);
    assert(pe.Subsystem() == 2);
    assert(pe.DllCharacteristics() == 0x8160);
    assert(pe.StackReserve() == 0x100000);
    assert(pe.DataDirectory(macky::Pe64Dir::Exception).rva == kPdataRva);
    assert(pe.DataDirectory(macky::Pe64Dir::DelayImport).size == 64);

    // Sections and permissions.
    assert(pe.Sections().size() == 4);
    const auto* text = pe.FindSectionByName(".text");
    const auto* data = pe.FindSectionByName(".data");
    assert(text != nullptr && text->IsExecutable() && text->IsReadable() && !text->IsWritable() && text->ContainsCode());
    assert(data != nullptr && data->IsWritable() && !data->IsExecutable());
    assert(pe.FindSectionByRva(0x4FFF) == data);
    assert(pe.FindSectionByRva(0x5000) == nullptr);

    // RVA <-> offset and safe reads.
    uint32_t off = 0, rva = 0;
    assert(pe.RvaToOffset(0x80, off) && off == 0x80); // headers
    assert(pe.RvaToOffset(0x2010, off) && off == 0x610);
    assert(pe.OffsetToRva(0x610, rva) && rva == 0x2010);
    assert(pe.VaToOffset(kBase + 0x1000, off) && off == kTextRaw);
    assert(!pe.RvaToOffset(0x4300, off)); // .data zero-fill tail: not in the file
    assert(!pe.VaToRva(kBase - 1, rva));
    assert(!pe.VaToRva(kBase + 0x5000, rva));
    assert(pe.DataAtVa(kBase + 0x1000)[0] == 0xC3);
    assert(pe.DataAtRva(0x21FF, 2) != nullptr);
    assert(pe.DataAtRva(0x27FF, 2) == nullptr); // would cross the end of .rdata raw data
    assert(pe.DataAtRva(0x27FF, 1) != nullptr);
    assert(pe.ReadCStringAtVa(kBase + 0x2300) == "KERNEL32.dll");
    assert(pe.ReadCStringAtRva(0x2300, 4) == "KERN");
    assert(pe.ReadCStringAtRva(0x9000).empty());
    uint64_t q = 0;
    assert(pe.ReadU64AtRva(0x2100, q) && q == 0x2400);

    // Imports.
    const auto& imps = pe.Imports();
    assert(imps.size() == 3);
    assert(imps[0].dll_name == "KERNEL32.dll" && imps[0].function_name == "ExitProcess" && imps[0].hint == 0x0123);
    assert(imps[0].iat_rva == 0x2180 && imps[0].iat_va == kBase + 0x2180 && !imps[0].by_ordinal && !imps[0].delay_load);
    assert(imps[1].function_name == "GetTickCount" && imps[1].iat_rva == 0x2188);
    assert(imps[2].dll_name == "WS2_32.dll" && imps[2].by_ordinal && imps[2].ordinal == 115 && imps[2].function_name.empty());
    assert(pe.FindImportByIatVa(kBase + 0x2188) == &imps[1]);

    // Delay imports.
    const auto& dimps = pe.DelayImports();
    assert(dimps.size() == 2);
    assert(dimps[0].dll_name == "PartyWin.dll" && dimps[0].function_name == "PartyInitialize" && dimps[0].delay_load);
    assert(dimps[1].function_name == "PartyCleanup" && dimps[1].iat_rva == 0x4018);
    assert(pe.FindImportByIatVa(kBase + 0x4018) == &dimps[1]);
    assert(pe.FindImportByIatVa(kBase + 0x4020) == nullptr);

    // Exports.
    assert(pe.ExportDllName() == "synth.exe");
    const auto& exps = pe.Exports();
    assert(exps.size() == 2); // ordinal 2 is a hole
    assert(exps[0].name == "Alpha" && exps[0].ordinal == 1 && exps[0].rva == kTextRva && exps[0].forwarder.empty());
    assert(exps[1].name == "Fwd" && exps[1].ordinal == 3 && exps[1].forwarder == "KERNEL32.ExitProcess");
    assert(pe.FindExportByName("Fwd") == &exps[1]);
    assert(pe.FindExportByName("Nope") == nullptr);

    // .pdata.
    const auto& rf = pe.RuntimeFunctions();
    assert(rf.size() == 3);
    assert(pe.FindRuntimeFunction(0x1000) == &rf[0]);
    assert(pe.FindRuntimeFunction(0x100F) == &rf[0]);
    assert(pe.FindRuntimeFunction(0x1010) == &rf[1]);
    assert(pe.FindRuntimeFunction(0x107F) == &rf[2] && rf[2].unwind_info_rva == 0x2710);
    assert(pe.FindRuntimeFunction(0x0FFF) == nullptr);
    assert(pe.FindRuntimeFunction(0x1030) == nullptr); // gap
    assert(pe.FindRuntimeFunction(0x1080) == nullptr); // end is exclusive

    // TLS.
    const auto& tls = pe.Tls();
    assert(tls.present && tls.index_va == kBase + 0x4110 && tls.callbacks_va == kBase + 0x2640);
    assert(tls.callbacks.size() == 2 && tls.callbacks[0] == kBase + 0x1010 && tls.callbacks[1] == kBase + 0x1020);

    // The PE32 (x86) loader must keep rejecting PE32+ images...
    macky::PeImage pe32;
    assert(!pe32.LoadFromBytes(bytes));

    // ...and the PE32+ loader rejects PE32 and broken images with a reason.
    std::vector<uint8_t> x86 = bytes;
    Put<uint16_t>(x86, 0x84, 0x014C);
    assert(!pe.LoadFromBytes(x86) && pe.Error() == "machine is not AMD64");
    std::vector<uint8_t> magic32 = bytes;
    Put<uint16_t>(magic32, 0x84 + 20, 0x010B);
    assert(!pe.LoadFromBytes(magic32) && pe.Error() == "optional header is not PE32+");
    std::vector<uint8_t> bad_pdata = bytes;
    Put<uint32_t>(bad_pdata, 0x84 + 20 + 112 + 3 * 8 + 4, 0x10000); // .pdata size past the file
    assert(!pe.LoadFromBytes(bad_pdata) && pe.Error() == ".pdata out of bounds");
    std::vector<uint8_t> truncated(bytes.begin(), bytes.begin() + 0x100);
    assert(!pe.LoadFromBytes(truncated));
    assert(!pe.LoadFromBytes({}));
    assert(pe.Imports().empty() && pe.RuntimeFunctions().empty()); // no state left from earlier loads

    std::cout << "synthetic PE32+: 4 sections, 3 imports, 2 delay-imports, 2 exports, "
                 "3 RUNTIME_FUNCTION, 2 TLS callbacks OK\n";
}

void TestAomRetold() {
    const char* env_path = std::getenv("MACKY_AOM_EXE");
    const char* path = (env_path && *env_path) ? env_path
        : (std::filesystem::exists("/Volumes/Teban SSD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe")
            ? "/Volumes/Teban SSD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe"
            : "/Volumes/Teban SD/SteamLibrary/steamapps/common/Age of Mythology Retold/AoMRT_s.exe");
    if (!std::filesystem::exists(path)) {
        std::cout << "AoMRT_s.exe not present, skipping real-binary checks\n";
        return;
    }
    macky::Pe64Image pe;
    const bool ok = pe.LoadFromFile(path); // reads into memory; the file is never written
    if (!ok) {
        std::cerr << "AoMRT_s.exe load failed: " << pe.Error() << "\n";
    }
    assert(ok);

    std::set<std::string> dlls;
    std::set<std::string> steam;
    for (const auto& imp : pe.Imports()) {
        dlls.insert(imp.dll_name);
        if (imp.dll_name == "steam_api64.dll") {
            steam.insert(imp.function_name);
        }
    }
    std::set<std::string> delay_dlls;
    for (const auto& imp : pe.DelayImports()) {
        delay_dlls.insert(imp.dll_name);
    }

    std::cout << std::hex << "AoMRT_s.exe: base 0x" << pe.ImageBase() << ", entry 0x" << pe.EntryPointVa()
              << std::dec << ", " << pe.Sections().size() << " sections, " << pe.RuntimeFunctions().size()
              << " RUNTIME_FUNCTION, " << pe.Imports().size() << " imports / " << dlls.size() << " DLLs, "
              << pe.DelayImports().size() << " delay-imports (" << (delay_dlls.empty() ? "" : *delay_dlls.begin())
              << "), " << pe.Exports().size() << " exports, " << pe.Tls().callbacks.size() << " TLS callbacks, "
              << steam.size() << " steam_api64 imports\n";

    // Expected values for Steam buildid 26901076 (AoMRT_s.exe updated 2026-12-12, sha256
    // 7170d0307495ca2b4cf0fda2d2b624ced0b5a3f3664440e12253dcfbb5ac823a). The previous build
    // (aomretold-mac/docs/analisis.md §1, §2, §6) had 217,816 RUNTIME_FUNCTION and 1318 imports;
    // this one adds 265 RUNTIME_FUNCTION and 2 imports (same 109 DLLs).
    assert(pe.ImageBase() == 0x140000000ull);
    assert(pe.EntryPointVa() == 0x14370df80ull);
    assert(pe.Sections().size() == 6);
    assert(pe.RuntimeFunctions().size() == 218081);
    // analisis.md cites "1354 functions / 115 modules" from `rabin2 -ij` (previous build); rabin2
    // folds the delay-load table into that count (then 1318 + 36 = 1354, now 1320 + 36 = 1356) and
    // both `rabin2 -ij` and `rabin2 -l` list 110 modules (109 + PartyWin.dll), not 115.
    assert(pe.Imports().size() == 1320);
    assert(pe.Imports().size() + pe.DelayImports().size() == 1356);
    assert(dlls.size() == 109);
    assert(pe.DelayImports().size() == 36);
    assert(delay_dlls.size() == 1 && *delay_dlls.begin() == "PartyWin.dll");
    assert(pe.Exports().size() == 280);
    assert(pe.Tls().callbacks.size() == 2);

    const std::set<std::string> expected_steam = {
        "SteamInternal_SteamAPI_Init", "SteamAPI_RestartAppIfNecessary", "SteamInternal_CreateInterface",
        "SteamInternal_FindOrCreateUserInterface", "SteamInternal_ContextInit", "SteamAPI_RunCallbacks",
        "SteamAPI_RegisterCallback", "SteamAPI_UnregisterCallback", "SteamAPI_RegisterCallResult",
        "SteamAPI_UnregisterCallResult", "SteamAPI_GetHSteamUser", "SteamAPI_Shutdown",
    };
    assert(steam == expected_steam);

    // .pdata must cover the entry point (mainCRTStartup is in clear text).
    const auto* entry_fn = pe.FindRuntimeFunction(pe.EntryPointRva());
    assert(entry_fn != nullptr && entry_fn->begin_rva <= pe.EntryPointRva());
    for (uint64_t cb : pe.Tls().callbacks) {
        uint32_t rva = 0;
        assert(pe.VaToRva(cb, rva));
        const auto* sec = pe.FindSectionByRva(rva);
        assert(sec != nullptr && sec->IsExecutable());
    }
    std::cout << "AoMRT_s.exe checks OK\n";
}

} // namespace

// The executor's "[imports]" check: static imports only (delay-load binds later), handler by "dll!fn" or "fn".
void TestImportCoverage() {
    const std::vector<uint8_t> bytes = BuildSyntheticPe64();
    macky::Pe64Image pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X64HybridExecutor ex;
    assert(ex.LoadPe(pe));
    ex.RegisterImport("ExitProcess", [](macky::X64CpuState&, macky::X64HybridExecutor&) { return true; });
    auto cov = ex.CheckImportCoverage();
    assert(cov.total == 3 && cov.dlls == 2);
    assert((cov.missing == std::vector<std::string>{"kernel32.dll!GetTickCount", "ws2_32.dll!#115"}));
    ex.RegisterImport("kernel32.dll!GetTickCount", [](macky::X64CpuState&, macky::X64HybridExecutor&) { return true; });
    cov = ex.CheckImportCoverage();
    assert((cov.missing == std::vector<std::string>{"ws2_32.dll!#115"}));
    std::cout << "[pe64_loader] executor import coverage (static imports, dll!fn and fn handlers) OK\n";
}

int main() {
    TestSynthetic();
    TestImportCoverage();
    TestAomRetold();
    std::cout << "test_pe64_loader: all passed\n";
    return 0;
}
