#include "macky/pe_loader.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/x86_lifter.hpp"
#include "macky/x86_static_discovery.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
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
 * Builds a minimal valid PE32 (x86) executable in memory:
 * - ImageBase = 0x00400000
 * - .text  RVA 0x1000 (offset 0x200)
 * - .rdata RVA 0x2000 (offset 0x400): holds "C:\\data\\hello.txt\0" at VA 0x00402000
 * - .idata RVA 0x3000 (offset 0x600): imports KERNEL32.dll!CreateFileA, ReadFile, CloseHandle
 *   IAT at VA 0x00403060, 0x00403064, 0x00403068
 */
std::vector<uint8_t> BuildSyntheticPe32() {
    std::vector<uint8_t> pe(0x800, 0);

    // DOS header
    WriteU16(pe, 0x00, 0x5A4Du); // "MZ"
    WriteU32(pe, 0x3C, 0x80u);   // e_lfanew

    // PE signature + COFF header at 0x80
    WriteU32(pe, 0x80, 0x00004550u); // "PE\0\0"
    WriteU16(pe, 0x84, 0x014Cu);     // i386
    WriteU16(pe, 0x86, 3u);          // 3 sections
    WriteU16(pe, 0x94, 0xE0u);       // SizeOfOptionalHeader (224)

    // Optional Header at 0x98
    WriteU16(pe, 0x98, 0x010Bu);     // PE32
    WriteU32(pe, 0x98 + 16, 0x1000u);     // AddressOfEntryPoint
    WriteU32(pe, 0x98 + 28, 0x00400000u); // ImageBase
    WriteU32(pe, 0x98 + 56, 0x4000u);     // SizeOfImage
    WriteU32(pe, 0x98 + 92, 16u);         // NumberOfRvaAndSizes
    // Import Directory (index 1 at opt + 96 + 8)
    WriteU32(pe, 0x98 + 104, 0x3000u);
    WriteU32(pe, 0x98 + 108, 40u);

    // Section Headers at 0x178
    auto write_sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t chars) {
        size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, vsize);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, rsize);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x200, 0x1000, 0x200, 0x200, 0x60000020u);
    write_sec(1, ".rdata", 0x200, 0x2000, 0x200, 0x400, 0x40000040u);
    write_sec(2, ".idata", 0x200, 0x3000, 0x200, 0x600, 0xC0000040u);

    // .rdata (offset 0x400, VA 0x00402000): path string
    const char path_str[] = "C:\\data\\hello.txt";
    std::memcpy(pe.data() + 0x400, path_str, sizeof(path_str));

    // .idata (offset 0x600, RVA 0x3000)
    // Import Descriptor 0 at RVA 0x3000 (offset 0x600)
    WriteU32(pe, 0x600 + 0, 0x3040u);  // OriginalFirstThunk
    WriteU32(pe, 0x600 + 12, 0x3080u); // Name RVA ("KERNEL32.dll")
    WriteU32(pe, 0x600 + 16, 0x3060u); // FirstThunk (IAT)

    // ILT at offset 0x640 (RVA 0x3040) & IAT at offset 0x660 (RVA 0x3060)
    WriteU32(pe, 0x640, 0x3090u);
    WriteU32(pe, 0x644, 0x30A0u);
    WriteU32(pe, 0x648, 0x30B0u);
    WriteU32(pe, 0x660, 0x3090u);
    WriteU32(pe, 0x664, 0x30A0u);
    WriteU32(pe, 0x668, 0x30B0u);

    const char dll[] = "KERNEL32.dll";
    std::memcpy(pe.data() + 0x680, dll, sizeof(dll));

    // Hint/Name entries at RVA 0x3090 (0x690), 0x30A0 (0x6A0), 0x30B0 (0x6B0)
    std::memcpy(pe.data() + 0x692, "CreateFileA", 12);
    std::memcpy(pe.data() + 0x6A2, "ReadFile", 9);
    std::memcpy(pe.data() + 0x6B2, "CloseHandle", 12);

    // .text (offset 0x200, VA 0x00401000)
    // Guest memory layout:
    //   0x00402000: "C:\\data\\hello.txt"
    //   0x00001000: read buffer (64 bytes)
    //   0x00001080: bytes_read DWORD
    std::vector<uint8_t> code;
    // CreateFileA("C:\\data\\hello.txt", GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0)
    // stdcall: push args right-to-left
    PushU8(code, 0x6A); PushU8(code, 0x00);              // push 0 (hTemplateFile)
    PushU8(code, 0x68); PushU32(code, 0x80u);            // push FILE_ATTRIBUTE_NORMAL
    PushU8(code, 0x6A); PushU8(code, 0x03);              // push OPEN_EXISTING
    PushU8(code, 0x6A); PushU8(code, 0x00);              // push NULL (lpSecurityAttributes)
    PushU8(code, 0x6A); PushU8(code, 0x01);              // push FILE_SHARE_READ
    PushU8(code, 0x68); PushU32(code, 0x80000000u);      // push GENERIC_READ
    PushU8(code, 0x68); PushU32(code, 0x00402000u);      // push "C:\\data\\hello.txt"
    PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, 0x00403060u); // call [CreateFileA]
    PushU8(code, 0x89); PushU8(code, 0xC6);              // mov esi, eax (save handle)

    // ReadFile(esi, 0x1000, 64, 0x1080, 0)
    PushU8(code, 0x6A); PushU8(code, 0x00);              // push NULL (lpOverlapped)
    PushU8(code, 0x68); PushU32(code, 0x00001080u);      // push &bytes_read
    PushU8(code, 0x6A); PushU8(code, 64);                // push 64
    PushU8(code, 0x68); PushU32(code, 0x00001000u);      // push buffer
    PushU8(code, 0x56);                                  // push esi (handle)
    PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, 0x00403064u); // call [ReadFile]

    // CloseHandle(esi)
    PushU8(code, 0x56);                                  // push esi
    PushU8(code, 0xFF); PushU8(code, 0x15); PushU32(code, 0x00403068u); // call [CloseHandle]

    // mov eax, 0 (or return 1 from CloseHandle in eax)
    PushU8(code, 0xC3);                                  // ret

    assert(code.size() <= 0x200);
    std::memcpy(pe.data() + 0x200, code.data(), code.size());
    return pe;
}

/**
 * Builds a synthetic PE32 (x86) executable testing CFG discovery (call rel32,
 * cmp + jne loop, test + jne) and x87 FPU stack operations (fld [esp+4],
 * fld1, fadd, faddp, fmulp, fsubp, fstp [esp+4]).
 * Computes: ((2.0f + 4 * 1.0f) * 2.0f) - 1.0f = 11.0f (0x41300000).
 */
std::vector<uint8_t> BuildCfgX87Pe32() {
    std::vector<uint8_t> pe(0x400, 0);

    WriteU16(pe, 0x00, 0x5A4Du); // "MZ"
    WriteU32(pe, 0x3C, 0x80u);   // e_lfanew
    WriteU32(pe, 0x80, 0x00004550u); // "PE\0\0"
    WriteU16(pe, 0x84, 0x014Cu);     // i386
    WriteU16(pe, 0x86, 1u);          // 1 section
    WriteU16(pe, 0x94, 0xE0u);       // SizeOfOptionalHeader

    WriteU16(pe, 0x98, 0x010Bu);          // PE32
    WriteU32(pe, 0x98 + 16, 0x1000u);     // AddressOfEntryPoint
    WriteU32(pe, 0x98 + 28, 0x00400000u); // ImageBase
    WriteU32(pe, 0x98 + 56, 0x2000u);     // SizeOfImage
    WriteU32(pe, 0x98 + 92, 16u);         // NumberOfRvaAndSizes

    const char sec_name[] = ".text";
    std::memcpy(pe.data() + 0x178, sec_name, sizeof(sec_name));
    WriteU32(pe, 0x178 + 8, 0x200u);
    WriteU32(pe, 0x178 + 12, 0x1000u);
    WriteU32(pe, 0x178 + 16, 0x200u);
    WriteU32(pe, 0x178 + 20, 0x200u);
    WriteU32(pe, 0x178 + 36, 0x60000020u);

    std::vector<uint8_t> text(0x200, 0x90);

    // Entry at offset 0x00 (VA 0x00401000)
    size_t p = 0;
    text[p++] = 0x68; // push 0x40000000 (2.0f)
    std::memcpy(text.data() + p, "\x00\x00\x00\x40", 4); p += 4;
    text[p++] = 0xB9; // mov ecx, 4
    std::memcpy(text.data() + p, "\x04\x00\x00\x00", 4); p += 4;
    text[p++] = 0xE8; // call 0x00401040 (rel32 = 0x40 - 0x0F = 0x31)
    std::memcpy(text.data() + p, "\x31\x00\x00\x00", 4); p += 4;
    text[p++] = 0x58; // pop eax
    text[p++] = 0x85; text[p++] = 0xC0; // test eax, eax
    text[p++] = 0x75; text[p++] = 0x02; // jne +2
    text[p++] = 0x31; text[p++] = 0xC0; // xor eax, eax
    text[p++] = 0xC3; // ret

    // Helper at offset 0x40 (VA 0x00401040)
    size_t h = 0x40;
    text[h++] = 0xD9; text[h++] = 0x44; text[h++] = 0x24; text[h++] = 0x04; // fld dword [esp+4]
    // loop_start at 0x44:
    text[h++] = 0xD9; text[h++] = 0xE8;             // fld1
    text[h++] = 0xDE; text[h++] = 0xC1;             // faddp st(1), st(0)
    text[h++] = 0x83; text[h++] = 0xE9; text[h++] = 0x01; // sub ecx, 1
    text[h++] = 0x83; text[h++] = 0xF9; text[h++] = 0x00; // cmp ecx, 0
    text[h++] = 0x75; text[h++] = 0xF4;             // jne loop_start (0x44 - 0x50 = -12)
    text[h++] = 0xD9; text[h++] = 0xE8;             // fld1
    text[h++] = 0xD8; text[h++] = 0xC0;             // fadd st(0), st(0) (2.0)
    text[h++] = 0xDE; text[h++] = 0xC9;             // fmulp st(1), st(0)
    text[h++] = 0xD9; text[h++] = 0xE8;             // fld1
    text[h++] = 0xDE; text[h++] = 0xE9;             // fsubp st(1), st(0)
    text[h++] = 0xD9; text[h++] = 0x5C; text[h++] = 0x24; text[h++] = 0x04; // fstp dword [esp+4]
    text[h++] = 0xC3;                               // ret

    std::memcpy(pe.data() + 0x200, text.data(), text.size());
    return pe;
}

constexpr uint32_t kBase = 0x00400000u;
constexpr uint32_t kText = 0x00401000u;
constexpr uint32_t kIat = 0x00403060u; // IAT slot of import i: kIat + 4 * i

/**
 * Generic PE32: .text at VA 0x00401000 (0x600 bytes, rest filled with int3) and, when imports are
 * given, .idata at RVA 0x3000 with KERNEL32.dll imports (same layout as BuildSyntheticPe32).
 */
std::vector<uint8_t> BuildPe32(const std::vector<uint8_t>& text, const std::vector<std::string>& imports = {}) {
    assert(text.size() <= 0x600 && imports.size() <= 7);
    std::vector<uint8_t> pe(0xA00, 0);
    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, imports.empty() ? 1u : 2u);
    WriteU16(pe, 0x94, 0xE0u);
    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x1000u);
    WriteU32(pe, 0x98 + 28, kBase);
    WriteU32(pe, 0x98 + 56, 0x4000u);
    WriteU32(pe, 0x98 + 92, 16u);
    auto write_sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t chars) {
        const size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, vsize);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, rsize);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x600, 0x1000, 0x600, 0x200, 0x60000020u);
    std::memset(pe.data() + 0x200, 0xCC, 0x600);
    std::memcpy(pe.data() + 0x200, text.data(), text.size());
    if (!imports.empty()) {
        write_sec(1, ".idata", 0x200, 0x3000, 0x200, 0x800, 0xC0000040u);
        WriteU32(pe, 0x98 + 104, 0x3000u);
        WriteU32(pe, 0x98 + 108, 40u);
        WriteU32(pe, 0x800 + 0, 0x3040u);
        WriteU32(pe, 0x800 + 12, 0x3080u);
        WriteU32(pe, 0x800 + 16, 0x3060u);
        for (size_t i = 0; i < imports.size(); ++i) {
            const uint32_t hint_rva = 0x3090u + static_cast<uint32_t>(i) * 0x20u; // hint + name up to 29 chars
            WriteU32(pe, 0x840 + i * 4, hint_rva);
            WriteU32(pe, 0x860 + i * 4, hint_rva);
            assert(imports[i].size() < 30);
            std::memcpy(pe.data() + 0x800 + (hint_rva - 0x3000u) + 2, imports[i].c_str(), imports[i].size() + 1);
        }
        std::memcpy(pe.data() + 0x880, "KERNEL32.dll", 13);
    }
    return pe;
}

/** Tiny assembler buffer: bytes placed at explicit VAs inside .text. */
struct Asm {
    std::vector<uint8_t> b;
    uint32_t at = kText;
    void Org(uint32_t va) {
        assert(va >= kText);
        if (b.size() < va - kText) b.resize(va - kText, 0xCC);
        at = va;
    }
    void Put(std::initializer_list<int> bytes) {
        for (int v : bytes) {
            const size_t off = at - kText;
            if (b.size() <= off) b.resize(off + 1, 0xCC);
            b[off] = static_cast<uint8_t>(v);
            ++at;
        }
    }
    void U32(uint32_t v) { Put({int(v & 0xFF), int((v >> 8) & 0xFF), int((v >> 16) & 0xFF), int(v >> 24)}); }
    void Call(uint32_t target) { Put({0xE8}); U32(target - (at + 4)); }
};

/** Writes `source` + `harness` to dir/name.cpp, compiles it warning-free with clang++ and runs it. */
bool CompileAndRun(const fs::path& dir, const std::string& name, const std::string& source, const std::string& harness,
                   bool with_vfs = false) {
    const fs::path cpp = dir / (name + ".cpp");
    {
        std::ofstream out(cpp);
        out << source << "\n" << harness;
    }
    const fs::path bin = dir / (name + "_bin");
    std::string cmd = "clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I\"" + std::string(MACKY_SOURCE_DIR) + "/include\" \"" + cpp.string() + "\" ";
    if (with_vfs) cmd += "\"" + std::string(MACKY_SOURCE_DIR) + "/src/win32_shims/win32_vfs.cpp\" ";
    cmd += "-o \"" + bin.string() + "\" && \"" + bin.string() + "\"";
    const int rc = std::system(cmd.c_str());
    if (rc != 0) std::cerr << "[test_x86_recomp] " << name << " failed (rc=" << rc << "), source kept at " << cpp << "\n";
    return rc == 0;
}

void MarkRange(macky::CoverageMap& cov, uint32_t from, uint32_t to) {
    for (uint32_t va = from; va < to; ++va) cov.MarkExecuted(va);
}

void TestCoverageMap(const fs::path& dir) {
    macky::CoverageMap cov;
    assert(!cov.HasExecBits());
    cov.Reset(kBase, 0x4000u);
    assert(cov.HasExecBits() && cov.ExecutedInstructionCount() == 0);
    cov.MarkExecuted(kText);
    cov.MarkExecuted(kText + 7);
    cov.MarkExecuted(kText + 7);       // idempotent
    cov.MarkExecuted(kBase + 0x4000u); // past SizeOfImage: ignored
    cov.MarkExecuted(kBase - 1u);      // below ImageBase: ignored
    assert(cov.IsExecuted(kText) && cov.IsExecuted(kText + 7) && !cov.IsExecuted(kText + 1));
    assert(!cov.IsExecuted(kBase + 0x4000u));
    assert(cov.ExecutedInstructionCount() == 2);

    std::string err;
    assert(!cov.SetExecBits(std::vector<uint8_t>(10, 0), kBase, 0x4000u, &err));
    assert(err.find("expected 2048") != std::string::npos);
    assert(cov.IsExecuted(kText)); // a rejected exec.bin leaves the map untouched

    const std::string edges =
        "call 401000 401040\n"
        "icall 401010 401080\n"
        "icall 401010 401090\n"
        "icall 401010 401080\n" // duplicate
        "ijmp 401020 4010a0\r\n"
        "bogus 1 2\n"
        "\n"
        "ret 401050 0x40100f\n"
        "br 401060 401070\n";
    assert(cov.ParseEdges(edges, &err));
    assert(cov.Edges().size() == 6);
    assert(cov.SkippedEdgeLines() == 1);
    assert((cov.IndirectTargets(0x401010u) == std::vector<uint32_t>{0x401080u, 0x401090u}));
    assert((cov.IndirectTargets(0x401020u) == std::vector<uint32_t>{0x4010A0u}));
    assert(cov.IndirectTargets(0x401000u).empty()); // direct calls are not indirect sites
    assert((cov.CalledFunctions() == std::set<uint32_t>{0x401040u, 0x401080u, 0x401090u}));
    cov.AddEdge(macky::CoverageEdgeKind::IndirectJump, 0x401020u, 0x4010B0u);
    cov.AddEdge(macky::CoverageEdgeKind::IndirectJump, 0x401020u, 0x4010B0u); // dedup
    assert(cov.Edges().size() == 7);
    assert((cov.IndirectTargets(0x401020u) == std::vector<uint32_t>{0x4010A0u, 0x4010B0u}));
    assert(!cov.ParseEdges("call zz 401000\n", &err));
    assert(err.find("line 1") != std::string::npos);
    assert(cov.Edges().size() == 7); // malformed text applies nothing

    // Recorder files on disk (exec.bin + edges.txt), as MACKY_COVERAGE writes them.
    const fs::path cdir = dir / "coverage";
    fs::create_directories(cdir);
    {
        std::vector<uint8_t> bits(0x800, 0);
        bits[0x1000 >> 3] = 0x05; // kText and kText + 2
        std::ofstream b(cdir / "exec.bin", std::ios::binary);
        b.write(reinterpret_cast<const char*>(bits.data()), static_cast<std::streamsize>(bits.size()));
        std::ofstream e(cdir / "edges.txt");
        e << "icall 401002 401040\nret 401040 401004\n";
    }
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32({0xC3})));
    macky::CoverageMap loaded;
    assert(loaded.LoadFromDirectory(cdir.string(), pe, &err));
    assert(loaded.ImageBase() == kBase && loaded.SizeOfImage() == 0x4000u);
    assert(loaded.ExecutedInstructionCount() == 2 && loaded.IsExecuted(kText + 2));
    assert(loaded.Edges().size() == 2);
    assert((loaded.IndirectTargets(0x401002u) == std::vector<uint32_t>{0x401040u}));
    fs::remove(cdir / "edges.txt"); // edges.txt is optional
    assert(loaded.LoadFromDirectory(cdir.string(), pe, &err) && loaded.Edges().empty());
    assert(!loaded.LoadFromDirectory((dir / "missing").string(), pe, &err));
    assert(err.find("exec.bin") != std::string::npos);
    assert(loaded.ExecutedInstructionCount() == 2); // failed load keeps the previous contents
    std::cout << "[test_x86_recomp] CoverageMap OK\n";
}

void TestBuildCfg() {
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildCfgX87Pe32()));
    macky::X86StaticLifter lifter;

    // Static walk only.
    macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, {pe.EntryPointVa()});
    assert(cfg.success && cfg.error.empty());
    assert(cfg.root_va == 0x00401000u);
    assert(cfg.functions.size() == 2);
    const auto& entry = cfg.functions.at(0x00401000u);
    assert(entry.covered && entry.fallback_blocks == 0);
    assert((entry.direct_callees == std::set<uint32_t>{0x00401040u}));
    assert(entry.blocks.size() == 3);
    const auto& b0 = entry.blocks.at(0x00401000u);
    assert(b0.end == macky::X86BlockEnd::CondJump && b0.end_va == 0x00401014u && b0.instruction_count == 6);
    assert((b0.successors == std::vector<uint32_t>{0x00401016u, 0x00401014u}));
    assert(entry.blocks.at(0x00401014u).end == macky::X86BlockEnd::FallThrough);
    assert(entry.blocks.at(0x00401016u).end == macky::X86BlockEnd::Return);
    const auto& helper = cfg.functions.at(0x00401040u);
    assert(helper.blocks.size() == 3);
    assert(helper.blocks.at(0x00401040u).end == macky::X86BlockEnd::FallThrough);
    assert(helper.blocks.at(0x00401044u).end == macky::X86BlockEnd::CondJump);
    assert(helper.blocks.at(0x00401050u).end == macky::X86BlockEnd::Return);
    assert(helper.instruction_count == 13);

    // Coverage: the xor at 0x401014 never ran and the helper was never entered.
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, 0x00401000u, 0x00401014u);
    cov.MarkExecuted(0x00401016u);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    cfg = lifter.BuildCfg(pe, {pe.EntryPointVa()}, opts);
    assert(cfg.success);
    const auto& e2 = cfg.functions.at(0x00401000u);
    assert(e2.blocks.size() == 3 && e2.fallback_blocks == 1);
    const auto& stub = e2.blocks.at(0x00401014u);
    assert(stub.end == macky::X86BlockEnd::Fallback && stub.end_va == stub.start_va);
    assert(stub.fallback_reason == macky::X86FallbackReason::Uncovered && !stub.covered);
    const auto& h2 = cfg.functions.at(0x00401040u);
    assert(!h2.covered && h2.blocks.size() == 1 && h2.instruction_count == 0);
    assert(h2.blocks.at(0x00401040u).fallback_reason == macky::X86FallbackReason::Uncovered);

    // A root outside every executable section becomes a stub, not an error.
    cfg = lifter.BuildCfg(pe, {0x00500000u});
    assert(cfg.success && cfg.functions.at(0x00500000u).blocks.at(0x00500000u).fallback_reason == macky::X86FallbackReason::OutsideImage);
    assert(!lifter.BuildCfg(pe, {}).success);
    std::cout << "[test_x86_recomp] BuildCfg OK\n";
}

/**
 * Entry: icall through eax (observed -> 0x401040), direct call into a function that hits an
 * unsupported opcode (aaa at 0x401065 -> interpreter), a jg to code that never ran (stub) and a
 * jmp ecx (observed -> 0x401080, a local block). Expected result: ((7 + (5 + 100)) * 3) = 336.
 */
std::vector<uint8_t> BuildDispatchText() {
    Asm a;
    a.Put({0xB8}); a.U32(0x00401040u);       // 401000 mov eax, 0x401040
    a.Put({0xFF, 0xD0});                     // 401005 call eax
    a.Put({0x89, 0xC3});                     // 401007 mov ebx, eax
    a.Call(0x00401060u);                     // 401009 call f2
    a.Put({0x01, 0xD8});                     // 40100E add eax, ebx
    a.Put({0x3D}); a.U32(0x1000u);           // 401010 cmp eax, 0x1000
    a.Put({0x7F, 0x07});                     // 401015 jg 0x40101E
    a.Put({0xB9}); a.U32(0x00401080u);       // 401017 mov ecx, 0x401080
    a.Put({0xFF, 0xE1});                     // 40101C jmp ecx
    a.Put({0xB8}); a.U32(1u);                // 40101E mov eax, 1 (never ran)
    a.Put({0xC3});                           // 401023 ret
    a.Org(0x00401040u);
    a.Put({0xB8}); a.U32(7u); a.Put({0xC3}); // f1: mov eax, 7; ret
    a.Org(0x00401060u);
    a.Put({0xB8}); a.U32(5u);                // f2: mov eax, 5
    a.Put({0x37, 0xC3});                     // 401065 aaa; ret
    a.Org(0x00401080u);
    a.Put({0x6B, 0xC0, 0x03, 0xC3});         // imul eax, eax, 3; ret
    return a.b;
}

void TestDispatchAndFallback(const fs::path& dir) {
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(BuildDispatchText())));
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, 0x00401000u, 0x0040101Eu);
    MarkRange(cov, 0x00401040u, 0x00401046u);
    MarkRange(cov, 0x00401060u, 0x00401067u);
    MarkRange(cov, 0x00401080u, 0x00401084u);
    assert(cov.ParseEdges("icall 401005 401040\ncall 401009 401060\nijmp 40101c 401080\nret 401045 401007\n"));

    macky::LiftOptions opts;
    opts.coverage = &cov;
    macky::X86StaticLifter lifter;

    macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, {pe.EntryPointVa()}, opts);
    assert(cfg.success);
    assert(cfg.functions.size() == 3); // entry, icall target (from coverage), direct callee
    const auto& entry = cfg.functions.at(0x00401000u);
    assert((entry.indirect_call_sites == std::set<uint32_t>{0x00401005u}));
    assert((entry.indirect_jump_sites == std::set<uint32_t>{0x0040101Cu}));
    assert(entry.blocks.at(0x00401017u).end == macky::X86BlockEnd::IndirectJump);
    assert((entry.blocks.at(0x00401017u).successors == std::vector<uint32_t>{0x00401080u}));
    assert(entry.blocks.at(0x0040101Eu).fallback_reason == macky::X86FallbackReason::Uncovered);
    assert(entry.blocks.at(0x00401080u).end == macky::X86BlockEnd::Return);
    const auto& f2 = cfg.functions.at(0x00401060u);
    assert(f2.blocks.at(0x00401060u).end == macky::X86BlockEnd::FallThrough);
    assert(f2.blocks.at(0x00401065u).fallback_reason == macky::X86FallbackReason::Unsupported);
    assert(cfg.unsupported_opcodes.at("37") == 1);

    macky::LiftResult lifted = lifter.LiftProgram(pe, "recompiled_dispatch", opts);
    assert(lifted.success);
    assert(lifted.functions_lifted == 3);
    assert(lifted.fallback_stubs == 2);
    assert(lifted.indirect_dispatch_sites == 2);
    assert(lifted.unsupported_opcodes.at("37") == 1);
    const std::string& src = lifted.cpp_source;
    assert(src.find("s.interp(s, 0x00401065u, frame_esp);") != std::string::npos);
    assert(src.find("s.interp(s, 0x0040101eu, frame_esp);") != std::string::npos);
    assert(src.find("case 0x00401040u: sub_00401040(s); break;") != std::string::npos);
    assert(src.find("case 0x00401080u: goto label_0x00401080;") != std::string::npos);
    assert(src.find("win32_vfs.hpp") == std::string::npos);

    const std::string harness = R"(
#include <cassert>
#include <vector>
static int g_interp_calls = 0;
static uint32_t g_interp_eip = 0;
// Stands in for the hybrid interpreter running `aaa; ret` at 0x401065 (eax 5 -> 105 here).
static void FakeInterp(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp) {
    ++g_interp_calls;
    g_interp_eip = eip;
    s.eax += 100u;
    s.esp = frame_esp;
    s.eip = s.pop32();
}
int main() {
    std::vector<uint8_t> mem(0x00500000u, 0);
    macky_lifted::X86State s;
    s.guest_mem = mem.data();
    s.esp = 0x00100000u;
    s.interp = &FakeInterp;
    const uint32_t r = recompiled_dispatch_with_state(&s);
    assert(r == 336u);
    assert(g_interp_calls == 1 && g_interp_eip == 0x00401065u);
    assert(s.esp == 0x00100000u && s.eip == 0u);
    assert(s.icount > 10u);
    s.push32(0xDEADu);
    assert(recompiled_dispatch_call(&s, 0x00401040u));
    assert(s.eax == 7u && s.eip == 0xDEADu && s.esp == 0x00100000u);
    assert(!recompiled_dispatch_call(&s, 0x12345678u));
    return 0;
}
)";
    assert(CompileAndRun(dir, "lifted_dispatch", src, harness));

    // fallback_on_unsupported = false keeps the old strict behavior.
    opts.fallback_on_unsupported = false;
    macky::LiftResult strict = lifter.LiftProgram(pe, "strict", opts);
    assert(!strict.success);
    assert(strict.error.find("Unsupported x86 opcode 37 at VA 0x00401065u") != std::string::npos);
    std::cout << "[test_x86_recomp] dispatch + interpreter fallback OK\n";
}

void TestImportHook(const fs::path& dir) {
    Asm a;
    a.Put({0x6A, 0x07, 0x6A, 0x09});                 // push 7; push 9
    a.Put({0xFF, 0x15}); a.U32(kIat);                // call [MackyAdd]
    a.Put({0x89, 0xC3});                             // mov ebx, eax
    a.Put({0x6A, 0x02, 0x6A, 0x03});                 // push 2; push 3
    a.Call(0x00401020u);                             // call thunk
    a.Put({0x01, 0xD8, 0xC3});                       // add eax, ebx; ret
    a.Org(0x00401020u);
    a.Put({0xFF, 0x25}); a.U32(kIat);                // thunk: jmp [MackyAdd]
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyAdd"})));
    assert(pe.FindImportByIatVa(kIat) != nullptr);

    macky::X86StaticLifter lifter;
    macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, {pe.EntryPointVa()});
    assert(cfg.functions.at(0x00401020u).blocks.at(0x00401020u).end == macky::X86BlockEnd::ImportJump);

    macky::LiftResult lifted = lifter.LiftEntryFunction(pe, "recompiled_imports");
    assert(lifted.success && lifted.wrapped_calls_resolved == 2 && lifted.fallback_stubs == 0);
    assert(lifted.cpp_source.find("s.import_call(s, 0x00403060u, \"KERNEL32.dll!MackyAdd\");") != std::string::npos);
    const std::string harness = R"(
#include <cassert>
#include <cstring>
#include <vector>
static int g_calls = 0;
static void FakeImport(macky_lifted::X86State& s, uint32_t iat_va, const char* name) {
    assert(iat_va == 0x00403060u && std::strcmp(name, "KERNEL32.dll!MackyAdd") == 0);
    ++g_calls;
    (void)s.pop32(); // return address
    const uint32_t a = s.pop32(), b = s.pop32(); // stdcall
    s.eax = a + b;
}
int main() {
    std::vector<uint8_t> mem(0x00200000u, 0);
    macky_lifted::X86State s;
    s.guest_mem = mem.data();
    s.esp = 0x00100000u;
    s.import_call = &FakeImport;
    assert(recompiled_imports_with_state(&s) == 21u);
    assert(g_calls == 2 && s.esp == 0x00100000u);
    return 0;
}
)";
    assert(CompileAndRun(dir, "lifted_imports", lifted.cpp_source, harness));
    std::cout << "[test_x86_recomp] import hook (call [IAT] + jmp [IAT] thunk) OK\n";
}

/** ALU flags, shifts, mul/div, string ops, movzx/movsx, lea, x87, SSE/SSE2, loop, stdcall frames. */
std::vector<uint8_t> BuildSemanticsText() {
    Asm a;
    auto store_eax = [&](uint32_t addr) { a.Put({0xA3}); a.U32(addr); };
    a.Put({0xB8}); a.U32(0xFFFFFFFFu);                    // mov eax, -1
    a.Put({0x83, 0xC0, 0x01});                            // add eax, 1  -> CF=1 ZF=1
    a.Put({0x0F, 0x92, 0xC3});                            // setc bl
    a.Put({0x0F, 0x94, 0xC7});                            // setz bh
    a.Put({0x89, 0x1D}); a.U32(0x3000u);                  // mov [0x3000], ebx
    a.Put({0xB9}); a.U32(0x80000000u);                    // mov ecx, 0x80000000
    a.Put({0xC1, 0xE9, 0x1F});                            // shr ecx, 31
    a.Put({0x89, 0x0D}); a.U32(0x3004u);                  // mov [0x3004], ecx
    a.Put({0xB8}); a.U32(0xFFFFFFF0u);                    // mov eax, -16
    a.Put({0xC1, 0xF8, 0x02});                            // sar eax, 2
    store_eax(0x3008u);
    a.Put({0xB8}); a.U32(6u);                             // mov eax, 6
    a.Put({0xB9}); a.U32(0xFFFFFFF9u);                    // mov ecx, -7
    a.Put({0xF7, 0xE9});                                  // imul ecx
    store_eax(0x300Cu);
    a.Put({0x89, 0x15}); a.U32(0x3030u);                  // mov [0x3030], edx
    a.Put({0xB8}); a.U32(100u);                           // mov eax, 100
    a.Put({0x31, 0xD2});                                  // xor edx, edx
    a.Put({0xB9}); a.U32(7u);                             // mov ecx, 7
    a.Put({0xF7, 0xF1});                                  // div ecx
    store_eax(0x3010u);
    a.Put({0x89, 0x15}); a.U32(0x3014u);                  // mov [0x3014], edx
    a.Put({0xBF}); a.U32(0x3100u);                        // mov edi, 0x3100
    a.Put({0xB8}); a.U32(0x11223344u);                    // mov eax, 0x11223344
    a.Put({0xB9}); a.U32(4u);                             // mov ecx, 4
    a.Put({0xFC, 0xF3, 0xAB});                            // cld; rep stosd
    a.Put({0xBE}); a.U32(0x3100u);                        // mov esi, 0x3100
    a.Put({0xBF}); a.U32(0x3200u);                        // mov edi, 0x3200
    a.Put({0xB9}); a.U32(16u);                            // mov ecx, 16
    a.Put({0xF3, 0xA4});                                  // rep movsb
    a.Put({0x0F, 0xB6, 0x05}); a.U32(0x3201u);            // movzx eax, byte [0x3201]
    store_eax(0x3018u);
    a.Put({0xC6, 0x05}); a.U32(0x3300u); a.Put({0x80});   // mov byte [0x3300], 0x80
    a.Put({0x0F, 0xBE, 0x05}); a.U32(0x3300u);            // movsx eax, byte [0x3300]
    store_eax(0x301Cu);
    a.Put({0x8D, 0x44, 0x8B, 0x08});                      // lea eax, [ebx + ecx*4 + 8]
    store_eax(0x3020u);
    a.Put({0xC7, 0x05}); a.U32(0x3400u); a.U32(0x40400000u); // mov dword [0x3400], 3.0f
    a.Put({0xF3, 0x0F, 0x10, 0x05}); a.U32(0x3400u);      // movss xmm0, [0x3400]
    a.Put({0xF3, 0x0F, 0x58, 0xC0});                      // addss xmm0, xmm0
    a.Put({0xF3, 0x0F, 0x2C, 0xC0});                      // cvttss2si eax, xmm0
    store_eax(0x3024u);
    a.Put({0xDB, 0x05}); a.U32(0x3024u);                  // fild dword [0x3024]
    a.Put({0xD8, 0xC8});                                  // fmul st0, st0
    a.Put({0xDB, 0x1D}); a.U32(0x3028u);                  // fistp dword [0x3028]
    a.Put({0xB8}); a.U32(0xFFFFFFFFu);                    // mov eax, -1
    a.Put({0x83, 0xF8, 0x01});                            // cmp eax, 1
    a.Put({0x0F, 0x9C, 0xC0, 0x0F, 0xB6, 0xC0});          // setl al; movzx eax, al
    store_eax(0x302Cu);
    a.Put({0xB8}); a.U32(0x80000001u);                    // mov eax, 0x80000001
    a.Put({0xD1, 0xC0});                                  // rol eax, 1 -> 3
    a.Put({0xB9}); a.U32(1u);                             // mov ecx, 1
    a.Put({0x0F, 0xA3, 0xC8});                            // bt eax, ecx -> CF=1
    a.Put({0x0F, 0x92, 0xC2});                            // setc dl
    a.Put({0x88, 0x15}); a.U32(0x3034u);                  // mov [0x3034], dl
    a.Put({0x0F, 0xBD, 0xC0});                            // bsr eax, eax -> 1
    store_eax(0x3038u);
    a.Put({0x31, 0xC0});                                  // xor eax, eax
    a.Put({0xB9}); a.U32(5u);                             // mov ecx, 5
    a.Put({0x01, 0xC8, 0xE2, 0xFC});                      // top: add eax, ecx; loop top
    store_eax(0x303Cu);
    a.Put({0xB8}); a.U32(7u);                             // mov eax, 7
    a.Put({0xF2, 0x0F, 0x2A, 0xC0});                      // cvtsi2sd xmm0, eax
    a.Put({0xF2, 0x0F, 0x59, 0xC0});                      // mulsd xmm0, xmm0
    a.Put({0xF2, 0x0F, 0x2C, 0xC0});                      // cvttsd2si eax, xmm0
    store_eax(0x3040u);
    a.Put({0xB8}); a.U32(0xFFFF0001u);                    // mov eax, 0xFFFF0001
    a.Put({0x66, 0x05, 0xFF, 0xFF});                      // add ax, 0xFFFF -> ax = 0
    store_eax(0x3044u);
    a.Put({0xB8}); a.U32(0x12341200u);                    // mov eax, 0x12341200
    a.Put({0x80, 0xC4, 0x01});                            // add ah, 1
    store_eax(0x3048u);
    a.Put({0xD9, 0xE8, 0xD9, 0xEE});                      // fld1; fldz
    a.Put({0xDE, 0xD9});                                  // fcompp (0 < 1 -> C0)
    a.Put({0xDF, 0xE0, 0x9E});                            // fnstsw ax; sahf -> CF = C0
    a.Put({0x0F, 0x92, 0xC0, 0x0F, 0xB6, 0xC0});          // setc al; movzx eax, al
    store_eax(0x304Cu);
    a.Put({0x6A, 0x05, 0x6A, 0x03});                      // push 5; push 3
    a.Call(0x00401300u);                                  // call f (stdcall, ret 8)
    store_eax(0x3050u);
    a.Put({0xC3});                                        // ret
    a.Org(0x00401300u);
    a.Put({0x8B, 0x44, 0x24, 0x08});                      // f: mov eax, [esp+8]
    a.Put({0x2B, 0x44, 0x24, 0x04});                      //    sub eax, [esp+4]
    a.Put({0xC2, 0x08, 0x00});                            //    ret 8
    return a.b;
}

void TestSemantics(const fs::path& dir) {
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(BuildSemanticsText())));
    macky::X86StaticLifter lifter;
    macky::LiftResult lifted = lifter.LiftEntryFunction(pe, "recompiled_semantics");
    if (!lifted.success) std::cerr << lifted.error << "\n";
    assert(lifted.success);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    assert(lifted.functions_lifted == 2);
    const std::string harness = R"(
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    std::vector<uint8_t> mem(0x00200000u, 0);
    const uint32_t r = recompiled_semantics(mem.data(), 0x00100000u);
    auto rd = [&](uint32_t a) { uint32_t v; std::memcpy(&v, mem.data() + a, 4); return v; };
    const uint32_t expect[][2] = {
        {0x3000u, 0x0101u}, {0x3004u, 1u}, {0x3008u, 0xFFFFFFFCu}, {0x300Cu, 0xFFFFFFD6u}, {0x3030u, 0xFFFFFFFFu},
        {0x3010u, 14u}, {0x3014u, 2u}, {0x3018u, 0x33u}, {0x301Cu, 0xFFFFFF80u}, {0x3020u, 0x109u},
        {0x3024u, 6u}, {0x3028u, 36u}, {0x302Cu, 1u}, {0x3034u, 1u}, {0x3038u, 1u}, {0x303Cu, 15u},
        {0x3040u, 49u}, {0x3044u, 0xFFFF0000u}, {0x3048u, 0x12341300u}, {0x304Cu, 1u}, {0x3050u, 2u},
        {0x320Cu, 0x11223344u}};
    int bad = 0;
    for (const auto& e : expect) {
        if (rd(e[0]) != e[1]) { std::fprintf(stderr, "[0x%04x] = 0x%08x, expected 0x%08x\n", e[0], rd(e[0]), e[1]); ++bad; }
    }
    assert(bad == 0);
    assert(r == 2u);
    return 0;
}
)";
    assert(CompileAndRun(dir, "lifted_semantics", lifted.cpp_source, harness));
    std::cout << "[test_x86_recomp] instruction semantics (ALU/flags/shifts/mul/div/strings/x87/SSE2) OK\n";
}


// ---------------------------------------------------------------------------------------------
// Phases 4-5: lifted ARM64 modules running under X86HybridExecutor, differential vs interpreter
// ---------------------------------------------------------------------------------------------

constexpr uint32_t kData = 0x00300000u; // guest data both runs inspect (zeroed, outside the image)

using LiftedCall = macky::X86HybridExecutor::LiftedCallFn;

/** Compiles a lifted module to dir/libNAME.dylib (clang++ -O2, warning-free), dlopens it, returns NAME_call. */
LiftedCall LoadLiftedModule(const fs::path& dir, const std::string& name, const std::string& source) {
    const fs::path cpp = dir / (name + ".cpp");
    {
        std::ofstream out(cpp);
        out << source;
    }
    const fs::path lib = dir / ("lib" + name + ".dylib");
    const std::string cmd = "clang++ -std=c++17 -O2 -Wall -Wextra -Werror -shared -fPIC -I\"" + std::string(MACKY_SOURCE_DIR) +
                            "/include\" \"" + cpp.string() + "\" -o \"" + lib.string() + "\"";
    if (std::system(cmd.c_str()) != 0) {
        std::cerr << "[test_x86_recomp] " << name << " did not compile, source kept at " << cpp << "\n";
        return nullptr;
    }
    void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL); // stays loaded for the whole test
    if (!handle) {
        std::cerr << "[test_x86_recomp] dlopen: " << dlerror() << "\n";
        return nullptr;
    }
    return reinterpret_cast<LiftedCall>(dlsym(handle, (name + "_call").c_str()));
}

/**
 * The contract X86HybridExecutor's unwind-by-return relies on (PendingUnwind, x86_hybrid.hpp):
 * after every s.interp and every lifted call a body returns at once, or reloads its registers and
 * checks s.eip against the return address (RetCheck) before doing anything else.
 */
void AssertUnwindContract(const std::string& src) {
    size_t from = src.find("\nvoid sub_");
    assert(from != std::string::npos);
    size_t checked = 0;
    auto after_call_ok = [&](size_t p) { // p: just past the call's ';'
        for (;;) {
            while (p < src.size() && std::isspace(static_cast<unsigned char>(src[p]))) ++p;
            if (src.compare(p, 2, "//") == 0) { p = src.find('\n', p); continue; }
            if (src.compare(p, 1, "}") == 0) { p += 1; continue; }
            if (src.compare(p, 6, "break;") == 0) { p += 6; continue; }
            // Other arms of the same switch (each call in them is checked on its own).
            if (src.compare(p, 5, "case ") == 0 || src.compare(p, 8, "default:") == 0) { p = src.find("break;", p) + 6; continue; }
            if (src.compare(p, 14, "MACKY_LX_LOAD;") == 0) { p += 14; continue; }
            return src.compare(p, 7, "return;") == 0 || src.compare(p, 12, "return true;") == 0 ||
                   src.compare(p, 13, "if (s.eip != ") == 0;
        }
    };
    for (size_t p = src.find("s.interp(s, ", from); p != std::string::npos; p = src.find("s.interp(s, ", p + 1)) {
        const size_t end = src.find(");", p);
        if (!after_call_ok(end + 2)) {
            std::cerr << "[test_x86_recomp] lifted code goes on after s.interp: " << src.substr(p, 160) << "\n";
            assert(false);
        }
        ++checked;
    }
    for (size_t p = src.find("sub_", from); p != std::string::npos; p = src.find("sub_", p + 1)) {
        if (src.compare(p + 12, 4, "(s);") != 0) continue; // a definition, a declaration or a label
        if (!after_call_ok(p + 16)) {
            std::cerr << "[test_x86_recomp] lifted code goes on after a lifted call: " << src.substr(p, 160) << "\n";
            assert(false);
        }
        ++checked;
    }
    (void)checked;
}

/** Lifts for the hybrid runtime (every import through s.import_call); entries = every function. */
macky::LiftResult LiftForHybrid(const macky::PeImage& pe, const std::string& name, macky::LiftOptions opts,
                                std::vector<uint32_t>& entries) {
    opts.native_import_bindings = false;
    macky::X86StaticLifter lifter;
    std::vector<uint32_t> roots{pe.EntryPointVa()};
    roots.insert(roots.end(), opts.extra_roots.begin(), opts.extra_roots.end());
    const macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, roots, opts);
    assert(cfg.success);
    entries.clear();
    for (const auto& [va, fn] : cfg.functions) entries.push_back(va);
    macky::LiftResult r = lifter.LiftProgram(pe, name, opts);
    if (!r.success) std::cerr << r.error << "\n";
    assert(r.success);
    assert(r.cpp_source.find("win32_vfs.hpp") == std::string::npos);
    AssertUnwindContract(r.cpp_source);
    return r;
}

struct HybridRun {
    macky::HybridRunResult res;
    macky::X86HybridExecutor::LiftedStats stats;
    std::vector<uint8_t> data;  // kData .. kData + 0x400
    std::vector<uint8_t> stack; // [esp - below, esp + 0x10) at the end
};

/** RunFromEntry with the PE's entry point; `call` == nullptr is the pure interpreter. */
HybridRun RunHybrid(const macky::PeImage& pe, LiftedCall call, const std::vector<uint32_t>& entries, uint32_t below_esp,
                    const std::function<void(macky::X86HybridExecutor&)>& setup = {}, bool unwind_by_return = true) {
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.SetUnwindByReturn(unwind_by_return);
    if (setup) setup(exec);
    if (call) exec.RegisterLiftedFunctions(call, entries);
    if (call) assert(exec.LiftedFunctionCount() == entries.size()); // else setup may load a module
    HybridRun run;
    run.res = exec.RunFromEntry(200000);
    if (!run.res.error.empty()) std::cerr << "[test_x86_recomp] run failed: " << run.res.error << "\n";
    assert(run.res.halted_cleanly && run.res.error.empty());
    run.stats = exec.GetLiftedStats();
    run.data.resize(0x400);
    assert(exec.ReadGuestBytes(kData, run.data.data(), run.data.size()));
    run.stack.resize(below_esp + 0x10u);
    assert(exec.ReadGuestBytes(run.res.final_cpu.regs[4] - below_esp, run.stack.data(), run.stack.size()));
    return run;
}

/** Bit-exact registers, flags, x87, SSE, MMX and memory. */
void AssertSameState(const HybridRun& a, const HybridRun& b, const char* what) {
    const macky::HybridCpuState& x = a.res.final_cpu;
    const macky::HybridCpuState& y = b.res.final_cpu;
    int bad = 0;
    auto chk = [&](bool same, const char* field, uint64_t vx = 0, uint64_t vy = 0) {
        if (same) return;
        std::fprintf(stderr, "[diff %s] %s: interpreter 0x%llx, native 0x%llx\n", what, field, static_cast<unsigned long long>(vx),
                     static_cast<unsigned long long>(vy));
        ++bad;
    };
    static const char* kRegs[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    for (int i = 0; i < 8; ++i) chk(x.regs[i] == y.regs[i], kRegs[i], x.regs[i], y.regs[i]);
    chk(x.eip == y.eip, "eip", x.eip, y.eip);
    chk(x.cf == y.cf, "CF", x.cf, y.cf);
    chk(x.pf == y.pf, "PF", x.pf, y.pf);
    chk(x.af == y.af, "AF", x.af, y.af);
    chk(x.zf == y.zf, "ZF", x.zf, y.zf);
    chk(x.sf == y.sf, "SF", x.sf, y.sf);
    chk(x.df == y.df, "DF", x.df, y.df);
    chk(x.of == y.of, "OF", x.of, y.of);
    chk(x.eflags_extra == y.eflags_extra, "eflags AC/ID", x.eflags_extra, y.eflags_extra);
    for (int i = 0; i < 8; ++i) {
        uint64_t bx = 0, by = 0;
        std::memcpy(&bx, &x.st[i], 8);
        std::memcpy(&by, &y.st[i], 8);
        chk(bx == by, "x87 st (physical)", bx, by);
    }
    chk(x.top == y.top, "x87 TOP", static_cast<uint64_t>(x.top), static_cast<uint64_t>(y.top));
    chk(x.fpu_cw == y.fpu_cw, "FPU control word", x.fpu_cw, y.fpu_cw);
    chk(x.fpu_sw == y.fpu_sw, "FPU status word", x.fpu_sw, y.fpu_sw);
    chk(std::memcmp(x.xmm, y.xmm, sizeof(x.xmm)) == 0, "xmm0-7");
    chk(std::memcmp(x.mm, y.mm, sizeof(x.mm)) == 0, "mm0-7");
    for (size_t i = 0; i < a.data.size(); ++i) {
        if (a.data[i] != b.data[i]) { chk(false, "data byte (offset in value 1)", i, (uint64_t(a.data[i]) << 8) | b.data[i]); break; }
    }
    chk(a.stack == b.stack, "stack window");
    assert(bad == 0);
}

/**
 * ALU and flags (incl. PUSHFD), shifts, adc/sbb/neg, mul/div, movsx, rep stosd, x87 and SSE2,
 * then a counted loop over memory and a final cmp whose flags stay live. Data at kData.
 * Returns the VA of the loop head (`*loop_va`) and of the code after the loop (`*after_va`).
 */
std::vector<uint8_t> BuildDifferentialText(uint32_t* loop_va, uint32_t* after_va) {
    Asm a;
    a.Put({0xBE}); a.U32(kData);                                  // mov esi, kData
    a.Put({0xB8}); a.U32(0x7FFFFFFFu);                            // mov eax, 0x7FFFFFFF
    a.Put({0x83, 0xC0, 0x01});                                    // add eax, 1 -> OF SF AF
    a.Put({0x9C, 0x59});                                          // pushfd; pop ecx
    a.Put({0x89, 0x0E});                                          // mov [esi], ecx
    a.Put({0xB8}); a.U32(0x12345678u);                            // mov eax, 0x12345678
    a.Put({0xBA}); a.U32(0x0F0F0F0Fu);                            // mov edx, 0x0F0F0F0F
    a.Put({0x21, 0xD0});                                          // and eax, edx
    a.Put({0x0D}); a.U32(0x100u);                                 // or eax, 0x100
    a.Put({0x35}); a.U32(0xFFu);                                  // xor eax, 0xFF
    a.Put({0x89, 0x46, 0x04});                                    // mov [esi+4], eax
    a.Put({0xB9}); a.U32(3u);                                     // mov ecx, 3
    a.Put({0xD3, 0xE0});                                          // shl eax, cl
    a.Put({0x89, 0x46, 0x08});                                    // mov [esi+8], eax
    a.Put({0xC1, 0xF8, 0x05});                                    // sar eax, 5
    a.Put({0x83, 0xD0, 0x11});                                    // adc eax, 0x11
    a.Put({0x83, 0xD8, 0x03});                                    // sbb eax, 3
    a.Put({0x89, 0x46, 0x0C});                                    // mov [esi+12], eax
    a.Put({0xF7, 0xD8});                                          // neg eax
    a.Put({0x89, 0x46, 0x10});                                    // mov [esi+16], eax
    a.Put({0xB8}); a.U32(0x89ABCDEFu);                            // mov eax, 0x89ABCDEF
    a.Put({0xB9}); a.U32(0x1234u);                                // mov ecx, 0x1234
    a.Put({0xF7, 0xE1});                                          // mul ecx
    a.Put({0x89, 0x46, 0x14, 0x89, 0x56, 0x18});                  // mov [esi+20], eax; mov [esi+24], edx
    a.Put({0xB9}); a.U32(0x77u);                                  // mov ecx, 0x77
    a.Put({0x31, 0xD2, 0xF7, 0xF1});                              // xor edx, edx; div ecx
    a.Put({0x89, 0x46, 0x1C, 0x89, 0x56, 0x20});                  // mov [esi+28], eax; mov [esi+32], edx
    a.Put({0x0F, 0xBE, 0x56, 0x04});                              // movsx edx, byte [esi+4]
    a.Put({0x89, 0x96}); a.U32(0x80u);                            // mov [esi+0x80], edx
    a.Put({0x8D, 0xBE}); a.U32(0x100u);                           // lea edi, [esi+0x100]
    a.Put({0xB9}); a.U32(8u);                                     // mov ecx, 8
    a.Put({0xB8}); a.U32(0xA5A5A5A5u);                            // mov eax, 0xA5A5A5A5
    a.Put({0xFC, 0xF3, 0xAB});                                    // cld; rep stosd
    a.Put({0xD9, 0xE8, 0xD9, 0xEB});                              // fld1; fldpi
    a.Put({0xD8, 0xC9});                                          // fmul st0, st1
    a.Put({0xDB, 0x46, 0x1C});                                    // fild dword [esi+28]
    a.Put({0xDE, 0xC1});                                          // faddp st1, st0
    a.Put({0xDD, 0x9E}); a.U32(0x140u);                           // fstp qword [esi+0x140]
    a.Put({0xDD, 0x86}); a.U32(0x140u);                           // fld qword [esi+0x140]
    a.Put({0xD9, 0xFA});                                          // fsqrt
    a.Put({0xDB, 0x96}); a.U32(0x148u);                           // fist dword [esi+0x148]
    a.Put({0xD8, 0xD1});                                          // fcom st1
    a.Put({0xDF, 0xE0});                                          // fnstsw ax
    a.Put({0x89, 0x86}); a.U32(0x14Cu);                           // mov [esi+0x14C], eax
    a.Put({0xB8}); a.U32(3u);                                     // mov eax, 3
    a.Put({0xF2, 0x0F, 0x2A, 0xC0});                              // cvtsi2sd xmm0, eax
    a.Put({0xB8}); a.U32(7u);                                     // mov eax, 7
    a.Put({0xF2, 0x0F, 0x2A, 0xC8});                              // cvtsi2sd xmm1, eax
    a.Put({0xF2, 0x0F, 0x5E, 0xC1});                              // divsd xmm0, xmm1
    a.Put({0xF2, 0x0F, 0x11, 0x86}); a.U32(0x160u);               // movsd [esi+0x160], xmm0
    a.Put({0xF2, 0x0F, 0x58, 0xC8});                              // addsd xmm1, xmm0
    a.Put({0xF2, 0x0F, 0x59, 0xC9});                              // mulsd xmm1, xmm1
    a.Put({0xF2, 0x0F, 0x2C, 0xC1});                              // cvttsd2si eax, xmm1
    a.Put({0x89, 0x86}); a.U32(0x168u);                           // mov [esi+0x168], eax
    a.Put({0x0F, 0x28, 0xD1});                                    // movaps xmm2, xmm1
    a.Put({0x0F, 0x57, 0xD0});                                    // xorps xmm2, xmm0
    a.Put({0x0F, 0x11, 0x96}); a.U32(0x170u);                     // movups [esi+0x170], xmm2
    a.Put({0x31, 0xC0});                                          // xor eax, eax
    a.Put({0xB9}); a.U32(10u);                                    // mov ecx, 10
    *loop_va = a.at;
    a.Put({0x01, 0xC8});                                          // top: add eax, ecx
    a.Put({0x89, 0x44, 0x8E, 0x40});                              //      mov [esi+ecx*4+0x40], eax
    a.Put({0x49, 0x75, 0xF7});                                    //      dec ecx; jnz top
    *after_va = a.at;
    a.Put({0x89, 0x46, 0x24});                                    // mov [esi+36], eax
    a.Put({0x83, 0xF8, 0x50});                                    // cmp eax, 0x50 (flags stay live)
    a.Put({0xC3});                                                // ret
    return a.b;
}

void TestDifferentialNative(const fs::path& dir) {
    uint32_t loop_va = 0, after_va = 0;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(BuildDifferentialText(&loop_va, &after_va))));
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x40u);
    uint32_t loop_sum = 0, sse = 0;
    std::memcpy(&loop_sum, interp.data.data() + 36, 4);
    std::memcpy(&sse, interp.data.data() + 0x168, 4);
    assert(loop_sum == 55u && sse == 55u); // (7 + 3/7)^2 truncated
    assert(interp.res.final_cpu.regs[0] == 55u && interp.res.final_cpu.sf && interp.res.final_cpu.cf);

    // A: the whole function native.
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "diff_native", {}, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "diff_native", lifted.cpp_source);
    assert(call);
    const HybridRun native = RunHybrid(pe, call, entries, 0x40u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0);
    AssertSameState(interp, native, "native");

    // B: the loop never ran according to coverage, so the lifted function hands its frame to the
    // interpreter mid-way, with live flags, x87 stack and XMM registers.
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, loop_va);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    macky::LiftResult partial = LiftForHybrid(pe, "diff_partial", opts, entries);
    assert(partial.fallback_stubs >= 1);
    assert(partial.cpp_source.find("s.interp(s, " + [&] {
        char b[16];
        std::snprintf(b, sizeof(b), "0x%08xu", loop_va);
        return std::string(b);
    }() + ", frame_esp);") != std::string::npos);
    LiftedCall call_partial = LoadLiftedModule(dir, "diff_partial", partial.cpp_source);
    assert(call_partial);
    const HybridRun mixed = RunHybrid(pe, call_partial, entries, 0x40u);
    assert(mixed.stats.native_calls == 1 && mixed.stats.interp_handoffs == 1);
    AssertSameState(interp, mixed, "native + interpreter tail");
    (void)after_va;
    std::cout << "[test_x86_recomp] differential interpreter vs ARM64 module (ALU/flags/x87/SSE2/memory, full + mid-function handoff) OK\n";
}

/**
 * Lifted bodies keep eax..edi and the guest base in locals and sync X86State only at calls,
 * s.interp and returns. A memory-writing loop over every GPR (al/ah/bh/dx/dl/dh, xchg, imul,
 * xadd, cmpxchg) calls a callee mid-loop that clobbers eax/edx/ebp and reads its argument off the
 * stack; then pusha/popa, lahf, cdq/idiv, mul, ax/si, lodsb/stosb, repne scasb, repe cmpsb, rep movsb and
 * fs:[0x18]. Bit-exact against the interpreter with the callee lifted and with it interpreted.
 */
void TestDifferentialRegisterCache(const fs::path& dir) {
    constexpr uint32_t kCallee = kText + 0x200u;
    Asm a;
    a.Put({0xBE}); a.U32(kData);                         // mov esi, kData
    a.Put({0xBF}); a.U32(kData + 0x200u);                // mov edi, kData+0x200
    a.Put({0xBB}); a.U32(0x11223344u);                   // mov ebx, 0x11223344
    a.Put({0xB9}); a.U32(12u);                           // mov ecx, 12
    const uint32_t loop = a.at;
    a.Put({0x88, 0xC8});                                 // top: mov al, cl
    a.Put({0x88, 0xDC});                                 //      mov ah, bl
    a.Put({0x00, 0xC7});                                 //      add bh, al
    a.Put({0x66, 0x89, 0xC2});                           //      mov dx, ax
    a.Put({0x86, 0xF2});                                 //      xchg dl, dh
    a.Put({0x89, 0x14, 0x8E});                           //      mov [esi+ecx*4], edx
    a.Put({0x89, 0x1F});                                 //      mov [edi], ebx
    a.Put({0x51});                                       //      push ecx
    a.Put({0xE8}); a.U32(kCallee - (a.at + 4u));         //      call callee
    a.Put({0x59});                                       //      pop ecx
    a.Put({0x83, 0xC7, 0x04});                           //      add edi, 4
    a.Put({0x0F, 0xAF, 0xC1});                           //      imul eax, ecx
    a.Put({0x0F, 0xC1, 0x86}); a.U32(0x100u);            //      xadd [esi+0x100], eax
    a.Put({0x0F, 0xB1, 0x8E}); a.U32(0x104u);            //      cmpxchg [esi+0x104], ecx
    a.Put({0x49});                                       //      dec ecx
    a.Put({0x0F, 0x85}); a.U32(loop - (a.at + 4u));      //      jnz top
    a.Put({0x60, 0x31, 0xDB, 0x4B, 0x89, 0xDD, 0x61});   // pusha; xor ebx, ebx; dec ebx; mov ebp, ebx; popa
    a.Put({0x9F});                                       // lahf
    a.Put({0x89, 0x86}); a.U32(0x180u);                  // mov [esi+0x180], eax
    a.Put({0x89, 0xD8, 0x99});                           // mov eax, ebx; cdq
    a.Put({0xB9}); a.U32(7u);                            // mov ecx, 7
    a.Put({0xF7, 0xF9});                                 // idiv ecx
    a.Put({0x89, 0x86}); a.U32(0x184u);                  // mov [esi+0x184], eax
    a.Put({0x89, 0x96}); a.U32(0x188u);                  // mov [esi+0x188], edx
    a.Put({0xF7, 0xE3});                                 // mul ebx
    a.Put({0x89, 0x96}); a.U32(0x18Cu);                  // mov [esi+0x18C], edx
    a.Put({0x66, 0x89, 0xF0, 0x66, 0x05, 0x34, 0x12});   // mov ax, si; add ax, 0x1234
    a.Put({0x89, 0x86}); a.U32(0x190u);                  // mov [esi+0x190], eax
    a.Put({0x8D, 0xBE}); a.U32(0x300u);                  // lea edi, [esi+0x300]
    a.Put({0xFC, 0xAC, 0xAA});                           // cld; lodsb; stosb
    a.Put({0xB9}); a.U32(6u);                            // mov ecx, 6
    a.Put({0xF2, 0xAE});                                 // repne scasb
    a.Put({0x89, 0x8E}); a.U32(0x1A0u);                  // mov [esi+0x1A0], ecx
    a.Put({0xB9}); a.U32(5u);                            // mov ecx, 5
    a.Put({0xF3, 0xA6});                                 // repe cmpsb
    a.Put({0xB9}); a.U32(16u);                           // mov ecx, 16
    a.Put({0xF3, 0xA4});                                 // rep movsb
    a.Put({0x89, 0xBE}); a.U32(0x194u);                  // mov [esi+0x194], edi
    a.Put({0x89, 0x8E}); a.U32(0x198u);                  // mov [esi+0x198], ecx
    a.Put({0x64, 0xA1}); a.U32(0x18u);                   // mov eax, fs:[0x18]
    a.Put({0x89, 0x86}); a.U32(0x19Cu);                  // mov [esi+0x19C], eax
    a.Put({0xC3});                                       // ret
    assert(a.at <= kCallee);
    a.Org(kCallee);
    a.Put({0x55, 0x89, 0xE5, 0x53});                     // callee: push ebp; mov ebp, esp; push ebx
    a.Put({0x8B, 0x5D, 0x08});                           //   mov ebx, [ebp+8]
    a.Put({0x8D, 0x04, 0x5D}); a.U32(1u);                //   lea eax, [ebx*2+1]
    a.Put({0x01, 0x86}); a.U32(0x1F0u);                  //   add [esi+0x1F0], eax
    a.Put({0x89, 0xC2, 0xC1, 0xE2, 0x03, 0x31, 0xD0});   //   mov edx, eax; shl edx, 3; xor eax, edx
    a.Put({0x5B, 0xC9, 0xC3});                           //   pop ebx; leave; ret

    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x40u);

    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "regcache_native", {}, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    // Function bodies reach guest memory and the stack through the local `mem`/`esp` only (s.<gpr>
    // appears just in MACKY_LX_SAVE/LOAD and the per-instruction syncs around mul/div/lahf/str_*).
    const std::string bodies = lifted.cpp_source.substr(lifted.cpp_source.find("#endif // MACKY_LIFTED_LOCAL_REGS"));
    for (const char* bad : {"s.guest_mem", "s.read_u", "s.write_u", "s.push", "s.pop"}) {
        const size_t at = bodies.find(bad);
        // _with_state / NAME(): host entry points that only set up X86State.
        assert(at == std::string::npos || at > bodies.find("_with_state("));
    }
    LiftedCall call = LoadLiftedModule(dir, "regcache_native", lifted.cpp_source);
    assert(call);
    const HybridRun native = RunHybrid(pe, call, entries, 0x40u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0);
    AssertSameState(interp, native, "register cache, callee lifted");

    // The callee never ran according to coverage: every iteration leaves the body through
    // s.interp mid-loop, so the locals are saved and reloaded around the interpreter.
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, kCallee);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    macky::LiftResult partial = LiftForHybrid(pe, "regcache_partial", opts, entries);
    assert(partial.fallback_stubs >= 1);
    LiftedCall call_partial = LoadLiftedModule(dir, "regcache_partial", partial.cpp_source);
    assert(call_partial);
    const HybridRun mixed = RunHybrid(pe, call_partial, entries, 0x40u);
    assert(mixed.stats.native_calls == 1 && mixed.stats.interp_handoffs == 12);
    AssertSameState(interp, mixed, "register cache, callee interpreted");
    std::cout << "[test_x86_recomp] differential register cache (locals eax..edi/mem, sync at call/s.interp/ret; sub-registers, "
                 "xchg/xadd/cmpxchg, pusha/popa, lahf, idiv/mul, string ops, fs:) OK\n";
}

/**
 * Entry (lifted) calls an import, then f2, which coverage says never ran (interpreter via
 * s.interp); f2 calls f3, which is lifted again, so the interpreter re-enters native code.
 *   MackyMix(7, 9) = 7 * 10 + 9 = 79;  f2(5) = 5 * 3 + f3(5) = 15 + 26 = 41;  result 120.
 */
void TestHybridEndToEnd(const fs::path& dir) {
    constexpr uint32_t kF2 = 0x00401060u, kF3 = 0x00401080u;
    Asm a;
    a.Put({0x6A, 0x09, 0x6A, 0x07});                    // push 9; push 7
    a.Put({0xFF, 0x15}); a.U32(kIat);                   // call [MackyMix]
    a.Put({0x89, 0xC3});                                // mov ebx, eax
    a.Put({0x6A, 0x05});                                // push 5
    a.Call(kF2);                                        // call f2 (cdecl)
    a.Put({0x83, 0xC4, 0x04});                          // add esp, 4
    a.Put({0x01, 0xD8});                                // add eax, ebx
    a.Put({0xA3}); a.U32(kData);                        // mov [kData], eax
    const uint32_t entry_end = a.at + 1;
    a.Put({0xC3});                                      // ret
    a.Org(kF2);
    a.Put({0x8B, 0x44, 0x24, 0x04});                    // f2: mov eax, [esp+4]
    a.Put({0x8D, 0x0C, 0x40});                          //     lea ecx, [eax+eax*2]
    a.Put({0x51, 0x50});                                //     push ecx; push eax
    a.Call(kF3);                                        //     call f3 (stdcall)
    a.Put({0x59, 0x01, 0xC8, 0xC3});                    //     pop ecx; add eax, ecx; ret
    a.Org(kF3);
    a.Put({0x8B, 0x44, 0x24, 0x04});                    // f3: mov eax, [esp+4]
    a.Put({0x0F, 0xAF, 0xC0, 0x40});                    //     imul eax, eax; inc eax
    const uint32_t f3_end = a.at + 3;
    a.Put({0xC2, 0x04, 0x00});                          //     ret 4
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyMix"})));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    MarkRange(cov, kF3, f3_end);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.extra_roots = {kF3};
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "hybrid_e2e", opts, entries);
    assert((entries == std::vector<uint32_t>{kText, kF2, kF3}));
    assert(lifted.cpp_source.find("s.import_call(s, 0x00403060u, \"KERNEL32.dll!MackyMix\");") != std::string::npos);
    assert(lifted.cpp_source.find("s.interp(s, 0x00401060u, frame_esp); // uncovered") != std::string::npos);
    LiftedCall call = LoadLiftedModule(dir, "hybrid_e2e", lifted.cpp_source);
    assert(call);

    int shim_calls = 0;
    auto setup = [&](macky::X86HybridExecutor& exec) {
        exec.RegisterImportHandler("MackyMix", [&](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            uint32_t x = 0, y = 0;
            if (!ex.Pop32(cpu, x) || !ex.Pop32(cpu, y)) return false; // stdcall
            cpu.regs[0] = x * 10u + y;
            ++shim_calls;
            return true;
        });
    };
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u, setup);
    const HybridRun native = RunHybrid(pe, call, entries, 0u, setup);
    assert(shim_calls == 2);
    const macky::HybridCpuState& c = native.res.final_cpu;
    uint32_t stored = 0;
    std::memcpy(&stored, native.data.data(), 4);
    assert(c.regs[0] == 120u && c.regs[3] == 79u && c.regs[1] == 15u && stored == 120u);
    assert(c.eip == 0xDEAD0000u); // the main thread returned to the run's sentinel
    assert(native.stats.native_calls == 2);    // entry, then f3 from inside the interpreted f2
    assert(native.stats.interp_handoffs == 1); // f2
    assert(native.stats.import_calls == 1);
    // The interpreter's CALL [IAT] never stores its return address; lifted code does (as a real
    // CPU would), so only memory at and above the final ESP is compared here.
    AssertSameState(interp, native, "end-to-end");
    std::cout << "[test_x86_recomp] hybrid end-to-end (dlopen module, s.import_call -> shim, s.interp -> interpreter -> native) OK\n";
}

/**
 * 0F 2A (cvtpi2ps, cvtsi2ss, cvtsi2sd), 0F 6F / 0F 7F (movq mm, movdqa, movdqu) and the MMX
 * integer ops behind them, register and memory forms, bit-exact against the interpreter. main loads mm0/mm1 and calls f2, which converts and
 * copies, then overwrites mm1; main converts mm1 again after the call. Run fully native, then
 * with main interpreted and f2 native, so MMX crosses SyncToLifted / SyncFromLifted both ways.
 */
void TestDifferentialMmxSseConversions(const fs::path& dir) {
    constexpr uint32_t kF2 = 0x00401100u;
    Asm a;
    a.Put({0xBE}); a.U32(kData);                                  // mov esi, kData
    const uint32_t init[8] = {0xFFFFFFFBu, 0x7FFFFFFFu, 123456789u, 0x80000000u,
                              0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u}; // -5, INT_MAX, ..., then 1.0f..4.0f
    for (uint32_t i = 0; i < 8; ++i) { a.Put({0xC7, 0x86}); a.U32(0x200u + 4u * i); a.U32(init[i]); } // mov [esi+disp], imm
    a.Put({0x0F, 0x6F, 0x86}); a.U32(0x200u);                     // movq mm0, [esi+0x200]
    a.Put({0x0F, 0x6F, 0xC8});                                    // movq mm1, mm0
    a.Call(kF2);                                                  // call f2
    a.Put({0x0F, 0x2A, 0xF9});                                    // cvtpi2ps xmm7, mm1 (f2's mm1)
    a.Put({0x0F, 0x11, 0xBE}); a.U32(0x2F0u);                     // movups [esi+0x2F0], xmm7
    const uint32_t main_end = a.at + 1;
    a.Put({0xC3});                                                // ret
    a.Org(kF2);
    a.Put({0x0F, 0x2A, 0xC1});                                    // f2: cvtpi2ps xmm0, mm1
    a.Put({0x0F, 0x10, 0x8E}); a.U32(0x210u);                     //     movups xmm1, [esi+0x210] (1.0f..4.0f)
    a.Put({0x0F, 0x2A, 0x8E}); a.U32(0x208u);                     //     cvtpi2ps xmm1, [esi+0x208] (lanes 2-3 kept)
    a.Put({0xB8}); a.U32(0xFFFFFFF9u);                            //     mov eax, -7
    a.Put({0xF3, 0x0F, 0x2A, 0xD0});                              //     cvtsi2ss xmm2, eax
    a.Put({0xF3, 0x0F, 0x2A, 0x9E}); a.U32(0x204u);               //     cvtsi2ss xmm3, [esi+0x204] (rounds)
    a.Put({0xF2, 0x0F, 0x2A, 0xA6}); a.U32(0x20Cu);               //     cvtsi2sd xmm4, [esi+0x20C]
    a.Put({0x66, 0x0F, 0x6F, 0xAE}); a.U32(0x200u);               //     movdqa xmm5, [esi+0x200]
    a.Put({0x0F, 0x11, 0xAE}); a.U32(0x290u);                     //     movups [esi+0x290], xmm5
    a.Put({0xF3, 0x0F, 0x6F, 0xB6}); a.U32(0x203u);               //     movdqu xmm6, [esi+0x203]
    a.Put({0x66, 0x0F, 0x6F, 0xFE});                              //     movdqa xmm7, xmm6
    a.Put({0xF3, 0x0F, 0x6F, 0xE8});                              //     movdqu xmm5, xmm0
    a.Put({0x0F, 0x6F, 0x96}); a.U32(0x204u);                     //     movq mm2, [esi+0x204] (unaligned)
    a.Put({0x0F, 0x6F, 0xCA});                                    //     movq mm1, mm2
    a.Put({0x0F, 0x7F, 0x96}); a.U32(0x2E0u);                     //     movq [esi+0x2E0], mm2
    a.Put({0x0F, 0x7F, 0xD3});                                    //     movq mm3, mm2
    // The MMX filter loop of Sims2EP9.exe 0x5b9586 (pxor, movd, punpck*, pmaddwd, paddd, psrad, pack*).
    a.Put({0x0F, 0xEF, 0xFF});                                    //     pxor mm7, mm7
    a.Put({0x0F, 0x6E, 0xA6}); a.U32(0x208u);                     //     movd mm4, [esi+0x208]
    a.Put({0x0F, 0x60, 0xA6}); a.U32(0x20Cu);                     //     punpcklbw mm4, [esi+0x20C]
    a.Put({0x0F, 0x7F, 0xE5});                                    //     movq mm5, mm4
    a.Put({0x0F, 0x60, 0xE7});                                    //     punpcklbw mm4, mm7
    a.Put({0x0F, 0x68, 0xEF});                                    //     punpckhbw mm5, mm7
    a.Put({0xB9}); a.U32(0x00030002u);                            //     mov ecx, 0x00030002
    a.Put({0x0F, 0x6E, 0xF1});                                    //     movd mm6, ecx
    a.Put({0x0F, 0x62, 0xF6});                                    //     punpckldq mm6, mm6
    a.Put({0x0F, 0xF5, 0xE6});                                    //     pmaddwd mm4, mm6
    a.Put({0x0F, 0xF5, 0xEE});                                    //     pmaddwd mm5, mm6
    a.Put({0x0F, 0xFE, 0xE5});                                    //     paddd mm4, mm5
    a.Put({0x0F, 0x72, 0xE4, 0x03});                              //     psrad mm4, 3
    a.Put({0x0F, 0x6B, 0xEC});                                    //     packssdw mm5, mm4
    a.Put({0x0F, 0x67, 0xED});                                    //     packuswb mm5, mm5
    a.Put({0x0F, 0x70, 0xFD, 0x1B});                              //     pshufw mm7, mm5, 0x1B
    a.Put({0x0F, 0x7E, 0xAE}); a.U32(0x2E8u);                     //     movd [esi+0x2E8], mm5
    a.Put({0x0F, 0x73, 0xD7, 0x04});                              //     psrlq mm7, 4
    a.Put({0x0F, 0x7E, 0xFA});                                    //     movd edx, mm7
    for (int x = 0; x < 5; ++x) { a.Put({0x0F, 0x11, 0x86 | (x << 3)}); a.U32(0x240u + 16u * static_cast<uint32_t>(x)); } // movups [esi+0x240+16x], xmmx
    const uint32_t f2_end = a.at + 1;
    a.Put({0xC3});                                                //     ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));

    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x10u);
    auto f32 = [&](uint32_t off) { float f; std::memcpy(&f, interp.data.data() + off, 4); return f; };
    assert(f32(0x240) == -5.0f && f32(0x244) == 2147483648.0f);                       // xmm0 = cvtpi2ps(mm1)
    assert(f32(0x250) == 123456792.0f && f32(0x254) == -2147483648.0f);              // xmm1 low half converted
    assert(f32(0x258) == 3.0f && f32(0x25C) == 4.0f);                                // xmm1 high half kept
    assert(f32(0x260) == -7.0f && f32(0x270) == 2147483648.0f);                      // cvtsi2ss
    double sd = 0;
    std::memcpy(&sd, interp.data.data() + 0x280, 8);
    assert(sd == -2147483648.0);                                                     // cvtsi2sd
    assert(std::memcmp(interp.data.data() + 0x290, interp.data.data() + 0x200, 16) == 0); // movdqa load
    assert(f32(0x2F0) == 2147483648.0f && f32(0x2F4) == 123456792.0f);               // main: cvtpi2ps(f2's mm1)
    uint64_t mm1 = 0;
    std::memcpy(&mm1, interp.data.data() + 0x204, 8);
    assert(interp.res.final_cpu.mm[0] != mm1 && interp.res.final_cpu.mm[1] == mm1 && interp.res.final_cpu.mm[2] == mm1);
    assert(interp.res.final_cpu.mm[3] == mm1 && std::memcmp(interp.data.data() + 0x2E0, &mm1, 8) == 0); // movq stores
    assert(interp.res.final_cpu.mm[4] != 0 && interp.res.final_cpu.mm[7] != 0 &&
           interp.res.final_cpu.regs[2] == static_cast<uint32_t>(interp.res.final_cpu.mm[7]));         // MMX loop ran

    // A: both functions native.
    std::vector<uint32_t> entries;
    macky::LiftOptions all;
    all.extra_roots = {kF2};
    macky::LiftResult lifted = LiftForHybrid(pe, "diff_mmx_native", all, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "diff_mmx_native", lifted.cpp_source);
    assert(call);
    const HybridRun native = RunHybrid(pe, call, entries, 0x10u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0);
    AssertSameState(interp, native, "mmx/sse conversions native");

    // B: main never ran according to coverage (interpreter), f2 did (native).
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kF2, f2_end);
    macky::LiftOptions opts = all;
    opts.coverage = &cov;
    macky::LiftResult partial = LiftForHybrid(pe, "diff_mmx_partial", opts, entries);
    assert(partial.unsupported_opcodes.empty());
    LiftedCall call_partial = LoadLiftedModule(dir, "diff_mmx_partial", partial.cpp_source);
    assert(call_partial);
    const HybridRun mixed = RunHybrid(pe, call_partial, entries, 0x10u);
    assert(mixed.stats.native_calls == 2 && mixed.stats.interp_handoffs == 1); // main's stub, then f2 from the interpreter
    AssertSameState(interp, mixed, "mmx/sse conversions interpreter -> native -> interpreter");
    (void)main_end;
    std::cout << "[test_x86_recomp] differential 0F 2A / 0F 6F (cvtpi2ps, cvtsi2ss/sd, movq/movd mm, MMX integer ops, movdqa/movdqu; MMX sync) OK\n";
}

/**
 * Lifted code calls an import through a register (`mov eax, [IAT]; call eax`, as for a COM
 * vtable slot or a GetProcAddress pointer): s.interp gets the trampoline and dispatches the
 * import itself, with no nested interpreter run, and the result matches the interpreter.
 */
void TestLiftedCallThroughTrampoline(const fs::path& dir) {
    Asm a;
    a.Put({0x6A, 0x04, 0x6A, 0x03});                    // push 4; push 3
    a.Put({0xA1}); a.U32(kIat);                         // mov eax, [MackyMix]
    a.Put({0xFF, 0xD0});                                // call eax
    a.Put({0x40});                                      // inc eax
    a.Put({0xA3}); a.U32(kData);                        // mov [kData], eax
    a.Put({0xC3});                                      // ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyMix"})));
    int shim_calls = 0;
    auto setup = [&](macky::X86HybridExecutor& exec) {
        exec.RegisterImportHandler("MackyMix", [&](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            uint32_t x = 0, y = 0;
            if (!ex.Pop32(cpu, x) || !ex.Pop32(cpu, y)) return false; // stdcall
            cpu.regs[0] = x * 10u + y;
            ++shim_calls;
            return true;
        });
    };
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "tramp_icall", {}, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "tramp_icall", lifted.cpp_source);
    assert(call);
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u, setup);
    const HybridRun native = RunHybrid(pe, call, entries, 0u, setup);
    assert(shim_calls == 2);
    assert(native.res.final_cpu.regs[0] == 35u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0 && native.stats.import_calls == 1);
    // Same virtual steps as the nested interpreter run this replaces (9 there too): the
    // trampoline still costs its step, so the clock and thread scheduling do not move.
    assert(native.res.steps_executed == 9u && interp.res.steps_executed == 7u);
    AssertSameState(interp, native, "call through trampoline");
    std::cout << "[test_x86_recomp] lifted call through a trampoline (s.interp -> import, no nested interpreter run) OK\n";
}

/** rel8 jump / jcc to `target` (opcode 0xEB, 0x7x). */
void Jump8(Asm& a, int opcode, uint32_t target) {
    a.Put({opcode});
    const int32_t rel = static_cast<int32_t>(target - (a.at + 1u));
    assert(rel >= -128 && rel <= 127);
    a.Put({rel & 0xFF});
}

/**
 * Per-thread host stacks: every guest thread runs lifted code, even while another one is blocked
 * inside lifted code. Imports: CreateThread, WaitForSingleObject, CreateEventA, SetEvent, Sleep.
 *   main (native):   ev1, ev2 = CreateEventA; CreateThread(waiter); h = CreateThread(worker);
 *                    WaitForSingleObject(ev1)  <- blocks with its native frame on its host stack
 *                    [kData+4] = [kData] * 3 + 1; WaitForSingleObject(h); ret
 *   worker (native): Sleep(5) (blocks natively too); [kData] = 0x1234; SetEvent(ev1); Sleep(1); ret 7
 *   waiter (native): WaitForSingleObject(ev2) forever; parked inside native code when main exits,
 *                    so the run's teardown has to unwind its host stack.
 */
void TestLiftedThreadsNativeWhileBlocked(const fs::path& dir) {
    constexpr uint32_t kWorker = 0x00401200u, kWaiter = 0x00401280u;
    auto call_iat = [](Asm& a, uint32_t i) { a.Put({0xFF, 0x15}); a.U32(kIat + 4u * i); };
    enum { kCreateThread, kWait, kCreateEvent, kSetEvent, kSleep };
    Asm a;
    for (uint32_t slot : {0x10u, 0x1Cu}) {
        a.Put({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00}); // CreateEventA(0, auto-reset, unsignaled, 0)
        call_iat(a, kCreateEvent);
        a.Put({0xA3}); a.U32(kData + slot);                   // mov [kData+slot], eax
    }
    for (uint32_t start : {kWaiter, kWorker}) {
        a.Put({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00});           // lpThreadId, flags, param
        a.Put({0x68}); a.U32(start);                          // push start
        a.Put({0x6A, 0x00, 0x6A, 0x00});                      // stack size, attributes
        call_iat(a, kCreateThread);
    }
    a.Put({0xA3}); a.U32(kData + 0x14u);                      // mov [kData+0x14], eax (worker handle)
    a.Put({0x6A, 0xFF});                                      // push INFINITE
    a.Put({0xA1}); a.U32(kData + 0x10u); a.Put({0x50});       // push ev1
    call_iat(a, kWait);
    a.Put({0xA3}); a.U32(kData + 0x18u);                      // mov [kData+0x18], eax (WAIT_OBJECT_0)
    a.Put({0xA1}); a.U32(kData);                              // mov eax, [kData] (the worker's value)
    a.Put({0x8D, 0x04, 0x40, 0x40});                          // lea eax, [eax+eax*2]; inc eax
    a.Put({0xA3}); a.U32(kData + 4u);                         // mov [kData+4], eax
    a.Put({0x6A, 0xFF});                                      // push INFINITE
    a.Put({0xA1}); a.U32(kData + 0x14u); a.Put({0x50});       // push worker handle
    call_iat(a, kWait);                                       // join
    a.Put({0xC3});                                            // ret
    a.Org(kWorker);
    a.Put({0x6A, 0x05});                                      // push 5
    call_iat(a, kSleep);
    a.Put({0xC7, 0x05}); a.U32(kData); a.U32(0x1234u);        // mov dword [kData], 0x1234
    a.Put({0xA1}); a.U32(kData + 0x10u); a.Put({0x50});       // push ev1
    call_iat(a, kSetEvent);
    a.Put({0x6A, 0x01});                                      // push 1
    call_iat(a, kSleep);
    a.Put({0xB8}); a.U32(7u);                                 // mov eax, 7 (exit code)
    a.Put({0xC2, 0x04, 0x00});                                // ret 4
    a.Org(kWaiter);
    a.Put({0x6A, 0xFF});                                      // push INFINITE
    a.Put({0xA1}); a.U32(kData + 0x1Cu); a.Put({0x50});       // push ev2 (never signaled)
    call_iat(a, kWait);
    a.Put({0xC7, 0x05}); a.U32(kData + 0x40u); a.U32(1u);     // mov dword [kData+0x40], 1 (never runs)
    a.Put({0xC2, 0x04, 0x00});                                // ret 4
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"CreateThread", "WaitForSingleObject", "CreateEventA", "SetEvent", "Sleep"})));

    std::vector<uint32_t> entries;
    macky::LiftOptions opts;
    opts.extra_roots = {kWorker, kWaiter};
    macky::LiftResult lifted = LiftForHybrid(pe, "threads_native", opts, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    assert((entries == std::vector<uint32_t>{kText, kWorker, kWaiter}));
    LiftedCall call = LoadLiftedModule(dir, "threads_native", lifted.cpp_source);
    assert(call);

    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u);
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    exec.RegisterLiftedFunctions(call, entries);
    const macky::HybridRunResult res = exec.RunFromEntry(200000);
    if (!res.error.empty()) std::cerr << "[test_x86_recomp] run failed: " << res.error << "\n";
    assert(res.halted_cleanly && res.error.empty());
    uint32_t d[0x11]{};
    assert(exec.ReadGuestBytes(kData, d, sizeof(d)));
    assert(d[0] == 0x1234u && d[1] == 0x1234u * 3u + 1u && d[6] == 0u /* WAIT_OBJECT_0 */ && d[0x10] == 0u);
    assert(exec.ThreadExitCode(d[5]) == 7u && exec.ThreadHandleState(d[5]) == 1);
    const auto& st = exec.GetLiftedStats();
    // main and the worker completed natively; the worker ran (and slept) in ARM64 while main sat
    // blocked inside its own native frame. native_calls counts finished calls: the waiter is still
    // inside its native one when main exits. Nothing fell back to the interpreter.
    assert(st.native_calls == 2u && st.interp_handoffs == 0u);
    assert(st.import_calls == 9u); // main: 2 CreateEventA, 2 CreateThread, 2 waits; worker: 2 Sleep, SetEvent
    assert(std::memcmp(interp.data.data(), d, sizeof(d)) == 0);
    // Same program again on the same executor: the previous run's fibers are gone, nothing leaks.
    const macky::HybridRunResult again = exec.RunFromEntry(200000);
    assert(again.halted_cleanly && again.error.empty() && again.steps_executed == res.steps_executed);
    std::cout << "[test_x86_recomp] per-thread host stacks (worker runs ARM64 while main is blocked in ARM64; teardown unwinds a parked native wait) OK\n";
}

/**
 * Leaf imports from lifted code (critical sections, Get/SetLastError) cross over with the integer
 * registers only. A contended EnterCriticalSection still blocks and is retried on the full path:
 * the worker enters only after main leaves, and each thread keeps its own last error.
 */
void TestLiftedLeafImports(const fs::path& dir) {
    constexpr uint32_t kWorker = 0x00401200u, kCs = kData + 0x20u;
    auto call_iat = [](Asm& a, uint32_t i) { a.Put({0xFF, 0x15}); a.U32(kIat + 4u * i); };
    enum { kEnter, kLeave, kCreateThread, kSleep, kWait, kSetErr, kGetErr };
    Asm a;
    a.Put({0x68}); a.U32(kCs); call_iat(a, kEnter);           // EnterCriticalSection(cs)
    a.Put({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00});               // lpThreadId, flags, param
    a.Put({0x68}); a.U32(kWorker);                            // push worker
    a.Put({0x6A, 0x00, 0x6A, 0x00});
    call_iat(a, kCreateThread);
    a.Put({0xA3}); a.U32(kData + 0x10u);                      // mov [kData+0x10], eax (worker handle)
    a.Put({0x6A, 0x02}); call_iat(a, kSleep);                 // Sleep(2): the worker runs and blocks on cs
    a.Put({0xC7, 0x05}); a.U32(kData); a.U32(0x55u);          // mov dword [kData], 0x55
    a.Put({0x6A, 0x77}); call_iat(a, kSetErr);                // SetLastError(0x77)
    a.Put({0x68}); a.U32(kCs); call_iat(a, kLeave);           // LeaveCriticalSection(cs)
    a.Put({0x6A, 0xFF});                                      // push INFINITE
    a.Put({0xA1}); a.U32(kData + 0x10u); a.Put({0x50});       // push worker handle
    call_iat(a, kWait);
    call_iat(a, kGetErr);
    a.Put({0xA3}); a.U32(kData + 8u);                         // mov [kData+8], eax (main's last error)
    a.Put({0xC3});
    a.Org(kWorker);
    a.Put({0x6A, 0x33}); call_iat(a, kSetErr);                // SetLastError(0x33) in the worker
    a.Put({0x68}); a.U32(kCs); call_iat(a, kEnter);           // contended: blocks until main leaves
    a.Put({0xA1}); a.U32(kData);                              // mov eax, [kData]
    a.Put({0xA3}); a.U32(kData + 4u);                         // mov [kData+4], eax
    a.Put({0x68}); a.U32(kCs); call_iat(a, kLeave);
    call_iat(a, kGetErr);
    a.Put({0xA3}); a.U32(kData + 0xCu);                       // mov [kData+0xC], eax (worker's last error)
    a.Put({0xC2, 0x04, 0x00});                                // ret 4
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"EnterCriticalSection", "LeaveCriticalSection", "CreateThread", "Sleep",
                                            "WaitForSingleObject", "SetLastError", "GetLastError"})));
    std::vector<uint32_t> entries;
    macky::LiftOptions opts;
    opts.extra_roots = {kWorker};
    macky::LiftResult lifted = LiftForHybrid(pe, "leaf_imports", opts, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "leaf_imports", lifted.cpp_source);
    assert(call);
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u);
    const HybridRun native = RunHybrid(pe, call, entries, 0u);
    uint32_t d[4]{};
    std::memcpy(d, native.data.data(), sizeof(d));
    assert(d[0] == 0x55u && d[1] == 0x55u && d[2] == 0x77u && d[3] == 0x33u);
    assert(native.stats.interp_handoffs == 0u && native.stats.native_calls == 2u);
    assert(native.stats.import_calls == 11u); // main 7 (Enter, CreateThread, Sleep, SetErr, Leave, Wait, GetErr), worker 4
    assert(interp.data == native.data);
    // Same virtual clock as the full import path (MACKY_LEAF_IMPORTS=0 also gives 40). The interpreter
    // counts 38: lifted code counts the blocked attempts of the contended Enter differently.
    assert(interp.res.steps_executed == 38u && native.res.steps_executed == 40u);
    std::cout << "[test_x86_recomp] leaf imports from lifted code (contended critical section, per-thread last error) OK\n";
}

/**
 * Regression for the freeze at Sims2EP9.exe 0x024a003c (SecuROM byte spinlock: lock dec byte
 * [edx]; jns got; spin: cmp byte [edx], 0; pause; jle spin; jmp acquire). The main thread spins
 * on it in interpreted code that lifted code handed over (s.interp) while a worker owns the lock.
 * Before per-thread host stacks a nested run never switched threads, so the owner never ran again.
 */
void TestSpinlockUnderLiftedCode(const fs::path& dir) {
    constexpr uint32_t kSpin = 0x00401100u, kWorker = 0x00401180u;
    constexpr uint32_t kLock = kData + 0x20u, kOwned = kData + 0x24u;
    Asm a;
    a.Put({0xC6, 0x05}); a.U32(kLock); a.Put({0x01});         // mov byte [lock], 1 (free)
    a.Put({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00});               // lpThreadId, flags, param
    a.Put({0x68}); a.U32(kWorker);                            // push worker
    a.Put({0x6A, 0x00, 0x6A, 0x00});
    a.Put({0xFF, 0x15}); a.U32(kIat);                         // call [CreateThread]
    a.Call(kSpin);                                            // call spin (never ran: s.interp)
    a.Put({0xA3}); a.U32(kData + 4u);                         // mov [kData+4], eax
    const uint32_t main_end = a.at + 1;
    a.Put({0xC3});                                            // ret
    a.Org(kSpin);
    a.Put({0xBA}); a.U32(kLock);                              // mov edx, lock
    const uint32_t wait_owner = a.at;
    a.Put({0x80, 0x3D}); a.U32(kOwned); a.Put({0x00});        // cmp byte [owned], 0
    a.Put({0xF3, 0x90});                                      // pause
    Jump8(a, 0x74, wait_owner);                               // je wait_owner (until the worker holds it)
    const uint32_t acquire = a.at;
    a.Put({0xF0, 0xFE, 0x0A});                                // lock dec byte [edx]
    const uint32_t jns_at = a.at;
    a.Put({0x79, 0x00});                                      // jns got (patched below)
    const uint32_t spin = a.at;
    a.Put({0x80, 0x3A, 0x00});                                // cmp byte [edx], 0
    a.Put({0xF3, 0x90});                                      // pause
    Jump8(a, 0x7E, spin);                                     // jle spin
    Jump8(a, 0xEB, acquire);                                  // jmp acquire
    a.b[jns_at + 1 - kText] = static_cast<uint8_t>(a.at - (jns_at + 2));
    a.Put({0xA1}); a.U32(kData);                              // got: mov eax, [kData]
    a.Put({0xC6, 0x02, 0x01});                                // mov byte [edx], 1 (release)
    a.Put({0xC3});                                            // ret
    a.Org(kWorker);
    a.Put({0xBA}); a.U32(kLock);                              // mov edx, lock
    a.Put({0xF0, 0xFE, 0x0A});                                // lock dec byte [edx] (1 -> 0: taken)
    a.Put({0xC6, 0x05}); a.U32(kOwned); a.Put({0x01});        // mov byte [owned], 1
    a.Put({0xB9}); a.U32(10000u);                             // mov ecx, 10000
    a.Put({0x49, 0x75, 0xFD});                                // busy: dec ecx; jnz busy (several time slices)
    a.Put({0xC7, 0x05}); a.U32(kData); a.U32(0x55AAu);        // mov dword [kData], 0x55AA
    a.Put({0xC6, 0x02, 0x01});                                // mov byte [edx], 1 (release)
    a.Put({0x31, 0xC0, 0xC2, 0x04, 0x00});                    // xor eax, eax; ret 4
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"CreateThread"})));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, main_end);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "spinlock_nested", opts, entries);
    assert((entries == std::vector<uint32_t>{kText, kSpin}));
    LiftedCall call = LoadLiftedModule(dir, "spinlock_nested", lifted.cpp_source);
    assert(call);
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u);
    const HybridRun native = RunHybrid(pe, call, entries, 0u);
    uint32_t got = 0;
    std::memcpy(&got, native.data.data() + 4, 4);
    assert(got == 0x55AAu);
    assert(native.stats.native_calls == 1u && native.stats.interp_handoffs == 1u); // the spin ran nested
    assert(interp.data == native.data);
    std::cout << "[test_x86_recomp] SecuROM spinlock under lifted code (0x024a003c): nested interpreter switches threads, owner releases OK\n";
}

/**
 * A lifted loop with no import is preempted on its back-edge (MACKY_LX_PREEMPT) once the thread ran
 * kNativeSliceSteps, as a timer interrupt preempts it on Windows. Main spins natively on a flag that
 * a worker sets after Sleep(1). Guest threads are fibers on one host thread: before, the native loop
 * never gave the worker a turn and the run ended at its step budget (Sims 2: a loading thread kept
 * the 10 ms audio mixer off the CPU, so the music cut at track changes). Now it takes a few slices.
 */
void TestNativeLoopIsPreempted(const fs::path& dir) {
    constexpr uint32_t kWorker = 0x00401200u, kFlag = kData + 0x30u, kSpins = kData + 0x34u;
    auto call_iat = [](Asm& a, uint32_t i) { a.Put({0xFF, 0x15}); a.U32(kIat + 4u * i); };
    enum { kCreateThread, kSleep, kWait };
    Asm a;
    a.Put({0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00});               // lpThreadId, flags, param
    a.Put({0x68}); a.U32(kWorker);                            // push worker
    a.Put({0x6A, 0x00, 0x6A, 0x00});
    call_iat(a, kCreateThread);
    a.Put({0xA3}); a.U32(kData + 0x10u);                      // mov [kData+0x10], eax (worker handle)
    const uint32_t loop = a.at;
    a.Put({0xA1}); a.U32(kFlag);                              // loop: mov eax, [flag]
    a.Put({0x85, 0xC0});                                      // test eax, eax
    a.Put({0x75, 0x08});                                      // jnz out
    a.Put({0xFF, 0x05}); a.U32(kSpins);                       // inc dword [spins]
    Jump8(a, 0xEB, loop);                                     // jmp loop (no import in the loop)
    a.Put({0x6A, 0xFF});                                      // out: push INFINITE
    a.Put({0xFF, 0x35}); a.U32(kData + 0x10u);                // push [worker handle]
    call_iat(a, kWait);                                       // join
    a.Put({0xC3});                                            // ret
    a.Org(kWorker);
    a.Put({0x6A, 0x01}); call_iat(a, kSleep);                 // Sleep(1)
    a.Put({0xC7, 0x05}); a.U32(kFlag); a.U32(1u);             // mov dword [flag], 1
    a.Put({0x31, 0xC0, 0xC2, 0x04, 0x00});                    // xor eax, eax; ret 4
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"CreateThread", "Sleep", "WaitForSingleObject"})));

    std::vector<uint32_t> entries;
    macky::LiftOptions opts;
    opts.extra_roots = {kWorker};
    macky::LiftResult lifted = LiftForHybrid(pe, "native_preempt", opts, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    assert(lifted.preempt_points == 1u); // the jmp loop; the forward jnz has none
    assert(lifted.cpp_source.find("MACKY_LX_PREEMPT; goto") != std::string::npos);
    LiftedCall call = LoadLiftedModule(dir, "native_preempt", lifted.cpp_source);
    assert(call);
    for (auto policy : {macky::X86HybridExecutor::ClockPolicy::kDeterministic, macky::X86HybridExecutor::ClockPolicy::kWallSync}) {
        macky::X86HybridExecutor exec;
        exec.SetClockPolicy(policy);
        assert(exec.LoadPe(pe));
        exec.RegisterLiftedFunctions(call, entries);
        const macky::HybridRunResult res = exec.RunFromEntry(50000000);
        if (!res.error.empty()) std::cerr << "[test_x86_recomp] native preemption run: " << res.error << "\n";
        assert(res.halted_cleanly && res.error.empty());
        uint32_t flag = 0, spins = 0;
        assert(exec.ReadGuestU32(kFlag, flag) && exec.ReadGuestU32(kSpins, spins));
        const auto& st = exec.GetLiftedStats();
        assert(flag == 1u && spins > 0u);
        assert(st.slice_switches >= 1u && st.interp_handoffs == 0u);
        assert(res.steps_executed > macky::X86HybridExecutor::kNativeSliceSteps); // it spun at least one slice
        assert(res.steps_executed < 20u * macky::X86HybridExecutor::kNativeSliceSteps);
        std::cout << "[test_x86_recomp] native loop without imports preempted on its back-edge ("
                  << (policy == macky::X86HybridExecutor::ClockPolicy::kWallSync ? "wall" : "det") << "): "
                  << spins << " spins, " << st.slice_switches << " slice switches, " << res.steps_executed << " steps OK\n";
    }
}

/** Flat 4 GB guest space: committed ranges, NULL guard, TEB/PEB at their Windows VAs. */
void TestFlatGuestSpace() {
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32({0xC3})));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    uint32_t v = 0;
    assert(exec.ReadGuestU32(0x7FFDE018u, v) && v == 0x7FFDE000u);     // TEB.NtTib.Self
    assert(exec.ReadGuestU32(0x7FFDE030u, v) && v == 0x7FFDF000u);     // TEB.ProcessEnvironmentBlock
    assert(exec.ReadGuestU32(0x7FFDF008u, v) && v == pe.ImageBase()); // PEB.ImageBaseAddress
    uint8_t* teb = exec.TranslateGuestPtr(0x7FFDE000u, 0x4000u);
    uint8_t* image = exec.TranslateGuestPtr(pe.ImageBase());
    assert(teb && image && teb - image == static_cast<std::ptrdiff_t>(0x7FFDE000u - pe.ImageBase())); // one flat base
    assert(!exec.TranslateGuestPtr(0u) && !exec.TranslateGuestPtr(0xFFFCu, 4));      // NULL guard
    assert(!exec.TranslateGuestPtr(0x7FFDE000u, 0x4001u));                           // past the PEB pages
    assert(!exec.IsGuestRangeMapped(0x70000000u, 4) && !exec.ReadGuestU32(0x70000000u, v));
    std::cout << "[test_x86_recomp] flat 4 GB guest space (TEB/PEB, NULL guard, bounds) OK\n";
}

/**
 * MSVC SEH frame through fs: in lifted code, bit-exact against the interpreter:
 * fs:[0] read/link/unlink, fs:[0x18] (TEB self) and fs:[0x30] -> PEB.ImageBaseAddress.
 */
void TestLiftedFsSeh(const fs::path& dir) {
    Asm a;
    a.Put({0x64, 0xA1}); a.U32(0u);                     // mov eax, fs:[0]
    a.Put({0x50});                                      // push eax
    a.Put({0x64, 0x89, 0x25}); a.U32(0u);               // mov fs:[0], esp
    a.Put({0x64, 0x8B, 0x0D}); a.U32(0x18u);            // mov ecx, fs:[0x18]
    a.Put({0x89, 0x0D}); a.U32(kData);                  // mov [kData], ecx
    a.Put({0x64, 0x8B, 0x15}); a.U32(0u);               // mov edx, fs:[0]
    a.Put({0x89, 0x15}); a.U32(kData + 4u);             // mov [kData+4], edx
    a.Put({0x64, 0x8B, 0x1D}); a.U32(0x30u);            // mov ebx, fs:[0x30]
    a.Put({0x8B, 0x5B, 0x08});                          // mov ebx, [ebx+8]
    a.Put({0x89, 0x1D}); a.U32(kData + 8u);             // mov [kData+8], ebx
    a.Put({0x8B, 0x31});                                // mov esi, [ecx] (TEB via its self pointer)
    a.Put({0x89, 0x35}); a.U32(kData + 12u);            // mov [kData+12], esi
    a.Put({0x58});                                      // pop eax
    a.Put({0x64, 0xA3}); a.U32(0u);                     // mov fs:[0], eax
    a.Put({0x64, 0xA1}); a.U32(0u);                     // mov eax, fs:[0]
    a.Put({0xA3}); a.U32(kData + 16u);                  // mov [kData+16], eax
    a.Put({0xC3});                                      // ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x10u);
    uint32_t d[5]{};
    std::memcpy(d, interp.data.data(), sizeof(d));
    assert(d[0] == 0x7FFDE000u && d[2] == pe.ImageBase() && d[4] == 0xFFFFFFFFu);
    assert(d[1] == d[3] && d[1] == interp.res.final_cpu.regs[4] - 8u); // the frame pushed below the return address

    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "fs_seh", {}, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "fs_seh", lifted.cpp_source);
    assert(call);
    const HybridRun native = RunHybrid(pe, call, entries, 0x10u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0);
    AssertSameState(interp, native, "fs: SEH");
    std::cout << "[test_x86_recomp] lifted fs:[0] SEH link/unlink + fs:[0x18]/fs:[0x30] vs interpreter OK\n";
}

/**
 * Lifted code touching VirtualAlloc(0x70000000) memory through guest_mem + va, then
 * VirtualFree(MEM_RELEASE) + VirtualAlloc again at the same address reads zero.
 */
void TestLiftedHighVirtualAlloc(const fs::path& dir) {
    constexpr uint32_t kHigh = 0x70000000u;
    auto valloc = [](Asm& a) {
        a.Put({0x6A, 0x04});                            // push PAGE_READWRITE
        a.Put({0x68}); a.U32(0x3000u);                  // push MEM_COMMIT | MEM_RESERVE
        a.Put({0x68}); a.U32(0x10000u);                 // push 64 KB
        a.Put({0x68}); a.U32(kHigh);                    // push 0x70000000
        a.Put({0xFF, 0x15}); a.U32(kIat);               // call [VirtualAlloc]
    };
    Asm a;
    valloc(a);
    a.Put({0x89, 0xC6});                                // mov esi, eax
    a.Put({0xC7, 0x06}); a.U32(0xCAFEBABEu);            // mov dword [esi], 0xCAFEBABE
    a.Put({0xC7, 0x86}); a.U32(0xFFFCu); a.U32(0x11223344u); // mov dword [esi+0xFFFC], 0x11223344
    a.Put({0x8B, 0x06});                                // mov eax, [esi]
    a.Put({0x03, 0x86}); a.U32(0xFFFCu);                // add eax, [esi+0xFFFC]
    a.Put({0xA3}); a.U32(kData);                        // mov [kData], eax
    a.Put({0x89, 0x35}); a.U32(kData + 4u);             // mov [kData+4], esi
    a.Put({0x68}); a.U32(0x8000u);                      // push MEM_RELEASE
    a.Put({0x6A, 0x00});                                // push 0
    a.Put({0x56});                                      // push esi
    a.Put({0xFF, 0x15}); a.U32(kIat + 4u);              // call [VirtualFree]
    valloc(a);
    a.Put({0x8B, 0x00});                                // mov eax, [eax]
    a.Put({0xA3}); a.U32(kData + 8u);                   // mov [kData+8], eax
    a.Put({0xC3});                                      // ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"VirtualAlloc", "VirtualFree"})));
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x10u);
    uint32_t d[3]{};
    std::memcpy(d, interp.data.data(), sizeof(d));
    assert(d[0] == 0xCAFEBABEu + 0x11223344u && d[1] == kHigh && d[2] == 0u);

    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "high_valloc", {}, entries);
    assert(lifted.fallback_stubs == 0 && lifted.unsupported_opcodes.empty());
    LiftedCall call = LoadLiftedModule(dir, "high_valloc", lifted.cpp_source);
    assert(call);
    const HybridRun native = RunHybrid(pe, call, entries, 0x10u);
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0 && native.stats.import_calls == 3);
    AssertSameState(interp, native, "VirtualAlloc 0x70000000");
    std::cout << "[test_x86_recomp] lifted access to VirtualAlloc(0x70000000) + MEM_RELEASE re-zero vs interpreter OK\n";
}

} // namespace

/** Writes a LiftModule result to dir/name/, compiles every chunk warning-free and links name.dylib. */
fs::path BuildChunkedModule(const fs::path& dir, const std::string& name, const macky::LiftedModuleSources& mod) {
    const fs::path wd = dir / name;
    fs::create_directories(wd);
    std::ofstream(wd / "module_common.hpp") << mod.common_header;
    std::vector<std::string> units;
    for (size_t i = 0; i < mod.chunks.size(); ++i) units.push_back("chunk_" + std::to_string(i));
    units.push_back("dispatch");
    std::string link = "clang++ -shared -fPIC -o \"" + (wd / (name + ".dylib")).string() + "\"";
    for (size_t i = 0; i < units.size(); ++i) {
        const fs::path cpp = wd / (units[i] + ".cpp"), obj = wd / (units[i] + ".o");
        std::ofstream(cpp) << (i < mod.chunks.size() ? mod.chunks[i] : mod.dispatch_source);
        const std::string cc = "clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fPIC -fvisibility=hidden -I\"" + wd.string() +
                               "\" -c \"" + cpp.string() + "\" -o \"" + obj.string() + "\"";
        if (std::system(cc.c_str()) != 0) {
            std::cerr << "[test_x86_recomp] " << cpp << " did not compile\n";
            return {};
        }
        link += " \"" + obj.string() + "\"";
    }
    if (std::system(link.c_str()) != 0) return {};
    return wd / (name + ".dylib");
}

/**
 * Coverage recorded with a native module loses edges (Sims2EP9 slow phase: 3.3 M s.interp handoffs in a
 * switch of the regex matcher, 0.57 M in a vtable constructor). The lifter recovers them from the exe:
 * (1) every executed entry of a `jmp [4*reg + table]` switch table is a local target, not only observed
 * ijmp edges; (2) a function reached only by a stale `br` arrival that sits in a vtable (data section)
 * becomes a root; the same arrival without a vtable slot does not.
 */
void TestSwitchTablesAndOrphanVtableRoots() {
    constexpr uint32_t kC0 = 0x00401040u, kC1 = 0x00401050u, kC2 = 0x00401060u, kTbl = 0x00401100u;
    constexpr uint32_t kV = 0x00401200u, kNoVt = 0x00401220u, kSlot = 0x004031C0u;
    // No edge at all (an AddRef only native code called): root if a data dword names it.
    constexpr uint32_t kSilent = 0x00401240u, kSilentNoVt = 0x00401260u;
    // Callbacks passed as `push offset fn`: root only if that push ran.
    constexpr uint32_t kPush = 0x004012A0u, kPushDead = 0x004012B0u, kCb = 0x004012C0u, kCbDead = 0x004012E0u;
    Asm a;
    a.Put({0x8B, 0x44, 0x24, 0x04});                            // mov eax, [esp+4]
    a.Put({0x83, 0xF8, 0x02});                                  // cmp eax, 2
    a.Put({0x77, 0x07});                                        // ja end
    a.Put({0xFF, 0x24, 0x85}); a.U32(kTbl);                     // jmp [4*eax + kTbl]
    const uint32_t entry_end = a.at;
    a.Put({0xC3});                                              // end: ret
    for (uint32_t c : {kC0, kC1, kC2}) {
        a.Org(c);
        a.Put({0xB8}); a.U32(c & 0xFFu); a.Put({0xC3});         // mov eax, imm; ret
    }
    a.Org(kTbl);
    a.U32(kC0); a.U32(kC1); a.U32(kC2); a.U32(0x12345678u);     // the table ends at a non-code value
    for (uint32_t v : {kV, kNoVt}) {
        a.Org(v);
        a.Put({0xB8}); a.U32(7u); a.Put({0xC3});
    }
    for (uint32_t v : {kSilent, kSilentNoVt, kCb, kCbDead}) {
        a.Org(v);
        a.Put({0x66, 0xFF, 0x41, 0x08, 0xC3});                  // inc word [ecx+8]; ret
    }
    a.Org(kPush); a.Put({0x68}); a.U32(kCb); a.Put({0x58, 0xC3});         // push kCb; pop eax; ret
    a.Org(kPushDead); a.Put({0x68}); a.U32(kCbDead); a.Put({0x58, 0xC3}); // never ran
    std::vector<uint8_t> bytes = BuildPe32(a.b, {"MackyMix"});
    WriteU32(bytes, 0x9C0, kV); // vtable slot in .idata (no other section is data)
    WriteU32(bytes, 0x9C4, kSilent);
    WriteU32(bytes, 0x9C8, kC1); // a block of the entry function that data also names (forwarding thunk)
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end + 1);
    for (uint32_t c : {kC0, kC1, kC2}) MarkRange(cov, c, c + 6);
    MarkRange(cov, kV, kV + 6);
    MarkRange(cov, kNoVt, kNoVt + 6);
    cov.MarkExecuted(kSilent); cov.MarkExecuted(kSilent + 4);
    cov.MarkExecuted(kSilentNoVt); cov.MarkExecuted(kSilentNoVt + 4);
    for (uint32_t v : {kCb, kCbDead}) { cov.MarkExecuted(v); cov.MarkExecuted(v + 4); }
    cov.MarkExecuted(kPush); cov.MarkExecuted(kPush + 5); cov.MarkExecuted(kPush + 6);
    assert(cov.ParseEdges("ijmp 401009 401050\nbr 401000 401200\nbr 401000 401220\n"));
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.native_import_bindings = false;
    macky::X86StaticLifter lifter;
    const macky::LiftedModuleSources mod = lifter.LiftModule(pe, {kText}, opts, 250);
    assert(mod.success);
    const macky::X86FunctionCfg& fn = mod.cfg.functions.at(kText);
    for (uint32_t c : {kC0, kC1, kC2}) { // C0 and C2 have no ijmp edge
        assert(fn.blocks.count(c) && fn.blocks.at(c).end != macky::X86BlockEnd::Fallback);
    }
    assert(mod.cfg.functions.count(kV) && !mod.cfg.functions.count(kNoVt));
    assert(mod.cfg.functions.count(kSilent) && !mod.cfg.functions.count(kSilentNoVt));
    assert(mod.cfg.functions.count(kC1) && !mod.cfg.functions.count(kC0) && !mod.cfg.functions.count(kC2));
    assert(mod.cfg.functions.count(kCb) && !mod.cfg.functions.count(kCbDead));
    std::cout << "[test_x86_recomp] switch-table cases and vtable roots recovered from the exe OK\n";
}

/**
 * macky_recomp's path: the end-to-end program lifted as a chunked module (one function per
 * translation unit), linked into a .dylib and loaded by X86HybridExecutor::LoadLiftedModule;
 * lift_ranges keeps code outside the allowed range out of the module.
 */
void TestChunkedModule(const fs::path& dir) {
    constexpr uint32_t kF2 = 0x00401060u, kF3 = 0x00401080u;
    Asm a; // same program as TestHybridEndToEnd: result 120
    a.Put({0x6A, 0x09, 0x6A, 0x07});
    a.Put({0xFF, 0x15}); a.U32(kIat);
    a.Put({0x89, 0xC3, 0x6A, 0x05});
    a.Call(kF2);
    a.Put({0x83, 0xC4, 0x04, 0x01, 0xD8});
    a.Put({0xA3}); a.U32(kData);
    const uint32_t entry_end = a.at + 1;
    a.Put({0xC3});
    a.Org(kF2);
    a.Put({0x8B, 0x44, 0x24, 0x04, 0x8D, 0x0C, 0x40, 0x51, 0x50});
    a.Call(kF3);
    a.Put({0x59, 0x01, 0xC8, 0xC3});
    a.Org(kF3);
    a.Put({0x8B, 0x44, 0x24, 0x04, 0x0F, 0xAF, 0xC0, 0x40});
    const uint32_t f3_end = a.at + 3;
    a.Put({0xC2, 0x04, 0x00});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyMix"})));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    MarkRange(cov, kF3, f3_end);
    cov.AddEdge(macky::CoverageEdgeKind::Call, kF2 + 9u, kF3);
    // A blocked import retried at its CALL, as older recorders wrote it: not a function entry.
    assert(cov.ParseEdges("icall 401002 401002\n") && cov.SkippedEdgeLines() == 1);
    assert(cov.CalledFunctions() == std::set<uint32_t>{kF3});
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.native_import_bindings = false;
    macky::X86StaticLifter lifter;

    const macky::LiftedModuleSources mod = lifter.LiftModule(pe, {kText, kF3}, opts, 1);
    assert(mod.success && mod.chunks.size() == 3); // entry, f2 (interpreter stub), f3
    assert((mod.entries == std::vector<uint32_t>{kText, kF3}));
    assert(mod.common_header.find("namespace macky_module") != std::string::npos);
    const fs::path dylib = BuildChunkedModule(dir, "chunked", mod);
    assert(!dylib.empty());

    auto setup_with = [&](const fs::path& module, bool expect_ok) {
        return [module, expect_ok](macky::X86HybridExecutor& exec) {
            exec.RegisterImportHandler("MackyMix", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
                uint32_t x = 0, y = 0;
                if (!ex.Pop32(cpu, x) || !ex.Pop32(cpu, y)) return false;
                cpu.regs[0] = x * 10u + y;
                return true;
            });
            if (module.empty()) return;
            std::string err;
            const bool ok = exec.LoadLiftedModule(module.string(), err);
            if (ok != expect_ok) std::cerr << "[test_x86_recomp] LoadLiftedModule: " << err << "\n";
            assert(ok == expect_ok && (ok ? err.empty() : !err.empty()));
            assert(exec.LiftedFunctionCount() == (ok ? 2u : 0u));
        };
    };
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0u, setup_with({}, true));
    const HybridRun native = RunHybrid(pe, nullptr, {}, 0u, setup_with(dylib, true));
    assert(native.res.final_cpu.regs[0] == 120u);
    assert(native.stats.native_calls == 2 && native.stats.interp_handoffs == 1 && native.stats.import_calls == 1);
    AssertSameState(interp, native, "chunked module");

    // A complement: the base has only f3 and the complement adds the entry and f2, whose call to f3 goes straight
    // to the base module. Nothing is in both, no handoff to the interpreter, same guest state.
    {
        macky::LiftOptions whole;
        whole.native_import_bindings = false;
        whole.lift_ranges = {{kF3, f3_end}};
        const macky::LiftedModuleSources base = lifter.LiftModule(pe, {kF3}, whole, 250);
        assert(base.success && base.entries == std::vector<uint32_t>{kF3});
        assert(base.dispatch_source.find("set_base") == std::string::npos);
        whole.lift_ranges.clear();
        whole.base_entries = base.entries;
        const macky::LiftedModuleSources extra = lifter.LiftModule(pe, {kText, kF3}, whole, 250);
        assert(extra.success && (extra.entries == std::vector<uint32_t>{kText, kF2}));
        const fs::path base_lib = BuildChunkedModule(dir, "complement_base", base);
        const fs::path extra_lib = BuildChunkedModule(dir, "complement_extra", extra);
        assert(!base_lib.empty() && !extra_lib.empty());
        const HybridRun both = RunHybrid(pe, nullptr, {}, 0u, [&](macky::X86HybridExecutor& exec) {
            setup_with({}, true)(exec);
            std::string err;
            assert(!exec.LoadLiftedModule(extra_lib.string(), err) && !err.empty() && exec.LiftedFunctionCount() == 0); // no base yet
            assert(exec.LoadLiftedModule(base_lib.string(), err) && exec.LiftedFunctionCount() == 1);
            assert(exec.LoadLiftedModule(extra_lib.string(), err) && exec.LiftedFunctionCount() == 3);
        });
        assert(both.res.final_cpu.regs[0] == 120u);
        assert(both.stats.interp_handoffs == 0 && both.stats.native_calls == 1);
        AssertSameState(interp, both, "complement module");
    }

    // Another executable (one byte of code differs): the module is refused, the run stays interpreted.
    std::vector<uint8_t> other_text = a.b;
    other_text[1] = 0x08; // push 8
    macky::PeImage other;
    assert(other.LoadFromBytes(BuildPe32(other_text, {"MackyMix"})));
    const HybridRun refused = RunHybrid(other, nullptr, {}, 0u, setup_with(dylib, false));
    assert(refused.res.final_cpu.regs[0] == 119u && refused.stats.native_calls == 0); // 78 + 41

    // lift_ranges: only the entry function's bytes; f3 is never discovered.
    macky::LiftOptions ranged = opts;
    ranged.lift_ranges = {{kText, kF2}};
    const macky::LiftedModuleSources only_entry = lifter.LiftModule(pe, {kText, kF3}, ranged, 250);
    assert(only_entry.success && only_entry.cfg.functions.size() == 1 && only_entry.chunks.size() == 1);
    assert((only_entry.entries == std::vector<uint32_t>{kText}));
    std::cout << "[test_x86_recomp] chunked module (LiftModule -> per-chunk clang++ -> .dylib -> LoadLiftedModule, ABI/image checks, lift_ranges) OK\n";
}

/**
 * Sims 2 (Sims2EP9.exe, 2026-11-29): a coverage run with a native module recorded "call 40f318
 * 428a86". The interpreter logged 0x40f318 (`call 0x4076ae`), ran that whole function as ARM64 and
 * next saw the caller's return address 0x428a86 (after `call 0x40f318` at 0x428a81, inside
 * 0x4288c6). The recompiler took 0x428a86 as a function root; the interpreter, back in 0x4288c6,
 * entered it as a function with frame_esp on a saved register, its s.interp wrote the sentinel
 * there (edi = 0xdeae000c after `pop edi`) and the final `leave; ret` popped the outer frame's
 * sentinel: "Guest returned past a lifted native frame".
 *
 * Same shape here: E (native) calls C (uncovered, interpreted); C calls F (native), returns to R
 * and R jumps to uncovered L (`mov eax, esi; pop esi; ret`).
 */
void TestReturnAddressIsNotARoot(const fs::path& dir) {
    constexpr uint32_t kC = 0x00401040u, kR = 0x0040104Bu, kL = 0x00401050u, kF = 0x00401080u, kG = 0x004010A0u;
    Asm a;
    a.Call(kC);                   // E: call C
    a.Put({0xA3}); a.U32(kData);  //    mov [kData], eax
    const uint32_t entry_end = a.at + 1;
    a.Put({0xC3});
    a.Org(kC);
    a.Put({0x56, 0xBE, 0x05, 0x00, 0x00, 0x00}); // C: push esi; mov esi, 5
    a.Call(kF);                                  //    call F
    assert(a.at == kR);
    a.Put({0xEB, int(kL - (kR + 2))});           // R: jmp L
    a.Org(kL);
    a.Put({0x89, 0xF0, 0x5E, 0xC3});             // L: mov eax, esi; pop esi; ret
    a.Org(kF);
    a.Call(kG);                                  // F: call G (first byte E8, like 0x40f318)
    a.Put({0xC3});
    a.Org(kG);
    a.Put({0xC3});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyMix"})));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    MarkRange(cov, kR, kR + 2);
    MarkRange(cov, kF, kF + 6);
    MarkRange(cov, kG, kG + 1);
    // Real arrivals, then what the old recorder wrote after F ran natively: the kind comes from
    // F's first byte (E8 -> call; an `FF /2` first instruction would have written icall).
    assert(cov.ParseEdges("call 401000 401040\ncall 401046 401080\ncall 401080 4010a0\n"
                          "call 401080 40104b\nicall 401080 40104b\nret 401085 40104b\n"));
    assert(cov.CalledFunctions().count(kR) == 1);
    std::vector<uint32_t> bogus_roots{kText};
    for (uint32_t f : cov.CalledFunctions()) bogus_roots.push_back(f);

    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.seed_from_coverage = false;
    opts.native_import_bindings = false;
    macky::X86StaticLifter lifter;
    auto run_module = [&](const std::vector<uint32_t>& roots, const std::string& name) {
        const macky::LiftedModuleSources mod = lifter.LiftModule(pe, roots, opts, 250);
        assert(mod.success);
        const fs::path dylib = BuildChunkedModule(dir, name, mod);
        assert(!dylib.empty());
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        std::string err;
        assert(exec.LoadLiftedModule(dylib.string(), err));
        return std::make_pair(mod.entries, exec.RunFromEntry(200000));
    };

    // The old map: R is a root. Sims 2 died here ("Guest returned past a lifted native frame");
    // the runtime now survives it (R entered by a RET: frames left without returning through them
    // end at the innermost native call, LiftedAbandon), but R must still not be a root.
    const auto [bad_entries, bad] = run_module(bogus_roots, "false_root");
    assert(std::find(bad_entries.begin(), bad_entries.end(), kR) != bad_entries.end());
    assert(bad.halted_cleanly && bad.error.empty() && bad.final_cpu.regs[0] == 5u);

    // The cleanup drops both impossible calls (the ret edge stays: it is a real arrival).
    assert(cov.DropImpossibleCalls(pe) == 2);
    assert(cov.SkippedEdgeLines() == 2 && cov.Edges().size() == 4);
    assert((cov.CalledFunctions() == std::set<uint32_t>{kC, kF, kG}));
    assert(cov.DropImpossibleCalls(pe) == 0);
    std::vector<uint32_t> roots{kText};
    for (uint32_t f : cov.CalledFunctions()) roots.push_back(f);
    const auto [entries, good] = run_module(roots, "no_false_root");
    assert((entries == std::vector<uint32_t>{kText, kF, kG}));
    if (!good.error.empty()) std::cerr << "[test_x86_recomp] run failed: " << good.error << "\n";
    assert(good.halted_cleanly && good.error.empty() && good.final_cpu.regs[0] == 5u);
    std::cout << "[test_x86_recomp] a callee's return address is not a function root (CoverageMap::DropImpossibleCalls) OK\n";
}

/**
 * SecuROM's relocated functions disguise calls and jumps (Sims2EP9.exe 0x1ec715d, 0x40fbb0,
 * 0x1ecbb81, 0x44ace0). Each form below is lifted as a native call or jump and runs bit-exact
 * against the interpreter with no s.interp at all:
 *   push R1; push F; ret; <junk>; R1:    call F returning to R1, F left in the dead slot
 *   push R2; jmp G                       call G returning to R2
 *   push R3; jmp [ptr]                   indirect call through a pointer, returning to R3
 *   push L; ret                          jmp L
 *   push X; push X; ret / X: push eax; mov eax, K; xchg eax, [esp]; add [esp+4], d; ret
 *                                        computed call of K returning right after that RET
 *   push 9; push 7; push R4; jmp [IAT]   import returning to R4
 */
void TestDifferentialPushTransfers(const fs::path& dir) {
    constexpr uint32_t kF = 0x00401100u, kG = 0x00401110u, kH = 0x00401120u, kK = 0x00401130u, kPtr = 0x00401200u;
    Asm a;
    a.Put({0xBE}); a.U32(kData);                                  // mov esi, kData
    const uint32_t p1 = a.at, r1 = p1 + 14;
    a.Put({0x68}); a.U32(r1);                                     // push R1
    a.Put({0x68}); a.U32(kF);                                     // push F
    const uint32_t p1_ret = a.at;
    a.Put({0xC3, 0x82, 0x97, 0xF6});                              // ret; junk (SecuROM pads with garbage)
    assert(a.at == r1);
    a.Put({0x89, 0x06});                                          // R1: mov [esi], eax
    const uint32_t r2 = a.at + 10;
    a.Put({0x68}); a.U32(r2);                                     // push R2
    a.Put({0xE9}); a.U32(kG - (a.at + 4));                        // jmp G
    assert(a.at == r2);
    a.Put({0x89, 0x46, 0x04});                                    // R2: mov [esi+4], eax
    const uint32_t r3 = a.at + 11, p3_jmp = a.at + 5;
    a.Put({0x68}); a.U32(r3);                                     // push R3
    a.Put({0xFF, 0x25}); a.U32(kPtr);                             // jmp [ptr] (ptr = H)
    assert(a.at == r3);
    a.Put({0x89, 0x46, 0x08});                                    // R3: mov [esi+8], eax
    const uint32_t l = a.at + 7;
    a.Put({0x68}); a.U32(l);                                      // push L
    a.Put({0xC3, 0xCC});                                          // ret; junk
    assert(a.at == l);
    a.Put({0x83, 0xC0, 0x01, 0x89, 0x46, 0x0C});                  // L: add eax, 1; mov [esi+12], eax
    const uint32_t x = a.at + 11;
    a.Put({0x68}); a.U32(x);                                      // push X
    a.Put({0x68}); a.U32(x);                                      // push X
    a.Put({0xC3});                                                // ret (== jmp X, X stays pushed)
    assert(a.at == x);
    a.Put({0x50});                                                // X: push eax
    a.Put({0xB8}); a.U32(kK);                                     //    mov eax, K
    a.Put({0x87, 0x04, 0x24});                                    //    xchg eax, [esp]
    const uint32_t y = x + 15;
    a.Put({0x83, 0x44, 0x24, 0x04, int(y - x)});                  //    add dword [esp+4], Y-X
    const uint32_t x_ret = a.at;
    a.Put({0xC3});                                                //    ret (to K, returning to Y)
    assert(a.at == y);
    a.Put({0x89, 0x46, 0x10});                                    // Y: mov [esi+16], eax
    const uint32_t r4 = a.at + 15;
    a.Put({0x6A, 0x09, 0x6A, 0x07});                              // push 9; push 7
    a.Put({0x68}); a.U32(r4);                                     // push R4
    a.Put({0xFF, 0x25}); a.U32(kIat);                             // jmp [MackyMix]
    assert(a.at == r4);
    a.Put({0x89, 0x46, 0x14});                                    // R4: mov [esi+20], eax
    const uint32_t entry_end = a.at + 1;
    a.Put({0xC3});
    a.Org(kF); a.Put({0xB8}); a.U32(0x11u); a.Put({0xC3});        // F: mov eax, 0x11; ret
    a.Org(kG); a.Put({0xB8}); a.U32(0x22u); a.Put({0xC3});        // G
    a.Org(kH); a.Put({0xB8}); a.U32(0x33u); a.Put({0xC3});        // H
    a.Org(kK); a.Put({0xB8}); a.U32(77u); a.Put({0xC3});          // K
    a.Org(kPtr); a.U32(kH);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b, {"MackyMix"})));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    for (uint32_t f : {kF, kG, kH, kK}) MarkRange(cov, f, f + 6);
    char edges[512];
    std::snprintf(edges, sizeof(edges), "ret %x %x\nret %x %x\nret %x %x\nret %x %x\nijmp %x %x\nret %x %x\nret %x %x\n",
                  p1_ret, kF, kF + 5, r1, kG + 5, r2, kH + 5, r3, p3_jmp, kH, x_ret, kK, kK + 5, y);
    assert(cov.ParseEdges(edges));
    assert(cov.IsReturnArrival(r1) && cov.IsReturnArrival(y) && !cov.IsReturnArrival(r4));
    assert((cov.ReturnTargets(x_ret) == std::vector<uint32_t>{kK}));
    macky::LiftOptions opts;
    opts.coverage = &cov;
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "push_transfers", opts, entries);
    assert(lifted.fallback_stubs == 0);
    assert(lifted.push_transfers == 6); // P1, push/jmp, push/jmp [ptr], push L; ret, push X; ret, push/jmp [IAT]
    assert(lifted.call_like_returns == 1);
    assert((entries == std::vector<uint32_t>{kText, kF, kG, kH, kK}));
    LiftedCall call = LoadLiftedModule(dir, "push_transfers", lifted.cpp_source);
    assert(call);
    auto setup = [&](macky::X86HybridExecutor& exec) {
        exec.RegisterImportHandler("MackyMix", [](macky::HybridCpuState& cpu, macky::X86HybridExecutor& ex) -> bool {
            uint32_t p = 0, q = 0;
            if (!ex.Pop32(cpu, p) || !ex.Pop32(cpu, q)) return false; // stdcall
            cpu.regs[0] = p * 10u + q;
            return true;
        });
    };
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x20u, setup);
    const HybridRun native = RunHybrid(pe, call, entries, 0x20u, setup);
    const uint32_t expect[] = {0x11u, 0x22u, 0x33u, 0x34u, 77u, 79u};
    for (size_t i = 0; i < 6; ++i) {
        uint32_t v = 0;
        std::memcpy(&v, native.data.data() + 4 * i, 4);
        assert(v == expect[i]);
    }
    assert(native.stats.native_calls == 1 && native.stats.interp_handoffs == 0 && native.stats.import_calls == 1);
    AssertSameState(interp, native, "push/ret and push/jmp transfers");
    std::cout << "[test_x86_recomp] push/ret, push/jmp and computed-RET calls lifted natively, dead slots included OK\n";
}

/**
 * LiftOptions::verify_ranges: V (a relocated function) compares guest memory with the bytes it
 * was lifted from on every entry. Patched before the run, it executes in the interpreter, with the
 * patched code. W uses pushfd/popfd (SecuROM's VM stubs), so it is never lifted, and a callee
 * outside its range is not walked into V's body either.
 */
void TestVerifiedRanges(const fs::path& dir) {
    constexpr uint32_t kV = 0x00401100u, kW = 0x00401140u, kRange = 0x00401100u, kRangeEnd = 0x00401180u;
    Asm a;
    a.Call(kV);                                         // call V
    a.Put({0xA3}); a.U32(kData);                        // mov [kData], eax
    a.Call(kW);                                         // call W
    a.Put({0xA3}); a.U32(kData + 4);                    // mov [kData+4], eax
    const uint32_t entry_end = a.at + 1;
    a.Put({0xC3});
    a.Org(kV);
    a.Put({0xB8}); a.U32(0x1234u);                      // V: mov eax, 0x1234
    a.Put({0x83, 0xC0, 0x05, 0xC3});                    //    add eax, 5; ret
    a.Org(kW);
    a.Put({0x9C, 0xB8}); a.U32(0x99u);                  // W: pushfd; mov eax, 0x99
    a.Put({0x9D, 0xC3});                                //    popfd; ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    MarkRange(cov, kV, kV + 9);
    MarkRange(cov, kW, kW + 9);
    assert(cov.ParseEdges("call 401000 401100\ncall 40100a 401140\n"));
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.verify_ranges = {{kRange, kRangeEnd}};
    macky::X86StaticLifter lifter;
    const macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, {kText}, opts);
    assert(cfg.success && cfg.functions.count(kW));
    assert(cfg.functions.at(kW).blocks.at(kW).end == macky::X86BlockEnd::Fallback); // VM-like: interpreter only
    assert(cfg.functions.at(kV).blocks.at(kV).end != macky::X86BlockEnd::Fallback);
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "verified", opts, entries);
    assert(lifted.verified_functions == 1); // V (W has no lifted code left)
    assert(lifted.cpp_source.find("code_matches(mem, kCodeRuns_0x00401100") != std::string::npos);
    LiftedCall call = LoadLiftedModule(dir, "verified", lifted.cpp_source);
    assert(call);
    entries.erase(std::remove(entries.begin(), entries.end(), kW), entries.end()); // as LiftModule exports them

    // Unchanged bytes: V runs natively.
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x10u);
    const HybridRun native = RunHybrid(pe, call, entries, 0x10u);
    uint32_t v = 0, w = 0;
    std::memcpy(&v, native.data.data(), 4);
    std::memcpy(&w, native.data.data() + 4, 4);
    assert(v == 0x1239u && w == 0x99u);
    assert(native.stats.interp_handoffs == 1); // W only
    AssertSameState(interp, native, "verified, unchanged");

    // The game rewrote V's immediate: the lifted copy must not run.
    auto patch = [&](macky::X86HybridExecutor& exec) {
        const uint32_t imm = 0x00ABCDEFu;
        assert(exec.WriteGuestBytes(kV + 1, &imm, 4));
    };
    const HybridRun interp_p = RunHybrid(pe, nullptr, {}, 0x10u, patch);
    const HybridRun native_p = RunHybrid(pe, call, entries, 0x10u, patch);
    std::memcpy(&v, native_p.data.data(), 4);
    assert(v == 0x00ABCDF4u);
    assert(native_p.stats.interp_handoffs == 2); // V (bytes differ) and W
    AssertSameState(interp_p, native_p, "verified, patched");
    std::cout << "[test_x86_recomp] verify_ranges: lifted code checks its bytes on entry, VM-like code stays interpreted OK\n";
}

/**
 * The interpreter enters lifted code it reached by a jump, and SecuROM's VM leaves frames
 * without returning through them. A: `push 0x1234; jmp F` puts data where F's return address
 * would be; F hands its tail to the interpreter, which must read 0x1234 there, not a sentinel.
 * B: `push R; push T; ret` calls T (interpreted), which drops R and returns straight to main;
 * the interpreter finishes main, and the dropped host frames leave R back in its dead slot.
 * `pushed` = 0x1234, or an address in the code section that no call precedes: Sims2EP9.exe pushes a
 * record inside .securom, and the sentinel planted over it crashed the game when Families opened.
 */
void TestFramesWithoutReturnAddress(const fs::path& dir, uint32_t pushed, const std::string& module) {
    constexpr uint32_t kF = 0x00401100u, kA = 0x00401140u, kT = 0x00401180u, kR = 0x004011A0u;
    Asm a;
    a.Call(kA);                                         // call A
    a.Put({0xA3}); a.U32(kData + 4);                    // mov [kData+4], eax
    a.Put({0x68}); a.U32(pushed);                       // push data
    a.Put({0xE9}); a.U32(kF - (a.at + 4));              // jmp F (tail call with data on top)
    const uint32_t entry_end = a.at;
    a.Org(kF);
    a.Put({0x90});                                      // F: nop
    const uint32_t f_tail = a.at;
    a.Put({0x8B, 0x04, 0x24});                          //    mov eax, [esp]   (never ran per coverage)
    a.Put({0xA3}); a.U32(kData);                        //    mov [kData], eax
    a.Put({0x59, 0xC3});                                //    pop ecx; ret
    a.Org(kA);
    a.Put({0x68}); a.U32(kR);                           // A: push R
    a.Put({0x68}); a.U32(kT);                           //    push T
    const uint32_t a_ret = a.at;
    a.Put({0xC3});                                      //    ret
    a.Org(kT);
    a.Put({0x83, 0xC4, 0x04});                          // T: add esp, 4 (drops R)
    a.Put({0xB8}); a.U32(0x55u);                        //    mov eax, 0x55
    a.Put({0xC3});                                      //    ret (to main, past A)
    a.Org(kR);
    a.Put({0xB8}); a.U32(0x66u); a.Put({0xC3});         // R: mov eax, 0x66; ret (not reached here)
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));

    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, entry_end);
    MarkRange(cov, kF, f_tail);
    MarkRange(cov, kA, kA + 11);
    MarkRange(cov, kR, kR + 6);
    char edges[160];
    std::snprintf(edges, sizeof(edges), "call 401000 %x\nret %x %x\nret %x %x\n", kA, a_ret, kT, kR + 5, kR); // R seen on another run
    assert(cov.ParseEdges(edges));
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.extra_roots = {kF};
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, module, opts, entries);
    assert(lifted.push_transfers == 1);
    LiftedCall call = LoadLiftedModule(dir, module, lifted.cpp_source);
    assert(call);
    entries.erase(std::remove(entries.begin(), entries.end(), kT), entries.end()); // T's entry never ran: a stub
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x20u);
    const HybridRun native = RunHybrid(pe, call, entries, 0x20u);
    uint32_t got = 0, from_t = 0;
    std::memcpy(&got, native.data.data(), 4);
    std::memcpy(&from_t, native.data.data() + 4, 4);
    assert(got == pushed && from_t == 0x55u);
    // T; the rest of T once it drops R (pushed, not called: no sentinel, so the run ends there); F's tail
    assert(native.stats.interp_handoffs == 3);
    AssertSameState(interp, native, "frames without a return address");
    std::cout << "[test_x86_recomp] s.interp over data slots and frames left without RET (SecuROM VM) OK\n";
}

/**
 * A longjmp out of nested lifted frames, `iterations` times. main (interpreted) saves ESP and
 * calls X; X -> Y -> Z are lifted and call each other natively; Z calls W, which never ran per
 * coverage (an s.interp stub, like Sims2EP9's SecuROM stubs whose bytes changed at run time). W
 * restores main's ESP and jumps back into main's loop: the guest leaves X, Y, Z and W without a
 * RET, so the host frames of the native call (CallLifted, X, Y, Z, W, the s.interp hook, the
 * nested interpreter run) are dropped at once (LiftedAbandon). Sims 2's pet creator does this
 * ~10^5 times a second through SecuROM's stubs.
 */
struct LongjmpLoop {
    macky::PeImage pe;
    LiftedCall call = nullptr;
    std::vector<uint32_t> entries; // X, Y, Z (main and W stay in the interpreter)
};
constexpr uint32_t kLjX = 0x00401100u, kLjY = 0x00401140u, kLjZ = 0x00401180u, kLjW = 0x004011C0u;

LongjmpLoop BuildLongjmpLoop(const fs::path& dir, uint32_t iterations) {
    Asm a;
    const uint32_t loop = a.at;
    a.Put({0x89, 0x25}); a.U32(kData + 8u);             // loop: mov [kData+8], esp
    a.Put({0xB8}); a.U32(0x11u);                        //       mov eax, 0x11
    a.Call(kLjX);                                       //       call X (never returns here)
    a.Put({0xC7, 0x05}); a.U32(kData + 12u); a.U32(1u); //       mov dword [kData+12], 1
    const uint32_t cont = a.at;
    a.Put({0x01, 0x05}); a.U32(kData);                  // cont: add [kData], eax
    a.Put({0xFF, 0x05}); a.U32(kData + 4u);             //       inc dword [kData+4]
    a.Put({0x81, 0x3D}); a.U32(kData + 4u); a.U32(iterations); // cmp dword [kData+4], n
    a.Put({0x0F, 0x82}); a.U32(loop - (a.at + 4));      //       jb loop
    a.Put({0xC3});                                      //       ret
    const uint32_t main_end = a.at;
    a.Org(kLjX);
    a.Put({0x55, 0x89, 0xE5});                          // X: push ebp; mov ebp, esp
    a.Put({0x83, 0xC0, 0x01});                          //    add eax, 1
    a.Call(kLjY);                                       //    call Y
    a.Put({0x5D, 0xC3});                                //    pop ebp; ret
    const uint32_t x_end = a.at;
    a.Org(kLjY);
    a.Put({0x83, 0xC0, 0x02});                          // Y: add eax, 2
    a.Call(kLjZ);                                       //    call Z
    a.Put({0xC3});                                      //    ret
    const uint32_t y_end = a.at;
    a.Org(kLjZ);
    a.Put({0x83, 0xC0, 0x04});                          // Z: add eax, 4
    a.Call(kLjW);                                       //    call W
    a.Put({0xC3});                                      //    ret
    const uint32_t z_end = a.at;
    a.Org(kLjW);
    a.Put({0x8B, 0x25}); a.U32(kData + 8u);             // W: mov esp, [kData+8]   (longjmp)
    a.Put({0xE9}); a.U32(cont - (a.at + 4));            //    jmp cont
    LongjmpLoop l;
    assert(l.pe.LoadFromBytes(BuildPe32(a.b)));
    macky::CoverageMap cov;
    cov.Reset(l.pe.ImageBase(), l.pe.SizeOfImage());
    MarkRange(cov, kText, main_end);
    MarkRange(cov, kLjX, x_end);
    MarkRange(cov, kLjY, y_end);
    MarkRange(cov, kLjZ, z_end);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    macky::LiftResult lifted = LiftForHybrid(l.pe, "longjmp_loop", opts, l.entries);
    assert(lifted.fallback_stubs >= 1); // W
    l.call = LoadLiftedModule(dir, "longjmp_loop", lifted.cpp_source);
    assert(l.call);
    l.entries = {kLjX, kLjY, kLjZ};
    return l;
}

/** Correctness: the native run leaves frames like the interpreter, once per iteration. */
void TestLongjmpOutOfNestedLiftedFrames(const fs::path& dir) {
    constexpr uint32_t kIters = 50;
    const LongjmpLoop l = BuildLongjmpLoop(dir, kIters);
    const HybridRun interp = RunHybrid(l.pe, nullptr, {}, 0x20u);
    uint64_t steps_by_return = 0;
    for (const bool by_return : {true, false}) {
        const HybridRun native = RunHybrid(l.pe, l.call, l.entries, 0x20u, {}, by_return);
        uint32_t sum = 0, n = 0, bad = 0;
        std::memcpy(&sum, native.data.data(), 4);
        std::memcpy(&n, native.data.data() + 4, 4);
        std::memcpy(&bad, native.data.data() + 12, 4);
        assert(n == kIters && bad == 0 && sum == kIters * 0x18u);
        assert(native.stats.native_calls == kIters && native.stats.interp_handoffs == kIters);
        // By return: the hook hands kUnwindEip back and X, Y, Z, W return one by one; no host throw.
        assert(native.stats.abandon_returns == (by_return ? kIters : 0u));
        assert(native.stats.abandon_throws == (by_return ? 0u : kIters));
        if (by_return) steps_by_return = native.res.steps_executed;
        assert(native.res.steps_executed == steps_by_return); // same virtual clock both ways
        AssertSameState(interp, native, by_return ? "longjmp out of lifted frames (return)" : "longjmp out of lifted frames (throw)");
    }
    std::cout << "[test_x86_recomp] longjmp out of nested lifted frames x" << kIters << ", by return and by host throw OK\n";
}

/**
 * Bench (prints, asserts nothing about time): host µs per iteration of the longjmp loop, i.e.
 * one native call that the guest abandons plus a dozen interpreted steps. MACKY_BENCH_UNWIND_N
 * sets the iterations (default 20000).
 */
void BenchUnwindOutOfLiftedFrames(const fs::path& dir) {
    uint32_t iters = 20000;
    if (const char* e = std::getenv("MACKY_BENCH_UNWIND_N")) iters = static_cast<uint32_t>(std::strtoul(e, nullptr, 0));
    const LongjmpLoop l = BuildLongjmpLoop(dir, iters);
    for (const bool by_return : {false, true}) {
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(l.pe));
        exec.SetUnwindByReturn(by_return);
        exec.RegisterLiftedFunctions(l.call, l.entries);
        const auto t0 = std::chrono::steady_clock::now();
        const macky::HybridRunResult r = exec.RunFromEntry(0);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        assert(r.halted_cleanly && r.error.empty());
        const auto& st = exec.GetLiftedStats();
        assert(st.native_calls == iters);
        std::printf("[bench_unwind] %s: %u guest longjmps out of 4 lifted frames, %.2f us each "
                    "(abandon: %llu returns, %llu host throws)\n",
                    by_return ? "by return " : "host throw", iters, us / iters,
                    static_cast<unsigned long long>(st.abandon_returns), static_cast<unsigned long long>(st.abandon_throws));
    }
}

/**
 * A nested run reaches an outer run's sentinel (OuterSentinelReturn), across native frames, the
 * way _EH_prolog3 / SecuROM's VM move a return address around:
 *   main (interp) -> X (lifted) -> W1 (s.interp: sentinel S1 on its return slot A1)
 *   W1: saves A1, pops its return address into ecx, calls P (lifted, CallLifted from the nested
 *       run; P's return slot is A1 again) -> W2 (s.interp, sentinel S2)
 *   W2: esp = A1 (never above P's slot: no LiftedAbandon), [A1] = ecx, ret -> pops the copy of S1.
 * W1, P and W2 are left without RET; the RunNested that planted S1 ends as if W1 had returned
 * and X goes on (stores eax, returns to main).
 */
void TestOuterSentinelAcrossLiftedFrames(const fs::path& dir) {
    constexpr uint32_t kX = 0x00401100u, kW1 = 0x00401140u, kP = 0x00401180u, kW2 = 0x004011C0u;
    Asm a;
    a.Call(kX);                                         // main: call X
    a.Put({0xA3}); a.U32(kData + 16u);                  //       mov [kData+16], eax
    a.Put({0xC3});                                      //       ret
    const uint32_t main_end = a.at;
    a.Org(kX);
    a.Put({0xB8}); a.U32(0x10u);                        // X: mov eax, 0x10
    a.Call(kW1);                                        //    call W1
    a.Put({0xA3}); a.U32(kData + 4u);                   //    mov [kData+4], eax
    a.Put({0x83, 0xC0, 0x01});                          //    add eax, 1
    a.Put({0xC3});                                      //    ret
    const uint32_t x_end = a.at;
    a.Org(kW1);
    a.Put({0x89, 0x25}); a.U32(kData + 8u);             // W1: mov [kData+8], esp   (A1)
    a.Put({0x59});                                      //     pop ecx (its return address, S1 natively)
    a.Call(kP);                                         //     call P (P's return slot: A1)
    a.Put({0xC7, 0x05}); a.U32(kData + 12u); a.U32(1u); //     mov dword [kData+12], 1 (never)
    a.Put({0xC3});                                      //     ret
    a.Org(kP);
    a.Put({0x55, 0x89, 0xE5});                          // P: push ebp; mov ebp, esp
    a.Call(kW2);                                        //    call W2
    a.Put({0x5D, 0xC3});                                //    pop ebp; ret
    const uint32_t p_end = a.at;
    a.Org(kW2);
    a.Put({0x8B, 0x25}); a.U32(kData + 8u);             // W2: mov esp, [kData+8]   (A1)
    a.Put({0x89, 0x0C, 0x24});                          //     mov [esp], ecx
    a.Put({0xB8}); a.U32(0x99u);                        //     mov eax, 0x99
    a.Put({0x31, 0xC9});                                //     xor ecx, ecx
    a.Put({0xC3});                                      //     ret (W1's return address: X)
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    MarkRange(cov, kText, main_end);
    MarkRange(cov, kX, x_end);
    MarkRange(cov, kP, p_end);
    macky::LiftOptions opts;
    opts.coverage = &cov;
    opts.extra_roots = {kP};
    std::vector<uint32_t> entries;
    macky::LiftResult lifted = LiftForHybrid(pe, "outer_sentinel", opts, entries);
    LiftedCall call = LoadLiftedModule(dir, "outer_sentinel", lifted.cpp_source);
    assert(call);
    entries = {kX, kP};
    const HybridRun interp = RunHybrid(pe, nullptr, {}, 0x20u);
    uint32_t got[5]{};
    std::memcpy(got, interp.data.data(), sizeof(got));
    assert(got[1] == 0x99u && got[3] == 0u && got[4] == 0x9Au);
    for (const bool by_return : {true, false}) {
        const HybridRun native = RunHybrid(pe, call, entries, 0x20u, {}, by_return);
        assert(native.stats.native_calls == 1 && // X; P never finished (its frame was left without RET)
               native.stats.interp_handoffs == 2 && native.stats.abandoned_frames == 1);
        assert(native.stats.outer_returns == (by_return ? 1u : 0u));
        assert(native.stats.outer_throws == (by_return ? 0u : 1u));
        assert(native.stats.abandon_returns == 0 && native.stats.abandon_throws == 0);
        AssertSameState(interp, native, by_return ? "outer sentinel (return)" : "outer sentinel (throw)");
    }
    std::cout << "[test_x86_recomp] return to an outer frame from nested lifted code (OuterSentinelReturn), by return and by host throw OK\n";
}

/**
 * A guest C++ throw (RaiseException 0xE06D7363 + MSVC-style catch: the outer handler calls
 * RtlUnwind, then restores ESP/EBP and jumps to the catch continuation in main) that crosses a
 * lifted frame. Same program as test_x86_hybrid's TestSehCatchThroughRtlUnwind: main 0x401000
 * (interpreted), inner 0x401032 (lifted), continuation 0x401080, handlers 0x401100 / 0x401180.
 *  - raise_lifted: inner calls RaiseException itself (s.import_call). The lifted body would go
 *    on after the import, so the abandon is still a host throw (counted as abandon_throws).
 *  - raise_interpreted: inner's raising tail never ran per coverage (s.interp): the abandon goes
 *    back by return.
 */
void TestGuestThrowAcrossLiftedFrame(const fs::path& dir) {
    const std::vector<uint8_t> code = {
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
        0x00, 0x00, 0xC3, 0xFF, 0x05, 0x54, 0x20, 0x40, 0x00, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    constexpr uint32_t kInner = 0x00401032u, kInnerRaise = 0x0040104Eu, kInnerEnd = 0x00401069u;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(code, {"RaiseException", "RtlUnwind"})));
    struct Run {
        macky::HybridRunResult res;
        macky::X86HybridExecutor::LiftedStats stats;
        std::vector<uint8_t> scratch; // 0x402000..0x402060: what the handlers and the catch wrote
    };
    auto run = [&](LiftedCall call, const std::vector<uint32_t>& entries, bool by_return) {
        macky::X86HybridExecutor exec;
        assert(exec.LoadPe(pe));
        exec.SetUnwindByReturn(by_return);
        if (call) exec.RegisterLiftedFunctions(call, entries);
        Run r;
        r.res = exec.RunFromEntry(200000);
        if (!r.res.error.empty()) std::cerr << "[test_x86_recomp] guest throw: " << r.res.error << "\n";
        assert(r.res.halted_cleanly && r.res.exit_eax == 0x600Du);
        r.stats = exec.GetLiftedStats();
        r.scratch.resize(0x60);
        assert(exec.ReadGuestBytes(0x00402000u, r.scratch.data(), r.scratch.size()));
        return r;
    };
    const Run interp = run(nullptr, {}, true);
    auto same = [&](const Run& n, const char* what) {
        if (n.scratch != interp.scratch || n.res.final_cpu.regs[4] != interp.res.final_cpu.regs[4] ||
            n.res.final_cpu.regs[5] != interp.res.final_cpu.regs[5]) {
            std::cerr << "[test_x86_recomp] guest throw differs from the interpreter: " << what << "\n";
            assert(false);
        }
    };
    for (const bool lifted_raise : {true, false}) {
        macky::CoverageMap cov;
        cov.Reset(pe.ImageBase(), pe.SizeOfImage());
        MarkRange(cov, kText, kInner);
        MarkRange(cov, kInner, lifted_raise ? kInnerEnd : kInnerRaise);
        macky::LiftOptions opts;
        opts.coverage = &cov;
        std::vector<uint32_t> entries;
        const std::string name = lifted_raise ? "raise_lifted" : "raise_interpreted";
        macky::LiftResult lifted = LiftForHybrid(pe, name, opts, entries);
        LiftedCall call = LoadLiftedModule(dir, name, lifted.cpp_source);
        assert(call);
        for (const bool by_return : {true, false}) {
            const Run native = run(call, {kInner}, by_return);
            assert(native.stats.native_calls == 1);
            const bool returns = by_return && !lifted_raise; // only an s.interp call site can return
            assert(native.stats.abandon_returns == (returns ? 1u : 0u));
            assert(native.stats.abandon_throws == (returns ? 0u : 1u));
            same(native, name.c_str());
        }
    }
    std::cout << "[test_x86_recomp] guest C++ throw across a lifted frame (SEH catch above it): import call site throws, s.interp returns OK\n";
}

/**
 * Static discovery with no coverage (macky_recomp --static): each source finds its function, a switch
 * case is a block (never a root) and the table length comes from the bounds check, a pointer into
 * garbage or into the middle of an instruction is rejected, and the lifter dispatches the cases.
 */
void TestStaticDiscovery() {
    Asm a;
    a.Put({0x68}); a.U32(0x00401040u);               // entry: push offset f_imm
    a.Put({0x58});                                   // pop eax
    a.Call(0x00401020u);                             // call f_called
    a.Put({0x6A, 0x01});                             // push 1
    a.Call(0x00401060u);                             // call f_switch
    a.Put({0x83, 0xC4, 0x04, 0xC3});                 // add esp, 4; ret
    a.Org(0x00401020u);
    a.Put({0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3});     // f_called: mov eax, 1; ret
    a.Org(0x00401030u);
    a.Put({0xB8, 0x02, 0x00, 0x00, 0x00, 0xC3});     // f_data (only a data pointer names it)
    a.Org(0x00401040u);
    a.Put({0xB8, 0x03, 0x00, 0x00, 0x00, 0xC3});     // f_imm (only `push offset` names it)
    a.Org(0x00401050u);
    a.Put({0x55, 0x8B, 0xEC, 0x5D, 0xC3});           // f_prologue: push ebp; mov ebp, esp; pop ebp; ret
    a.Org(0x00401060u);
    a.Put({0x8B, 0x44, 0x24, 0x04});                 // f_switch: mov eax, [esp+4]
    a.Put({0x83, 0xF8, 0x02});                       // cmp eax, 2
    a.Put({0x77, 0x2F});                             // ja 0x401098
    a.Put({0xFF, 0x24, 0x85}); a.U32(0x004010A0u);   // jmp [4*eax + table]
    a.Org(0x00401080u); a.Put({0xB8, 0x0A, 0x00, 0x00, 0x00, 0xC3}); // case 0
    a.Org(0x00401088u); a.Put({0xB8, 0x0B, 0x00, 0x00, 0x00, 0xC3}); // case 1
    a.Org(0x00401090u); a.Put({0xB8, 0x0C, 0x00, 0x00, 0x00, 0xC3}); // case 2
    a.Org(0x00401098u); a.Put({0x31, 0xC0, 0xC3});   // default: xor eax, eax; ret
    a.Org(0x004010A0u);
    a.U32(0x00401080u); a.U32(0x00401088u); a.U32(0x00401090u);
    a.U32(0x00401030u);                              // past the bound: not a case
    a.Org(0x004010C0u);
    a.Put({0xFF, 0xFF, 0xFF, 0xFF});                 // garbage
    std::vector<uint8_t> bytes = BuildPe32(a.b, {"MackyAdd"});
    // A data section (.idata here, RVA 0x3100..): a vtable-like pointer to f_data, one into garbage
    // and one into the middle of f_called's mov.
    WriteU32(bytes, 0x900, 0x00401030u);
    WriteU32(bytes, 0x904, 0x004010C0u);
    WriteU32(bytes, 0x908, 0x00401021u);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    assert(macky::X86JumpTableBound(pe, 0x00401069u) == 3u);

    const macky::StaticDiscoveryResult d = macky::DiscoverFunctions(pe);
    assert(d.success);
    using S = macky::FunctionSource;
    auto src = [&](uint32_t va) {
        auto it = d.functions.find(va);
        return it == d.functions.end() ? S::Count : it->second;
    };
    assert(src(0x00401000u) == S::Entry);
    assert(src(0x00401020u) == S::Call);
    assert(src(0x00401060u) == S::Call);
    assert(src(0x00401030u) == S::DataPointer);
    assert(src(0x00401040u) == S::Immediate);
    assert(src(0x00401050u) == S::Prologue);
    assert(src(0x00401080u) == S::Count && src(0x004010C0u) == S::Count && src(0x00401021u) == S::Count);
    assert(d.functions.size() == 6u);
    assert(d.switch_tables == 1u && d.switch_cases == 3u);
    assert(d.candidates_rejected >= 1u); // the garbage pointer

    // Joined with a coverage that knows one more function (a callback nothing above names).
    macky::CoverageMap cov;
    cov.Reset(pe.ImageBase(), pe.SizeOfImage());
    cov.MarkExecuted(0x004010B0u);
    cov.AddEdge(macky::CoverageEdgeKind::IndirectCall, 0x00401000u, 0x004010B0u);
    macky::StaticDiscoveryOptions dopt;
    dopt.coverage = &cov;
    const macky::StaticDiscoveryResult j = macky::DiscoverFunctions(pe, dopt);
    assert(j.coverage_functions == 1u && j.coverage_missed == 1u);
    assert(j.functions.count(0x004010B0u) && j.functions.at(0x004010B0u) == S::Coverage);

    // The lifter, with no coverage, takes the cases from the table and stops at the bound.
    macky::LiftOptions opts;
    macky::X86StaticLifter lifter;
    const macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, d.Roots(), opts);
    assert(cfg.success);
    const macky::X86FunctionCfg& sw = cfg.functions.at(0x00401060u);
    for (uint32_t c : {0x00401080u, 0x00401088u, 0x00401090u, 0x00401098u}) {
        assert(sw.blocks.count(c) && sw.blocks.at(c).end != macky::X86BlockEnd::Fallback);
    }
    assert(!sw.blocks.count(0x00401030u));
    assert(sw.fallback_blocks == 0u);
    std::cout << "[test_x86_recomp] static discovery (entry, call, data, immediate, prologue, switch bound, coverage join) OK\n";

    // SecuROM's stolen bytes: `jmp [slot]` (no import), junk, then the code its VM jumps back to.
    Asm r;
    r.Call(0x00401010u);                             // entry: call thunk
    r.Put({0xC3});                                   // ret
    r.Org(0x00401010u);
    r.Put({0xFF, 0x25}); r.U32(0x00403100u);         // jmp [0x403100]
    r.Put({0x84, 0xE2});                             // junk that decodes (test dl, ah) into the body
    r.Put({0x8B, 0x44, 0x24, 0x04, 0xC3});           // 0x401018: mov eax, [esp+4]; ret
    std::vector<uint8_t> rbytes = BuildPe32(r.b, {"MackyAdd"});
    WriteU32(rbytes, 0x900, 0x7F000000u);            // the slot: a stub outside the image
    macky::PeImage rpe;
    assert(rpe.LoadFromBytes(rbytes));
    const macky::StaticDiscoveryResult rd = macky::DiscoverFunctions(rpe);
    assert(rd.success);
    assert(rd.functions.count(0x00401018u) && rd.functions.at(0x00401018u) == S::Resume);
    assert(rd.functions.count(0x00401016u)); // the junk offset too: the file does not say which byte
    std::cout << "[test_x86_recomp] static discovery: resume points after SecuROM's jmp [slot] OK\n";
}

/** A lifted function entered below X86State::host_stack_guard hands its call to the interpreter. */
void TestHostStackGuard(const fs::path& dir) {
    Asm a;
    a.Put({0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3}); // mov eax, 1; ret
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildPe32(a.b)));
    macky::X86StaticLifter lifter;
    const macky::LiftResult lifted = lifter.LiftAtVa(pe, 0x00401000u, "guarded");
    assert(lifted.success);
    assert(lifted.cpp_source.find("< s.host_stack_guard") != std::string::npos);
    const std::string harness = R"(
#include <cassert>
#include <cstdint>
#include <vector>
static int g_interp_calls = 0;
static void FakeInterp(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp) {
    ++g_interp_calls;
    assert(eip == 0x00401000u);
    s.eax = 7u;
    s.esp = frame_esp;
    s.eip = s.pop32();
}
int main() {
    std::vector<uint8_t> mem(0x00200000u, 0);
    macky_lifted::X86State s;
    s.guest_mem = mem.data();
    s.esp = 0x00100000u;
    s.interp = &FakeInterp;
    s.push32(0xBEEFu);
    s.host_stack_guard = UINTPTR_MAX; // any host frame is below it
    assert(guarded_call(&s, 0x00401000u));
    assert(g_interp_calls == 1 && s.eax == 7u && s.eip == 0xBEEFu && s.esp == 0x00100000u);
    s.push32(0xBEEFu);
    s.host_stack_guard = 0;
    assert(guarded_call(&s, 0x00401000u));
    assert(g_interp_calls == 1 && s.eax == 1u && s.eip == 0xBEEFu);
    return 0;
}
)";
    assert(CompileAndRun(dir, "lifted_stack_guard", lifted.cpp_source, harness));
    std::cout << "[test_x86_recomp] host stack guard hands deep lifted calls to the interpreter OK\n";
}

int main() {
    auto pe_bytes = BuildSyntheticPe32();
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    assert(pe.Imports().size() == 3);
    assert(pe.ReadCStringAtVa(0x00402000u) == "C:\\data\\hello.txt");

    macky::X86StaticLifter lifter;
    macky::LiftResult lifted = lifter.LiftEntryFunction(pe, "recompiled_entry");
    assert(lifted.success);
    assert(lifted.wrapped_calls_resolved == 3);

    const fs::path temp_dir = fs::temp_directory_path() / ("macky_recomp_test_" + std::to_string(::getpid()));
    fs::remove_all(temp_dir);
    fs::create_directories(temp_dir / "game" / "Data");
    {
        std::ofstream f(temp_dir / "game" / "Data" / "Hello.txt", std::ios::binary);
        f << "MackyCore ARM64!";
    }

    const fs::path lifted_cpp = temp_dir / "lifted.cpp";
    {
        std::ofstream out(lifted_cpp);
        out << lifted.cpp_source << "\n"
            << "#include <cassert>\n"
            << "#include <cstring>\n"
            << "#include <iostream>\n"
            << "int main() {\n"
            << "    macky::Win32Vfs::Instance().SetGameRoot(\"" << (temp_dir / "game").string() << "\");\n"
            << "    std::vector<uint8_t> mem(0x00500000u, 0);\n"
            << "    const char path[] = \"C:\\\\data\\\\hello.txt\";\n"
            << "    std::memcpy(mem.data() + 0x00402000u, path, sizeof(path));\n"
            << "    uint32_t ret = recompiled_entry(mem.data(), 0x00100000u);\n"
            << "    assert(ret == 1);\n"
            << "    uint32_t bytes_read = 0;\n"
            << "    std::memcpy(&bytes_read, mem.data() + 0x00001080u, 4);\n"
            << "    assert(bytes_read == 16);\n"
            << "    assert(std::string(reinterpret_cast<const char*>(mem.data() + 0x00001000u), bytes_read) == \"MackyCore ARM64!\");\n"
            << "    return 0;\n"
            << "}\n";
    }

    const fs::path out_bin = temp_dir / "recompiled_test_bin";
    const std::string cmd =
        "clang++ -std=c++17 -O2 -I\"" + std::string(MACKY_SOURCE_DIR) + "/include\" "
        "\"" + lifted_cpp.string() + "\" "
        "\"" + std::string(MACKY_SOURCE_DIR) + "/src/win32_shims/win32_vfs.cpp\" "
        "-o \"" + out_bin.string() + "\" && \"" + out_bin.string() + "\"";

    const int rc = std::system(cmd.c_str());
    assert(rc == 0);

    // Test 2: CFG (call rel32, cmp + jne loop, test + jne) + x87 FPU stack
    {
        auto cfg_pe_bytes = BuildCfgX87Pe32();
        macky::PeImage cfg_pe;
        assert(cfg_pe.LoadFromBytes(cfg_pe_bytes));

        macky::LiftResult cfg_lifted = lifter.LiftEntryFunction(cfg_pe, "recompiled_cfg_x87");
        assert(cfg_lifted.success);
        assert(cfg_lifted.functions_lifted == 2);
        assert(cfg_lifted.cpp_source.find("label_0x00401044:") != std::string::npos);
        assert(cfg_lifted.cpp_source.find("goto label_0x00401044;") != std::string::npos);

        fs::create_directories(temp_dir);
        const fs::path cfg_cpp = temp_dir / "lifted_cfg_x87.cpp";
        {
            std::ofstream out(cfg_cpp);
            out << cfg_lifted.cpp_source << "\n"
                << "#include <cassert>\n"
                << "#include <cstring>\n"
                << "#include <vector>\n"
                << "int main() {\n"
                << "    std::vector<uint8_t> mem(0x00200000u, 0);\n"
                << "    uint32_t ret = recompiled_cfg_x87(mem.data(), 0x00100000u);\n"
                << "    float f = 0.0f;\n"
                << "    std::memcpy(&f, &ret, 4);\n"
                << "    assert(f == 11.0f);\n"
                << "    return 0;\n"
                << "}\n";
        }
        const fs::path cfg_bin = temp_dir / "recompiled_cfg_x87_bin";
        const std::string cfg_cmd =
            "clang++ -std=c++17 -O2 -I\"" + std::string(MACKY_SOURCE_DIR) + "/include\" "
            "\"" + cfg_cpp.string() + "\" "
            "\"" + std::string(MACKY_SOURCE_DIR) + "/src/win32_shims/win32_vfs.cpp\" "
            "-o \"" + cfg_bin.string() + "\" && \"" + cfg_bin.string() + "\"";
        const int cfg_rc = std::system(cfg_cmd.c_str());
        assert(cfg_rc == 0);
    }

    // Phases 2-3: coverage-driven CFG, interpreter fallback, indirect dispatch, imports, semantics.
    TestCoverageMap(temp_dir);
    TestBuildCfg();
    TestDispatchAndFallback(temp_dir);
    TestImportHook(temp_dir);
    TestSemantics(temp_dir);

    // Phases 4-5: hybrid native/interpreter execution and differential testing.
    TestHybridEndToEnd(temp_dir);
    TestChunkedModule(temp_dir);
    TestSwitchTablesAndOrphanVtableRoots();
    TestStaticDiscovery();
    TestHostStackGuard(temp_dir);
    TestReturnAddressIsNotARoot(temp_dir);
    TestDifferentialPushTransfers(temp_dir);
    TestVerifiedRanges(temp_dir);
    TestFramesWithoutReturnAddress(temp_dir, 0x1234u, "no_return_slot");
    TestFramesWithoutReturnAddress(temp_dir, 0x004011A2u, "code_section_data");
    TestLongjmpOutOfNestedLiftedFrames(temp_dir);
    TestOuterSentinelAcrossLiftedFrames(temp_dir);
    TestGuestThrowAcrossLiftedFrame(temp_dir);
    BenchUnwindOutOfLiftedFrames(temp_dir);
    TestDifferentialNative(temp_dir);
    TestDifferentialRegisterCache(temp_dir);
    TestDifferentialMmxSseConversions(temp_dir);
    TestLiftedCallThroughTrampoline(temp_dir);

    // Guest threads on their own host stacks: native code in every thread, switches under lifted frames.
    TestLiftedThreadsNativeWhileBlocked(temp_dir);
    TestLiftedLeafImports(temp_dir);
    TestSpinlockUnderLiftedCode(temp_dir);
    TestNativeLoopIsPreempted(temp_dir);

    // Flat 4 GB guest space: fs: (TEB/PEB) and high VirtualAlloc regions from lifted code.
    TestFlatGuestSpace();
    TestLiftedFsSeh(temp_dir);
    TestLiftedHighVirtualAlloc(temp_dir);

    fs::remove_all(temp_dir);
    std::cout << "[test_x86_recomp] Lifted " << lifted.instructions_lifted
              << " x86 instructions, resolved " << lifted.wrapped_calls_resolved
              << " IAT calls, plus CFG+x87 loop compiled & executed natively on ARM64.\n";
    return 0;
}
