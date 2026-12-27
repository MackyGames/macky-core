#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace macky {

// CPU layout as the guest sees it. Levels go from the most performant (hybrid P cores) to the least (E cores);
// a machine with one kind of core has a single level.
struct X64CpuLevel {
    uint32_t cores = 0;           // physical cores of this class
    uint32_t threads_per_core = 1; // 1 on Apple Silicon (no SMT)
    uint32_t l1i = 0, l1d = 0;    // bytes, per core
    uint32_t l2 = 0;              // bytes, per cluster
    uint32_t cores_per_l2 = 0;    // cores sharing one L2 (0 = one cluster for the whole level)
    uint32_t l3 = 0;              // bytes, shared by the package (0 = none reported)
};

struct X64CpuTopology {
    std::vector<X64CpuLevel> levels;
    uint32_t line_size = 64;
    uint32_t LogicalProcessors() const; // capped at 64 (one processor group), like GetSystemInfo
};

// Reads the host with sysctl (hw.perflevelN.*, hw.cachelinesize, hw.logicalcpu).
X64CpuTopology QueryHostCpuTopology();

/**
 * kernel32 processor topology for PE32+ guests, built from the real host:
 *  - GetLogicalProcessorInformation (32-byte records: core, L1 data/instruction per core, L2 per cluster, NUMA
 *    node, package) and GetLogicalProcessorInformationEx (RelationProcessorCore / NumaNode / Cache / Package /
 *    Group / All; EfficiencyClass 1 on P cores, 0 on E cores). FALSE + ERROR_INSUFFICIENT_BUFFER with the length
 *    required when the buffer is NULL or small.
 *  - GetActiveProcessorCount, GetMaximumProcessorCount, GetActiveProcessorGroupCount,
 *    GetMaximumProcessorGroupCount, GetNumaHighestNodeNumber, GetNumaNodeProcessorMask.
 *  - GlobalMemoryStatusEx (64 bytes, dwLength must be 64), GlobalMemoryStatus and
 *    GetPhysicallyInstalledSystemMemory from the Mac's real memory (hw.memsize, host_statistics64, vm.swapusage).
 * One package, one NUMA node, one processor group. `topology` overrides the host reading (tests).
 */
void RegisterX64SysinfoShims(X64HybridExecutor& ex, std::optional<X64CpuTopology> topology = std::nullopt);

} // namespace macky
