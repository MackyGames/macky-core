#include "macky/pe_loader.hpp"
#include "macky/x86_lifter.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: lift_probe <path-to-pe32.exe> [max_functions]\n";
        return 1;
    }

    const size_t max_funcs = (argc >= 3) ? static_cast<size_t>(std::atoi(argv[2])) : 200;

    macky::PeImage pe;
    if (!pe.LoadFromFile(argv[1])) {
        std::cerr << "Failed to load PE32: " << argv[1] << "\n";
        return 1;
    }

    const auto* text = pe.FindSectionByName(".text");
    if (!text) {
        std::cerr << "Missing .text section\n";
        return 1;
    }

    const uint32_t text_va = pe.ImageBase() + text->virtual_address;
    const uint8_t* code = pe.DataAtVa(text_va, text->raw_size);
    if (!code) {
        std::cerr << "Unable to map .text\n";
        return 1;
    }

    std::vector<uint32_t> func_vas;
    for (size_t i = 0; i + 3 <= text->raw_size && func_vas.size() < max_funcs; ++i) {
        // MSVC standard prologue: 55 8B EC (push ebp; mov ebp, esp)
        if (code[i] == 0x55 && code[i + 1] == 0x8B && code[i + 2] == 0xEC) {
            func_vas.push_back(text_va + static_cast<uint32_t>(i));
        }
    }

    macky::X86StaticLifter lifter;
    size_t ok_count = 0;
    size_t total_insns = 0;
    std::map<std::string, size_t> error_counts;

    for (uint32_t va : func_vas) {
        auto r = lifter.LiftAtVa(pe, va, "probe_fn");
        if (r.success) {
            ++ok_count;
            total_insns += r.instructions_lifted;
        } else {
            // Group by error prefix (e.g. "Unsupported x86 opcode 0x8b ...")
            std::string key = r.error;
            const auto at_pos = key.find(" at VA ");
            if (at_pos != std::string::npos) {
                key = key.substr(0, at_pos);
            }
            error_counts[key]++;
        }
    }

    std::cout << "Probed " << func_vas.size() << " MSVC functions in .text\n"
              << "Lifted completely: " << ok_count << " ("
              << (func_vas.empty() ? 0 : (ok_count * 100 / func_vas.size())) << "%)"
              << " | Total instructions lifted: " << total_insns << "\n\n";

    std::vector<std::pair<size_t, std::string>> ranked;
    ranked.reserve(error_counts.size());
    for (const auto& [msg, cnt] : error_counts) {
        ranked.emplace_back(cnt, msg);
    }
    std::sort(ranked.rbegin(), ranked.rend());

    std::cout << "Top missing opcodes / blockers:\n";
    for (size_t i = 0; i < std::min<size_t>(20, ranked.size()); ++i) {
        std::cout << "  " << ranked[i].first << "x  " << ranked[i].second << "\n";
    }
    return 0;
}
