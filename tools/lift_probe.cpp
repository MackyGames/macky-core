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

    // One CFG over every prologue root. Unsupported opcodes become interpreter stubs (what a real
    // hybrid build does), so LiftAtVa always "succeeds": count native vs fallback blocks instead.
    macky::X86StaticLifter lifter;
    macky::LiftOptions opts;
    opts.max_functions = std::max<size_t>(opts.max_functions, max_funcs * 4);
    const macky::X86ProgramCfg cfg = lifter.BuildCfg(pe, func_vas, opts);
    if (!cfg.success) {
        std::cerr << "CFG discovery failed: " << cfg.error << "\n";
        return 1;
    }

    size_t fully_native = 0, partial = 0, interp_only = 0;
    uint64_t native_insns = 0;
    std::map<macky::X86FallbackReason, size_t> stubs_by_reason;
    for (const auto& [va, fn] : cfg.functions) {
        for (const auto& [bva, b] : fn.blocks) {
            if (b.end == macky::X86BlockEnd::Fallback) ++stubs_by_reason[b.fallback_reason];
        }
        native_insns += fn.instruction_count;
        if (!std::binary_search(func_vas.begin(), func_vas.end(), va)) continue;
        const auto entry = fn.blocks.find(va);
        if (entry == fn.blocks.end() || entry->second.end == macky::X86BlockEnd::Fallback) ++interp_only;
        else if (fn.fallback_blocks == 0) ++fully_native;
        else ++partial;
    }

    const auto pct = [&](size_t n) { return func_vas.empty() ? size_t{0} : n * 100 / func_vas.size(); };
    std::cout << "Probed " << func_vas.size() << " MSVC prologues in .text (" << cfg.functions.size()
              << " functions with callees)\n"
              << "Fully native:      " << fully_native << " (" << pct(fully_native) << "%)\n"
              << "Native + fallback: " << partial << " (" << pct(partial) << "%)\n"
              << "Interpreter only:  " << interp_only << " (" << pct(interp_only) << "%)\n"
              << "Native instructions: " << native_insns << " | fallback stubs: unsupported "
              << stubs_by_reason[macky::X86FallbackReason::Unsupported] << ", interpreter-only "
              << stubs_by_reason[macky::X86FallbackReason::InterpreterOnly] << ", outside image "
              << stubs_by_reason[macky::X86FallbackReason::OutsideImage] << "\n\n";

    std::vector<std::pair<uint32_t, std::string>> ranked;
    for (const auto& [opcode, sites] : cfg.unsupported_opcodes) ranked.emplace_back(sites, opcode);
    std::sort(ranked.rbegin(), ranked.rend());
    std::cout << "Top unsupported opcodes (sites):\n";
    for (size_t i = 0; i < std::min<size_t>(20, ranked.size()); ++i) {
        std::cout << "  " << ranked[i].first << "x  " << ranked[i].second << "\n";
    }
    return 0;
}
