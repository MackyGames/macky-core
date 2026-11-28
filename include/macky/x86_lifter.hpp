#pragma once

#include "macky/pe_loader.hpp"

#include <cstdint>
#include <string>

namespace macky {

struct LiftResult {
    bool success = false;
    std::string cpp_source;
    std::string error;
    uint32_t instructions_lifted = 0;
    uint32_t wrapped_calls_resolved = 0;
    uint32_t functions_lifted = 0;
    uint32_t basic_blocks_discovered = 0;
};

/**
 * Minimal static x86 -> C++17 lifter (compiled ahead-of-time to ARM64).
 * Translates x86 instructions starting at PeImage::EntryPointVa() and binds
 * IAT calls (CreateFileA, ReadFile, CloseHandle, etc.) directly to macky:: shims.
 */
class X86StaticLifter {
public:
    LiftResult LiftEntryFunction(const PeImage& pe, const std::string& function_name = "recompiled_entry");
    LiftResult LiftAtVa(const PeImage& pe, uint32_t start_va, const std::string& function_name = "sub_entry");
};

} // namespace macky
