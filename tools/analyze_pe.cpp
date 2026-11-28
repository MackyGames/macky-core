#include "macky/pe_loader.hpp"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: analyze_pe <path-to-pe32.exe>\n";
        return 1;
    }

    macky::PeImage pe;
    if (!pe.LoadFromFile(argv[1])) {
        std::cerr << "Failed to load PE32 image: " << argv[1] << "\n";
        return 1;
    }

    std::cout << "ImageBase: 0x" << std::hex << pe.ImageBase()
              << " | EntryPointVA: 0x" << pe.EntryPointVa()
              << " | SizeOfImage: 0x" << pe.SizeOfImage() << std::dec << "\n\n";

    std::cout << "Sections (" << pe.Sections().size() << "):\n";
    for (const auto& s : pe.Sections()) {
        std::cout << "  " << std::left << std::setw(10) << s.name
                  << " VA=0x" << std::hex << std::setw(8) << std::setfill('0') << (pe.ImageBase() + s.virtual_address)
                  << " VSize=0x" << std::setw(7) << s.virtual_size
                  << " RawSize=0x" << std::setw(7) << s.raw_size
                  << std::dec << std::setfill(' ') << "\n";
    }

    std::map<std::string, std::vector<std::string>> by_dll;
    for (const auto& imp : pe.Imports()) {
        by_dll[imp.dll_name].push_back(imp.function_name);
    }

    std::cout << "\nImports (" << pe.Imports().size() << " functions across " << by_dll.size() << " DLLs):\n";
    for (const auto& [dll, funcs] : by_dll) {
        std::cout << "  " << dll << ": " << funcs.size() << " functions";
        if (dll == "d3d9.dll" || dll == "dsound.dll" || dll == "winmm.dll" || dll == "steam_api.dll") {
            std::cout << " [";
            for (size_t i = 0; i < funcs.size(); ++i) {
                if (i > 0) std::cout << ", ";
                std::cout << funcs[i];
            }
            std::cout << "]";
        }
        std::cout << "\n";
    }

    // Quick scan of .text for IAT indirect calls (FF 15 <va32>) and x87 FPU opcodes (D8..DF)
    if (const auto* text = pe.FindSectionByName(".text")) {
        const uint32_t text_va = pe.ImageBase() + text->virtual_address;
        const uint8_t* code = pe.DataAtVa(text_va, text->raw_size);
        if (code) {
            size_t iat_calls_resolved = 0;
            size_t iat_calls_unresolved = 0;
            size_t x87_prefix_hits = 0;
            size_t rel_calls = 0;

            for (size_t i = 0; i + 6 <= text->raw_size; ++i) {
                if (code[i] == 0xFF && code[i + 1] == 0x15) {
                    uint32_t target_va = 0;
                    std::memcpy(&target_va, code + i + 2, 4);
                    if (pe.FindImportByIatVa(target_va)) {
                        ++iat_calls_resolved;
                    } else {
                        ++iat_calls_unresolved;
                    }
                } else if (code[i] == 0xE8) {
                    ++rel_calls;
                } else if (code[i] >= 0xD8 && code[i] <= 0xDF) {
                    ++x87_prefix_hits;
                }
            }

            std::cout << "\n.text static scan (" << text->raw_size << " bytes):\n"
                      << "  Resolved IAT calls (FF 15): " << iat_calls_resolved << "\n"
                      << "  Unresolved FF 15 patterns: " << iat_calls_unresolved << "\n"
                      << "  Candidate E8 relative calls: " << rel_calls << "\n"
                      << "  Candidate x87 bytes (0xD8..0xDF): " << x87_prefix_hits << "\n";
        }
    }

    return 0;
}
