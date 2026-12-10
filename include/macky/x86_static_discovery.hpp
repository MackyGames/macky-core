#pragma once

// Static discovery of the functions of a 32-bit PE, with no recorded coverage (macky_recomp --static).
//
// The mechanisms come from the daisy study (docs/daisy-estudio.md §1); the code is ours. A candidate
// address only becomes a function root after a speculative decode from it succeeds: every path
// decodes with the lifter's own decoder (X86DecodeShape), stays inside executable code, never
// starts in the middle of an instruction already decoded and ends in a ret, a jump, int3 padding or
// code already known.
//
// Sources, in the order they are tried (the first one that names a function keeps it):
//   entry        the PE entry point (trusted: decoded without the speculative checks)
//   export       exported functions (trusted)
//   call         targets of `call rel32` inside accepted code (trusted)
//   reloc        targets of base relocations that point into code (vtables, callbacks)
//   data         exe with no relocations: every aligned dword of a data section that points into code
//   immediate    `push offset fn` / `mov reg, offset fn` in accepted code, at a function-like start
//   slot         the dword a `jmp [abs32]` / `call [abs32]` in accepted code reads, as the file holds
//                it (SecuROM's thunks: .text `jmp [0x1eb8d8c]` -> .securom 0x1f2e7c0)
//   prologue     a compiler prologue (or the first byte after int3 padding, 16-aligned) right after
//                padding or a ret
//   gap          last: the first clean decode inside bytes still undecoded (code only SecuROM's lazy
//                slots reach, behind junk bytes): >= 3 instructions, ends in ret/jmp, no int3/hlt/out
//   coverage     call targets recorded by MACKY_COVERAGE that the static pass did not find
//
// Extra ranges (StaticDiscoveryOptions::extra_ranges, e.g. .securom) are only entered from known code:
// call and jump targets and slots. No data, immediate or prologue search runs there, since sections
// like SecuROM's mix functions with a VM and junk.
//
// Switch tables (`jmp [4*idx + table]`) add their cases as code but never as roots: a case label is a
// block of its function. Its table bytes are data from then on, so no later pass decodes them.

#include "macky/pe_loader.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace macky {

class CoverageMap;

enum class FunctionSource : uint8_t { Entry, Export, Call, Relocation, DataPointer, Immediate, Slot, Resume, Prologue, Gap, Coverage, Count };

const char* FunctionSourceName(FunctionSource s);

struct StaticDiscoveryOptions {
    /** Code ranges [begin, end) the discovery decodes and takes roots in (default: .text). */
    std::vector<std::pair<uint32_t, uint32_t>> code_ranges;
    bool use_data_pointers = true;
    bool use_immediates = true;
    bool use_prologues = true;
    bool use_slots = true;
    bool use_gaps = true;
    /** More code ranges, entered only by calls, jumps and slots from code already accepted. */
    std::vector<std::pair<uint32_t, uint32_t>> extra_ranges;
    /** Coverage to join: its call targets inside code_ranges become roots too (source Coverage). */
    const CoverageMap* coverage = nullptr;
    /** Instructions one speculative decode may visit before it is accepted as is. */
    uint32_t max_candidate_instructions = 20000;
};

struct StaticDiscoveryResult {
    bool success = false;
    std::string error;
    /** Function entry -> the source that first named it. */
    std::map<uint32_t, FunctionSource> functions;
    std::array<uint32_t, static_cast<size_t>(FunctionSource::Count)> by_source{};
    uint32_t candidates_tried = 0;    // speculative decodes run
    uint32_t candidates_rejected = 0; // ... that failed
    uint32_t switch_tables = 0;
    uint32_t switch_cases = 0;
    uint64_t code_bytes = 0;    // bytes of code_ranges
    uint64_t decoded_bytes = 0; // bytes inside decoded instructions
    uint64_t instructions = 0;
    uint64_t extra_code_bytes = 0;    // bytes of extra_ranges
    uint64_t extra_decoded_bytes = 0; // ... inside decoded instructions
    /** Coverage call targets inside code_ranges, and how many of them the static pass alone missed. */
    uint32_t coverage_functions = 0;
    uint32_t coverage_missed = 0;
    std::vector<uint32_t> coverage_missed_sample; // first few, for --explain

    std::vector<uint32_t> Roots() const; // sorted entries
};

StaticDiscoveryResult DiscoverFunctions(const PeImage& pe, const StaticDiscoveryOptions& options = {});

} // namespace macky
