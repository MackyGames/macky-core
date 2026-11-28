#pragma once

#include "macky/pe_loader.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace macky {

/** Edge kinds written by MACKY_COVERAGE (x86_hybrid.cpp, Coverage::Kind). Order matters. */
enum class CoverageEdgeKind : uint8_t {
    Branch = 0,        // "br": direct jmp / jcc taken
    Call = 1,          // "call": direct call rel32
    IndirectCall = 2,  // "icall": call r/m32
    IndirectJump = 3,  // "ijmp": jmp r/m32 (switch tables, thunks)
    Return = 4,        // "ret"
};

struct CoverageEdge {
    CoverageEdgeKind kind = CoverageEdgeKind::Branch;
    uint32_t from_va = 0; // VA of the instruction that left
    uint32_t to_va = 0;   // VA where execution arrived
    bool operator<(const CoverageEdge& o) const {
        if (kind != o.kind) return kind < o.kind;
        if (from_va != o.from_va) return from_va < o.from_va;
        return to_va < o.to_va;
    }
    bool operator==(const CoverageEdge& o) const {
        return kind == o.kind && from_va == o.from_va && to_va == o.to_va;
    }
};

/**
 * What the game really executed, as recorded by MACKY_COVERAGE=dir:
 *   dir/exec.bin   one bit per image byte (LSB first), set where an instruction started
 *   dir/edges.txt  "kind from to" (hex, no 0x) for every non-sequential arrival
 */
class CoverageMap {
public:
    /** Loads dir/exec.bin (required) and dir/edges.txt (optional). Replaces previous contents. */
    bool LoadFromDirectory(const std::string& dir, uint32_t image_base, uint32_t size_of_image,
                           std::string* error = nullptr);
    bool LoadFromDirectory(const std::string& dir, const PeImage& pe, std::string* error = nullptr);

    /** exec.bin contents; must be exactly (size_of_image + 7) / 8 bytes, like the recorder writes. */
    bool SetExecBits(std::vector<uint8_t> bits, uint32_t image_base, uint32_t size_of_image,
                     std::string* error = nullptr);
    /** edges.txt contents; appended (deduplicated). Unknown kinds are skipped and counted. */
    bool ParseEdges(const std::string& text, std::string* error = nullptr);

    /** Builders for tests and tools. MarkExecuted needs SetExecBits / Reset first. */
    void Reset(uint32_t image_base, uint32_t size_of_image);
    void MarkExecuted(uint32_t va);
    void AddEdge(CoverageEdgeKind kind, uint32_t from_va, uint32_t to_va);

    bool HasExecBits() const { return !bits_.empty(); }
    bool IsExecuted(uint32_t va) const;
    uint64_t ExecutedInstructionCount() const;
    uint32_t ImageBase() const { return image_base_; }
    uint32_t SizeOfImage() const { return size_of_image_; }
    const std::vector<CoverageEdge>& Edges() const { return edges_; }
    uint32_t SkippedEdgeLines() const { return skipped_edge_lines_; }

    /** Observed targets of the icall/ijmp at site_va, sorted. */
    std::vector<uint32_t> IndirectTargets(uint32_t site_va) const;
    /** Targets of call + icall edges: functions the game entered. */
    std::set<uint32_t> CalledFunctions() const;

private:
    void IndexEdges();

    uint32_t image_base_ = 0;
    uint32_t size_of_image_ = 0;
    std::vector<uint8_t> bits_;
    std::vector<CoverageEdge> edges_;               // sorted, unique
    std::multimap<uint32_t, uint32_t> indirect_;    // site -> target (icall + ijmp)
    uint32_t skipped_edge_lines_ = 0;
};

enum class X86BlockEnd : uint8_t {
    FallThrough,   // next block starts right after (split by a branch target)
    Jump,          // jmp rel
    CondJump,      // jcc / loop / jecxz
    IndirectJump,  // jmp r/m32: dispatch stub over observed targets, else interpreter
    Return,        // ret / ret imm16
    ImportJump,    // jmp [IAT] (import thunk): wrapped import, then return
    TailCall,      // control reaches another function's entry
    Fallback,      // hands the rest of the frame to the interpreter
};

enum class X86FallbackReason : uint8_t {
    None,
    Uncovered,       // coverage loaded and this address never ran
    Unsupported,     // opcode the lifter does not translate
    OutsideImage,    // target not in an executable section
    InterpreterOnly, // cpuid, rdtsc, int, hlt, ud2...: the interpreter owns them
};

struct X86BasicBlock {
    uint32_t start_va = 0;
    uint32_t end_va = 0; // exclusive; == start_va for stubs
    uint32_t instruction_count = 0;
    X86BlockEnd end = X86BlockEnd::FallThrough;
    X86FallbackReason fallback_reason = X86FallbackReason::None;
    bool covered = true; // start executed according to coverage (true when no coverage)
    std::vector<uint32_t> successors;
};

struct X86FunctionCfg {
    uint32_t entry_va = 0;
    bool covered = true;
    std::map<uint32_t, X86BasicBlock> blocks;
    std::set<uint32_t> direct_callees;      // call rel32 targets
    std::set<uint32_t> indirect_call_sites; // icall VAs
    std::set<uint32_t> indirect_jump_sites; // ijmp VAs
    uint32_t instruction_count = 0;
    uint32_t fallback_blocks = 0;
};

struct X86ProgramCfg {
    bool success = false;
    std::string error;
    uint32_t root_va = 0;
    std::map<uint32_t, X86FunctionCfg> functions;
    std::map<std::string, uint32_t> unsupported_opcodes; // "0f 31" -> sites
};

struct LiftOptions {
    /** When set (with exec bits), only executed code is lifted; the rest becomes interpreter stubs. */
    const CoverageMap* coverage = nullptr;
    /** Use call/icall targets from coverage as function roots (LiftProgram). */
    bool seed_from_coverage = true;
    /** Extra function roots (exports, vtables found by other tools). */
    std::vector<uint32_t> extra_roots;
    /** false: an unsupported opcode is an error (old behavior) instead of an interpreter stub. */
    bool fallback_on_unsupported = true;
    /**
     * true: a few imports (CreateFileA, ReadFile, CloseHandle) call macky:: directly (standalone
     * modules). false: every import goes through s.import_call, so a module run under
     * X86HybridExecutor shares the interpreter's shims and handle table.
     */
    bool native_import_bindings = true;
    size_t max_functions = 200000;
    size_t max_instructions_per_function = 200000;
};

struct LiftResult {
    bool success = false;
    std::string cpp_source;
    std::string error;
    uint32_t instructions_lifted = 0;
    uint32_t wrapped_calls_resolved = 0;
    uint32_t functions_lifted = 0;
    uint32_t basic_blocks_discovered = 0;
    uint32_t fallback_stubs = 0;
    uint32_t indirect_dispatch_sites = 0;
    std::map<std::string, uint32_t> unsupported_opcodes;
};

/**
 * Static x86 -> C++17 lifter (compiled ahead-of-time to ARM64).
 *
 * Generated code contract (see RuntimePrelude()):
 *  - Every lifted function is `void sub_XXXXXXXX(macky_lifted::X86State&)`, entered with the
 *    return address on the guest stack, exactly like a CALL.
 *  - Code the lifter cannot or should not translate calls `s.interp(s, eip, frame_esp)`: the
 *    interpreter runs from eip until the RET that pops the return address at frame_esp, then the
 *    lifted function returns. Indirect calls/jumps to unknown targets use the same hook.
 *  - Imports without a native binding call `s.import_call(s, iat_va, "DLL!Name")` with the return
 *    address already pushed; the hook behaves like the import (pops it and stdcall arguments).
 *  - Exported: `uint32_t NAME(uint8_t* guest_mem, uint32_t stack_top)`,
 *    `uint32_t NAME_with_state(macky_lifted::X86State*)` and
 *    `bool NAME_call(macky_lifted::X86State*, uint32_t va)` (runs a lifted function if known).
 */
class X86StaticLifter {
public:
    LiftResult LiftEntryFunction(const PeImage& pe, const std::string& function_name = "recompiled_entry",
                                 const LiftOptions& options = {});
    LiftResult LiftAtVa(const PeImage& pe, uint32_t start_va, const std::string& function_name = "sub_entry",
                        const LiftOptions& options = {});
    /** Entry point + coverage-called functions + options.extra_roots, all in one translation unit. */
    LiftResult LiftProgram(const PeImage& pe, const std::string& function_name, const LiftOptions& options);

    /** Function + basic-block discovery only (static walk, refined by coverage). */
    X86ProgramCfg BuildCfg(const PeImage& pe, const std::vector<uint32_t>& roots, const LiftOptions& options = {});

    /** Definition of macky_lifted::X86State shared by every lifted source and its host runtime. */
    static std::string RuntimePrelude();
};

} // namespace macky
