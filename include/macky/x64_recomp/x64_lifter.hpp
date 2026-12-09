#pragma once

// Ahead-of-time x86-64 -> C++ (-> ARM64 with clang) for X64HybridExecutor (docs/x64-aot.md).
// Functions come from .pdata (RUNTIME_FUNCTION), the entry point, exports, TLS callbacks and
// `call rel32` targets. Integer GPR code is translated; any other instruction of known length runs
// in the interpreter through the `step` hook, and the code stays native after it.

#include "macky/x64_recomp/pe64_loader.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace macky {

struct X64LiftOptions {
    /** .pdata functions as roots (the normal case). */
    bool use_pdata = true;
    /** Follow `call rel32` targets into code with no .pdata entry (leaf functions). */
    bool follow_calls = true;
    /** Extra roots (tests, tools). */
    std::vector<uint64_t> extra_roots;
    /** 0 = no limit. Roots are taken in address order. */
    size_t max_functions = 0;
    /** A function with more decoded instructions stays in the interpreter. */
    size_t max_instructions_per_function = 6000;   // bigger ones go to the interpreter: clang time grows faster than linearly
    size_t functions_per_chunk = 250;
};

struct X64LiftStats {
    uint32_t pdata_entries = 0;      // RUNTIME_FUNCTION entries in the exe
    uint32_t roots = 0;              // functions considered
    uint32_t roots_from_calls = 0;   // ... found as call targets with no .pdata
    uint32_t functions = 0;          // functions translated
    uint32_t pdata_translated = 0;   // ... that start at a .pdata entry
    uint32_t too_big = 0;            // left to the interpreter (max_instructions_per_function)
    uint32_t empty = 0;              // nothing decodable at the entry
    uint64_t instructions = 0;       // decoded instructions in translated functions
    uint64_t native = 0;             // ... translated to C++
    uint64_t stepped = 0;            // ... run by the interpreter through the step hook
    uint64_t exits = 0;              // unknown length / traps: leave to the interpreter
    uint64_t leaders = 0;            // native entries (block starts)
    uint64_t code_bytes = 0;         // bytes of executable sections
    uint64_t decoded_bytes = 0;      // bytes inside decoded instructions (each byte once)
    std::map<std::string, uint64_t> stepped_opcodes; // "0f 28" -> count
};

struct X64ModuleSources {
    bool success = false;
    std::string error;
    std::string common_header;           // RuntimePrelude()
    std::vector<std::string> chunks;     // chunk_N.cpp
    std::string dispatch_source;         // tables + extern "C" ABI
    X64LiftStats stats;
};

class X64Lifter {
public:
    static X64ModuleSources LiftModule(const Pe64Image& pe, const X64LiftOptions& options = {});
    /** Hash of RuntimePrelude(): modules built against another X64State are rejected. */
    static uint32_t ModuleAbiVersion();
    /** Image base + bytes of every executable section as mapped (min(raw, virtual) bytes). */
    static uint64_t ImageCodeHash(const Pe64Image& pe);
    static uint64_t HashBytes(const uint8_t* p, size_t n, uint64_t seed = 0x9E3779B97F4A7C15ull);
    static std::string RuntimePrelude();
};

} // namespace macky
