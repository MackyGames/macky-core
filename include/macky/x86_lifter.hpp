#pragma once

#include "macky/pe_loader.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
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
    /** edges.txt contents; appended (deduplicated). Unknown kinds and call/icall self-edges (an
     *  import retried at its CALL, not a function entry) are skipped and counted. */
    bool ParseEdges(const std::string& text, std::string* error = nullptr);
    /**
     * Drops call/icall edges the exe's bytes prove impossible, counted in SkippedEdgeLines():
     *  - a direct `call rel32` that "arrived" anywhere but its target;
     *  - an arrival at the return address of a `call rel32` into from_va.
     * Recorders older than the fix wrote both when the callee ran as lifted ARM64 code (the
     * interpreter saw its entry, then the caller's return address). Returns how many it dropped.
     * LoadFromDirectory(dir, pe) applies it.
     */
    size_t DropImpossibleCalls(const PeImage& pe);

    /** Builders for tests and tools. MarkExecuted needs SetExecBits / Reset first. */
    void Reset(uint32_t image_base, uint32_t size_of_image);
    void MarkExecuted(uint32_t va);
    void AddEdge(CoverageEdgeKind kind, uint32_t from_va, uint32_t to_va);

    bool HasExecBits() const { return !bits_.empty(); }
    /** Keeps the edges, drops exec.bin: lifting then covers every statically reachable byte while
     *  indirect targets and return arrivals still come from the edges (macky_recomp --static). */
    void ClearExecBits() { bits_.clear(); }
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
    /** Some RET arrived at va (a call's return site, or the target of a push/ret jump). */
    bool IsReturnArrival(uint32_t va) const { return ret_arrivals_.count(va) != 0; }
    /** Where the RET at site_va went, sorted. */
    std::vector<uint32_t> ReturnTargets(uint32_t site_va) const;

private:
    void IndexEdges();

    uint32_t image_base_ = 0;
    uint32_t size_of_image_ = 0;
    std::vector<uint8_t> bits_;
    std::vector<CoverageEdge> edges_;               // sorted, unique
    std::multimap<uint32_t, uint32_t> indirect_;    // site -> target (icall + ijmp)
    std::set<uint32_t> ret_arrivals_;               // to_va of every ret edge
    std::multimap<uint32_t, uint32_t> ret_from_;    // ret site -> target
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
    /**
     * When non-empty, only code inside these [begin, end) VA ranges is lifted: functions outside
     * are never discovered and instructions outside become interpreter stubs. Keeps sections the
     * game decrypts or virtualizes at run time (.securom, Stext...) in the interpreter.
     */
    std::vector<std::pair<uint32_t, uint32_t>> lift_ranges;
    /**
     * Code lifted from these [begin, end) ranges is compared with guest memory every time its
     * function is entered: the bytes the lifter read from the exe, against what the game would
     * execute now. On any difference that call runs in the interpreter instead. For sections
     * whose code the exe ships in clear but could rewrite at run time (.securom).
     */
    std::vector<std::pair<uint32_t, uint32_t>> verify_ranges;
    /**
     * Complement of another module (macky_recomp --complement-of): the sorted native entries of that base
     * module. They are function boundaries here but are never lifted; calls and jumps to them run the base
     * module's code directly (macky_module_set_base), with the same X86State.
     */
    std::vector<uint32_t> base_entries;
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
    uint32_t push_transfers = 0;     // push/ret and push/jmp sequences lifted as calls or jumps
    uint32_t call_like_returns = 0;  // RETs into the next instruction (computed calls)
    uint32_t verified_functions = 0; // functions with code in LiftOptions::verify_ranges
    uint32_t preempt_points = 0;     // loop back-edges with a host time-slice check (MACKY_LX_PREEMPT)
    std::map<std::string, uint32_t> unsupported_opcodes;
};

/** Control-flow shape of one instruction, for static discovery (x86_static_discovery.hpp). */
struct X86InsnShape {
    enum class Kind : uint8_t {
        Invalid,      // undecodable, truncated or an opcode the lifter does not translate
        Next,         // falls through
        Call,         // call rel32 (target)
        IndirectCall, // call r/m32
        ImportCall,   // call [IAT]
        Jump,         // jmp rel (target)
        CondJump,     // jcc / loop / jecxz (target, falls through too)
        IndirectJump, // jmp r/m32
        ImportJump,   // jmp [IAT]
        Return,       // ret / ret imm16
        Stop,         // int3, hlt, ud2, int n: the path ends (padding after a no-return call)
    };
    Kind kind = Kind::Invalid;
    uint32_t len = 0;
    uint32_t target = 0;
};

/** Decodes the instruction at va with the lifter's own decoder (what it can lift is what is valid). */
X86InsnShape X86DecodeShape(const PeImage& pe, uint32_t va);

/**
 * Number of entries of the switch table read by the `jmp [4*idx + table]` at jmp_va, from the
 * bounds check MSVC writes right before it (`cmp idx, N; ja default`): N + 1. 0 when there is no
 * such check (a byte-indexed table, or another compiler's code).
 */
uint32_t X86JumpTableBound(const PeImage& pe, uint32_t jmp_va);

/**
 * A lifted program split into translation units that compile in parallel and link into one
 * loadable module (see X86StaticLifter::LiftModule):
 *   module_common.hpp  RuntimePrelude() + declarations of every lifted function
 *   chunk_N.cpp        `#include "module_common.hpp"` + the bodies of a slice of functions
 *   dispatch.cpp       lifted_dispatch + the module ABI, extern "C" with default visibility:
 *                        uint32_t macky_module_abi_version();
 *                        size_t macky_module_entry_count();
 *                        const uint32_t* macky_module_entries();   // sorted, native entry blocks
 *                        bool macky_module_call(macky_lifted::X86State*, uint32_t va);
 *                        uint32_t macky_module_image_hash();       // ImageCodeHash of its exe
 *                      and, only in a complement (LiftOptions::base_entries):
 *                        uint32_t macky_module_base_hash();        // EntriesHash of its base module
 *                        void macky_module_set_base(bool (*)(macky_lifted::X86State*, uint32_t va));
 * Build with -fvisibility=hidden so only those symbols are exported.
 */
struct LiftedModuleSources {
    bool success = false;
    std::string error;
    std::string common_header;
    std::vector<std::string> chunks;
    std::string dispatch_source;
    std::vector<uint32_t> entries; // functions whose entry block is native (what the host registers)
    LiftResult stats;              // counters only; cpp_source stays empty
    X86ProgramCfg cfg;             // what was discovered (per-function fallback blocks...)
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
 *  - Every backward jump inside a function (a loop) first checks s.icount >= s.preempt_at and
 *    then calls `s.preempt(s)`: the host's time slice (other guest threads run meanwhile).
 *  - Inside a body eax..edi and the guest base live in locals (MACKY_LX_ENTER, emitted after
 *    RuntimePrelude() and outside the ABI hash); s.eax..s.edi are only valid at the boundaries
 *    above and at return (MACKY_LX_SAVE before, MACKY_LX_LOAD after).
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

    /** Every root (no entry point added) as a chunked module; functions_per_chunk >= 1. */
    LiftedModuleSources LiftModule(const PeImage& pe, const std::vector<uint32_t>& roots, const LiftOptions& options,
                                   size_t functions_per_chunk = 250);
    /** Hash of RuntimePrelude(): a module built against another X86State layout is rejected. */
    static uint32_t ModuleAbiVersion();
    /** Hash of a module's entry list: ties a complement to the base module it was built against. */
    static uint32_t EntriesHash(const uint32_t* entries, size_t count);
    /** Hash of the image base and the raw bytes of every executable section: ties a module to its exe. */
    static uint32_t ImageCodeHash(const PeImage& pe);

    /** Function + basic-block discovery only (static walk, refined by coverage). */
    X86ProgramCfg BuildCfg(const PeImage& pe, const std::vector<uint32_t>& roots, const LiftOptions& options = {});

    /** Definition of macky_lifted::X86State shared by every lifted source and its host runtime. */
    static std::string RuntimePrelude();
};

} // namespace macky
