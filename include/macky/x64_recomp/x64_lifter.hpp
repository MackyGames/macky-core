#pragma once

// Ahead-of-time x86-64 -> C++ (-> ARM64 with clang) for X64HybridExecutor (docs/x64-aot.md).
// Functions come from .pdata (RUNTIME_FUNCTION), the entry point, exports, TLS callbacks and
// `call rel32` targets. Integer GPR code and an SSE/AVX subset (legacy and VEX, 128 and 256 bits) are
// translated; any other instruction of known length runs in the interpreter through the `step` hook, and the
// code stays native after it.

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
    /** `lea reg, [rip+x]` targets in code outside the function as roots (function pointers passed as
     *  arguments: qsort comparators, thread starts), with the same checks as relocation targets. */
    bool follow_lea_targets = true;
    /** DIR64 base-relocation targets as roots: function pointers in vtables, `_initterm` tables and
     *  callback arrays (leaf functions with no .pdata that are never a `call rel32` target). Only targets in
     *  an executable section, not inside a .pdata function, whose speculative decode reaches a terminator
     *  without invalid opcodes. */
    bool use_relocs = true;
    /** Bytes to lift instead of `pe`'s file bytes (a decrypted-code snapshot laid over the file,
     *  macky/image_snapshot.hpp). Same image base and sections as `pe`. The module's identity
     *  (image base, ImageCodeHash) stays `pe`'s, so it still loads for that exe; per-function hashes are of
     *  these bytes, so the executor runs a function natively only once live memory holds them. */
    const Pe64Image* code_image = nullptr;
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
    uint32_t roots_from_lea = 0;     // ... found as RIP-relative lea targets (function pointers)
    uint32_t reloc_targets = 0;      // distinct DIR64 relocation targets inside executable sections
    uint32_t roots_from_relocs = 0;  // ... taken as new roots (use_relocs)
    uint32_t relocs_inside_pdata = 0;// ... rejected: inside a .pdata function (not its start)
    uint32_t relocs_not_code = 0;    // ... rejected: speculative decode hit invalid bytes / looked like data
    uint32_t functions = 0;          // functions translated
    uint32_t pdata_translated = 0;   // ... that start at a .pdata entry
    uint32_t inner_entries = 0;      // places inside a .pdata chunk that another chunk jumps to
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
    /** --explain: for each VA, the roots/functions that contain it, why it is or is not a root, and the
     *  translation of those functions (native / step hook / exits). Same root discovery as LiftModule. */
    static std::string Explain(const Pe64Image& pe, const X64LiftOptions& options, const std::vector<uint64_t>& vas);
};

} // namespace macky
