#include "macky/pe_loader.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_lifter.hpp"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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

} // namespace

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

    const fs::path temp_dir = fs::temp_directory_path() / "macky_recomp_test";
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

    fs::remove_all(temp_dir);
    std::cout << "[test_x86_recomp] Lifted " << lifted.instructions_lifted
              << " x86 instructions, resolved " << lifted.wrapped_calls_resolved
              << " IAT calls, plus CFG+x87 loop compiled & executed natively on ARM64.\n";
    return 0;
}
