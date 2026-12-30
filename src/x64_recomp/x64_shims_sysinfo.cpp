// kernel32 processor topology for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_sysinfo.hpp"

#include <mach/mach.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint64_t kTebLastError = 0x68;

constexpr uint32_t kRelCore = 0, kRelNuma = 1, kRelCache = 2, kRelPackage = 3, kRelGroup = 4, kRelAll = 0xFFFF;
constexpr uint16_t kAllGroups = 0xFFFF;
// Nominal associativity: sysctl does not report it, and 0 would break set-count arithmetic in the guest.
constexpr uint8_t kNominalWays = 8;

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(ex.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

uint64_t ReadSysctl(const std::string& name) {
    uint64_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname(name.c_str(), &v, &len, nullptr, 0) != 0) return 0;
    if (len == 4) { uint32_t w; std::memcpy(&w, &v, 4); return w; }
    return v;
}

// ---- memory ---------------------------------------------------------------------------------------

constexpr uint64_t kTotalVirtualX64 = 0x00007FFFFFFE0000ull; // user address space of Windows x64 (128 TiB - 128 KiB)
constexpr uint64_t kPageFileFloor = 4ull << 30;               // macOS swap grows on demand; never report less than this

struct MemSnapshot {
    uint64_t total_phys, avail_phys, total_page_file, avail_page_file, total_virtual, avail_virtual;
    uint32_t load;
};

// Real numbers from the Mac: hw.memsize, host_statistics64 (free + inactive + speculative + purgeable, what the
// system can hand out without paging), vm.swapusage and the task's own virtual size.
MemSnapshot QueryMemory() {
    MemSnapshot m{};
    m.total_phys = ReadSysctl("hw.memsize");
    if (m.total_phys == 0) m.total_phys = 8ull << 30;
    vm_statistics64_data_t vs{};
    mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    uint64_t avail = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vs), &cnt) == KERN_SUCCESS) {
        vm_size_t page = 0;
        host_page_size(mach_host_self(), &page);
        if (page == 0) page = 16384;
        avail = (static_cast<uint64_t>(vs.free_count) + vs.inactive_count + vs.speculative_count + vs.purgeable_count) * page;
    } else {
        avail = m.total_phys / 2;
    }
    m.avail_phys = std::min(avail, m.total_phys);
    xsw_usage sw{};
    size_t swlen = sizeof(sw);
    uint64_t swap_total = 0, swap_avail = 0;
    if (sysctlbyname("vm.swapusage", &sw, &swlen, nullptr, 0) == 0) { swap_total = sw.xsu_total; swap_avail = sw.xsu_avail; }
    const uint64_t page_total = std::max(swap_total, kPageFileFloor);
    const uint64_t page_avail = std::min(swap_avail, swap_total) + (page_total - std::min(swap_total, page_total)); // the floor counts as free
    m.total_page_file = m.total_phys + page_total;
    m.avail_page_file = std::min(m.total_page_file, m.avail_phys + page_avail);
    m.total_virtual = kTotalVirtualX64;
    task_vm_info_data_t ti{};
    mach_msg_type_number_t tcnt = TASK_VM_INFO_COUNT;
    uint64_t used_virtual = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&ti), &tcnt) == KERN_SUCCESS) used_virtual = ti.virtual_size;
    m.avail_virtual = m.total_virtual - std::min(used_virtual, m.total_virtual);
    m.load = static_cast<uint32_t>((m.total_phys - m.avail_phys) * 100 / m.total_phys);
    if (m.load > 100) m.load = 100;
    return m;
}

// ---- flattened plan -------------------------------------------------------------------------------

struct Core {
    uint32_t first_lp, lps;
    uint8_t efficiency;
    uint32_t l1i, l1d, cluster;
};
struct Cluster {
    uint64_t mask;
    uint32_t l2;
    std::vector<uint32_t> cores;
};
struct Plan {
    std::vector<Core> cores;
    std::vector<Cluster> clusters;
    uint32_t lps = 0;
    uint64_t all_mask = 0;
    uint32_t line_size = 64, l3 = 0;
};

uint64_t RangeMask(uint32_t first, uint32_t n) {
    uint64_t m = 0;
    for (uint32_t i = 0; i < n; ++i) m |= 1ull << (first + i);
    return m;
}

Plan BuildPlan(const X64CpuTopology& t) {
    Plan p;
    p.line_size = t.line_size;
    const size_t nlevels = t.levels.size();
    for (size_t li = 0; li < nlevels; ++li) {
        const X64CpuLevel& lv = t.levels[li];
        // Windows hybrid: the highest EfficiencyClass is the most performant.
        const uint8_t eff = static_cast<uint8_t>(nlevels - 1 - li);
        const uint32_t per = lv.cores_per_l2 ? lv.cores_per_l2 : std::max(1u, lv.cores);
        p.l3 = std::max(p.l3, lv.l3);
        uint32_t in_cluster = per; // forces a new cluster for the first core
        for (uint32_t c = 0; c < lv.cores; ++c) {
            const uint32_t tpc = std::max(1u, lv.threads_per_core);
            if (p.lps + tpc > 64) break; // one processor group
            if (in_cluster >= per) {
                p.clusters.push_back({0, lv.l2, {}});
                in_cluster = 0;
            }
            ++in_cluster;
            Core core{p.lps, tpc, eff, lv.l1i, lv.l1d, static_cast<uint32_t>(p.clusters.size() - 1)};
            p.clusters.back().mask |= RangeMask(core.first_lp, tpc);
            p.clusters.back().cores.push_back(static_cast<uint32_t>(p.cores.size()));
            p.cores.push_back(core);
            p.lps += tpc;
        }
    }
    p.all_mask = p.lps >= 64 ? ~0ull : ((1ull << p.lps) - 1);
    return p;
}

// ---- record builders ------------------------------------------------------------------------------

struct Buf {
    std::vector<uint8_t> b;
    size_t Begin(size_t size) { b.resize(b.size() + size, 0); return b.size() - size; }
    template <class T> void Put(size_t at, T v) { std::memcpy(&b[at], &v, sizeof(T)); }
};

// SYSTEM_LOGICAL_PROCESSOR_INFORMATION (x64): ProcessorMask(8) Relationship(4) pad(4) union(16) = 32 bytes.
void AddLegacy(Buf& o, uint64_t mask, uint32_t rel) {
    const size_t at = o.Begin(32);
    o.Put<uint64_t>(at, mask);
    o.Put<uint32_t>(at + 8, rel);
}
void AddLegacyCache(Buf& o, uint64_t mask, uint8_t level, uint32_t size, uint32_t line, uint32_t type) {
    const size_t at = o.Begin(32);
    o.Put<uint64_t>(at, mask);
    o.Put<uint32_t>(at + 8, kRelCache);
    o.Put<uint8_t>(at + 16, level);
    o.Put<uint8_t>(at + 17, kNominalWays);
    o.Put<uint16_t>(at + 18, static_cast<uint16_t>(line));
    o.Put<uint32_t>(at + 20, size);
    o.Put<uint32_t>(at + 24, type);
}

Buf BuildLegacy(const Plan& p) {
    Buf o;
    for (const Cluster& cl : p.clusters) {
        for (uint32_t ci : cl.cores) {
            const Core& c = p.cores[ci];
            const uint64_t m = RangeMask(c.first_lp, c.lps);
            AddLegacy(o, m, kRelCore);
            o.Put<uint8_t>(o.b.size() - 32 + 16, c.lps > 1 ? 1 : 0); // ProcessorCore.Flags (LTP_PC_SMT)
            if (c.l1d) AddLegacyCache(o, m, 1, c.l1d, p.line_size, 2); // CacheData
            if (c.l1i) AddLegacyCache(o, m, 1, c.l1i, p.line_size, 1); // CacheInstruction
        }
        if (cl.l2) AddLegacyCache(o, cl.mask, 2, cl.l2, p.line_size, 0); // CacheUnified
    }
    if (p.l3) AddLegacyCache(o, p.all_mask, 3, p.l3, p.line_size, 0);
    AddLegacy(o, p.all_mask, kRelNuma);
    o.Put<uint32_t>(o.b.size() - 32 + 16, 0); // NodeNumber
    AddLegacy(o, p.all_mask, kRelPackage);
    return o;
}

// GROUP_AFFINITY at `at`: Mask(8) Group(2) Reserved(6).
void PutAffinity(Buf& o, size_t at, uint64_t mask) { o.Put<uint64_t>(at, mask); }

// SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX: Relationship(4) Size(4) union. Processor / NUMA records are 48
// bytes, cache records 56, group 80 (one PROCESSOR_GROUP_INFO).
void AddProcessor(Buf& o, uint32_t rel, uint8_t flags, uint8_t eff, uint64_t mask) {
    const size_t at = o.Begin(48);
    o.Put<uint32_t>(at, rel);
    o.Put<uint32_t>(at + 4, 48);
    o.Put<uint8_t>(at + 8, flags);
    o.Put<uint8_t>(at + 9, eff);
    o.Put<uint16_t>(at + 8 + 22, 1); // GroupCount
    PutAffinity(o, at + 8 + 24, mask);
}
void AddNuma(Buf& o, uint64_t mask) {
    const size_t at = o.Begin(48);
    o.Put<uint32_t>(at, kRelNuma);
    o.Put<uint32_t>(at + 4, 48);
    o.Put<uint32_t>(at + 8, 0);      // NodeNumber
    o.Put<uint16_t>(at + 8 + 22, 1); // GroupCount
    PutAffinity(o, at + 8 + 24, mask);
}
void AddCacheEx(Buf& o, uint8_t level, uint32_t size, uint32_t line, uint32_t type, uint64_t mask) {
    const size_t at = o.Begin(56);
    o.Put<uint32_t>(at, kRelCache);
    o.Put<uint32_t>(at + 4, 56);
    o.Put<uint8_t>(at + 8, level);
    o.Put<uint8_t>(at + 9, kNominalWays);
    o.Put<uint16_t>(at + 10, static_cast<uint16_t>(line));
    o.Put<uint32_t>(at + 12, size);
    o.Put<uint32_t>(at + 16, type);
    o.Put<uint16_t>(at + 8 + 30, 1); // GroupCount
    PutAffinity(o, at + 8 + 32, mask);
}
void AddGroup(Buf& o, uint32_t lps, uint64_t mask) {
    const size_t at = o.Begin(80);
    o.Put<uint32_t>(at, kRelGroup);
    o.Put<uint32_t>(at + 4, 80);
    o.Put<uint16_t>(at + 8, 1);  // MaximumGroupCount
    o.Put<uint16_t>(at + 10, 1); // ActiveGroupCount
    o.Put<uint8_t>(at + 8 + 24, static_cast<uint8_t>(lps)); // MaximumProcessorCount
    o.Put<uint8_t>(at + 8 + 25, static_cast<uint8_t>(lps)); // ActiveProcessorCount
    o.Put<uint64_t>(at + 8 + 24 + 40, mask);                // ActiveProcessorMask
}

bool BuildEx(const Plan& p, uint32_t rel, Buf& o) {
    const bool all = rel == kRelAll;
    if (!all && rel != kRelCore && rel != kRelNuma && rel != kRelCache && rel != kRelPackage && rel != kRelGroup) return false;
    if (all || rel == kRelCore || rel == kRelCache) {
        for (const Cluster& cl : p.clusters) {
            for (uint32_t ci : cl.cores) {
                const Core& c = p.cores[ci];
                const uint64_t m = RangeMask(c.first_lp, c.lps);
                if (all || rel == kRelCore) AddProcessor(o, kRelCore, c.lps > 1 ? 1 : 0, c.efficiency, m);
                if (all || rel == kRelCache) {
                    if (c.l1d) AddCacheEx(o, 1, c.l1d, p.line_size, 2, m);
                    if (c.l1i) AddCacheEx(o, 1, c.l1i, p.line_size, 1, m);
                }
            }
            if ((all || rel == kRelCache) && cl.l2) AddCacheEx(o, 2, cl.l2, p.line_size, 0, cl.mask);
        }
        if ((all || rel == kRelCache) && p.l3) AddCacheEx(o, 3, p.l3, p.line_size, 0, p.all_mask);
    }
    if (all || rel == kRelNuma) AddNuma(o, p.all_mask);
    if (all || rel == kRelPackage) {
        AddProcessor(o, kRelPackage, 0, 0, p.all_mask);
    }
    if (all || rel == kRelGroup) AddGroup(o, p.lps, p.all_mask);
    return true;
}

// Shared tail of both APIs: BOOL f(buffer, PDWORD length) with the Windows size negotiation.
bool Deliver(X64CpuState& cpu, X64HybridExecutor& e, const Buf& o, uint64_t buffer, uint64_t len_p) {
    uint32_t have = 0;
    if (len_p == 0 || !e.ReadU32(len_p, have)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
    const uint32_t need = static_cast<uint32_t>(o.b.size());
    if (buffer == 0 || have < need) {
        e.WriteU32(len_p, need);
        SetLastError(e, kErrorInsufficientBuffer);
        Ret(cpu, 0);
        return true;
    }
    if (!e.WriteMem(buffer, o.b.data(), o.b.size())) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
    e.WriteU32(len_p, need);
    Ret(cpu, 1);
    return true;
}

} // namespace

uint32_t X64CpuTopology::LogicalProcessors() const { return BuildPlan(*this).lps; }

X64CpuTopology QueryHostCpuTopology() {
    X64CpuTopology t;
    t.line_size = static_cast<uint32_t>(ReadSysctl("hw.cachelinesize"));
    if (t.line_size == 0) t.line_size = 64;
    const uint64_t levels = ReadSysctl("hw.nperflevels");
    for (uint64_t i = 0; i < levels; ++i) {
        const std::string pre = "hw.perflevel" + std::to_string(i) + ".";
        X64CpuLevel lv;
        lv.cores = static_cast<uint32_t>(ReadSysctl(pre + "physicalcpu"));
        const uint32_t logical = static_cast<uint32_t>(ReadSysctl(pre + "logicalcpu"));
        lv.threads_per_core = lv.cores && logical >= lv.cores ? std::max(1u, logical / lv.cores) : 1;
        lv.l1i = static_cast<uint32_t>(ReadSysctl(pre + "l1icachesize"));
        lv.l1d = static_cast<uint32_t>(ReadSysctl(pre + "l1dcachesize"));
        lv.l2 = static_cast<uint32_t>(ReadSysctl(pre + "l2cachesize"));
        lv.cores_per_l2 = static_cast<uint32_t>(ReadSysctl(pre + "cpusperl2"));
        lv.l3 = static_cast<uint32_t>(ReadSysctl(pre + "l3cachesize"));
        if (lv.cores) t.levels.push_back(lv);
    }
    if (t.levels.empty()) { // Intel Macs: one class of cores, possibly SMT
        X64CpuLevel lv;
        lv.cores = static_cast<uint32_t>(ReadSysctl("hw.physicalcpu"));
        const uint32_t logical = static_cast<uint32_t>(ReadSysctl("hw.logicalcpu"));
        if (lv.cores == 0) lv.cores = std::max(1u, logical);
        lv.threads_per_core = std::max(1u, logical / lv.cores);
        lv.l1i = static_cast<uint32_t>(ReadSysctl("hw.l1icachesize"));
        lv.l1d = static_cast<uint32_t>(ReadSysctl("hw.l1dcachesize"));
        lv.l2 = static_cast<uint32_t>(ReadSysctl("hw.l2cachesize"));
        lv.l3 = static_cast<uint32_t>(ReadSysctl("hw.l3cachesize"));
        t.levels.push_back(lv);
    }
    return t;
}

void RegisterX64SysinfoShims(X64HybridExecutor& ex, std::optional<X64CpuTopology> topology) {
    auto plan = std::make_shared<Plan>(BuildPlan(topology ? *topology : QueryHostCpuTopology()));
    if (plan->lps == 0) *plan = BuildPlan(X64CpuTopology{{X64CpuLevel{1, 1, 0, 0, 0, 0, 0}}, 64});

    // BOOL GetLogicalProcessorInformation(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION Buffer, PDWORD ReturnedLength)
    ex.RegisterImport("GetLogicalProcessorInformation", [plan](X64CpuState& cpu, X64HybridExecutor& e) {
        return Deliver(cpu, e, BuildLegacy(*plan), e.Arg(0), e.Arg(1));
    });
    // BOOL GetLogicalProcessorInformationEx(LOGICAL_PROCESSOR_RELATIONSHIP, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD)
    ex.RegisterImport("GetLogicalProcessorInformationEx", [plan](X64CpuState& cpu, X64HybridExecutor& e) {
        Buf o;
        if (!BuildEx(*plan, static_cast<uint32_t>(e.Arg(0)), o)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        return Deliver(cpu, e, o, e.Arg(1), e.Arg(2));
    });
    // DWORD GetActiveProcessorCount(WORD GroupNumber) / GetMaximumProcessorCount: one group, 0 for any other.
    auto count = [plan](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint16_t g = static_cast<uint16_t>(e.Arg(0));
        Ret(cpu, g == kAllGroups || g == 0 ? plan->lps : 0);
        return true;
    };
    ex.RegisterImport("GetActiveProcessorCount", count);
    ex.RegisterImport("GetMaximumProcessorCount", count);
    ex.RegisterImport("GetActiveProcessorGroupCount", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 1); return true; });
    ex.RegisterImport("GetMaximumProcessorGroupCount", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 1); return true; });
    // BOOL GetNumaHighestNodeNumber(PULONG HighestNodeNumber)
    ex.RegisterImport("GetNumaHighestNodeNumber", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.WriteU32(e.Arg(0), 0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    // BOOL GetNumaNodeProcessorMask(UCHAR Node, PULONGLONG ProcessorMask)
    ex.RegisterImport("GetNumaNodeProcessorMask", [plan](X64CpuState& cpu, X64HybridExecutor& e) {
        if ((e.Arg(0) & 0xFF) != 0 || !e.WriteU64(e.Arg(1), plan->all_mask)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        Ret(cpu, 1);
        return true;
    });
    // GROUP_AFFINITY (16 bytes: uint64_t Mask, uint16_t Group, uint16_t Reserved[3]).
    auto write_ga = [plan](X64HybridExecutor& e, uint64_t va, uint64_t mask) {
        return e.WriteU64(va, mask ? mask : plan->all_mask) && e.WriteU64(va + 8, 0);
    };
    ex.RegisterImport("GetThreadGroupAffinity", [write_ga, plan](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.Arg(1) || !write_ga(e, e.Arg(1), plan->all_mask)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("SetThreadGroupAffinity", [write_ga, plan](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.Arg(1)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        if (e.Arg(2) && !write_ga(e, e.Arg(2), plan->all_mask)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("GetProcessGroupAffinity", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint16_t cnt = 0;
        if (!e.Arg(1) || !e.ReadMem(e.Arg(1), &cnt, 2)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const uint16_t one = 1, zero = 0;
        if (cnt < 1 || !e.Arg(2)) {
            e.WriteMem(e.Arg(1), &one, 2);
            SetLastError(e, 122); // ERROR_INSUFFICIENT_BUFFER
            Ret(cpu, 0);
            return true;
        }
        e.WriteMem(e.Arg(1), &one, 2);
        e.WriteMem(e.Arg(2), &zero, 2);
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("GetNumaNodeProcessorMaskEx", [write_ga, plan](X64CpuState& cpu, X64HybridExecutor& e) {
        if ((e.Arg(0) & 0xFFFF) != 0 || !e.Arg(1) || !write_ga(e, e.Arg(1), plan->all_mask)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("GetNumaProcessorNodeEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint16_t zero = 0;
        if (!e.Arg(0) || !e.Arg(1) || !e.WriteMem(e.Arg(1), &zero, 2)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("GetNumaProximityNodeEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint16_t zero = 0;
        if (!e.Arg(1) || !e.WriteMem(e.Arg(1), &zero, 2)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("GetThreadIdealProcessorEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.Arg(1) || !e.WriteU32(e.Arg(1), 0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("SetThreadIdealProcessorEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!e.Arg(1)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        if (e.Arg(2) && !e.WriteU32(e.Arg(2), 0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    ex.RegisterImport("SetThreadAffinityMask", [plan](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, plan->all_mask); return true; });
    ex.RegisterImport("SetProcessAffinityMask", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 1); return true; });
    ex.RegisterImport("GetCurrentProcessorNumber", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    ex.RegisterImport("GetCurrentProcessorNumberEx", [](X64CpuState&, X64HybridExecutor& e) {
        if (e.Arg(0)) e.WriteU32(e.Arg(0), 0);
        return true;
    });

    // BOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX): 64 bytes, dwLength must be exactly 64.
    ex.RegisterImport("GlobalMemoryStatusEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint32_t len = 0;
        if (e.Arg(0) == 0 || !e.ReadU32(e.Arg(0), len) || len != 64) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const MemSnapshot m = QueryMemory();
        uint8_t b[64] = {};
        auto put64 = [&](size_t at, uint64_t v) { std::memcpy(b + at, &v, 8); };
        std::memcpy(b, &len, 4);
        std::memcpy(b + 4, &m.load, 4);
        put64(0x08, m.total_phys);
        put64(0x10, m.avail_phys);
        put64(0x18, m.total_page_file);
        put64(0x20, m.avail_page_file);
        put64(0x28, m.total_virtual);
        put64(0x30, m.avail_virtual);
        put64(0x38, 0); // ullAvailExtendedVirtual
        if (!e.WriteMem(e.Arg(0), b, sizeof(b))) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
    // VOID GlobalMemoryStatus(LPMEMORYSTATUS): legacy layout, SIZE_T fields are 8 bytes on x64 (56 bytes).
    ex.RegisterImport("GlobalMemoryStatus", [](X64CpuState&, X64HybridExecutor& e) {
        if (e.Arg(0) == 0) return true;
        const MemSnapshot m = QueryMemory();
        uint8_t b[56] = {};
        const uint32_t len = sizeof(b);
        std::memcpy(b, &len, 4);
        std::memcpy(b + 4, &m.load, 4);
        const uint64_t f[6] = {m.total_phys, m.avail_phys, m.total_page_file, m.avail_page_file, m.total_virtual, m.avail_virtual};
        std::memcpy(b + 8, f, sizeof(f));
        e.WriteMem(e.Arg(0), b, sizeof(b));
        return true;
    });
    // BOOL GetPhysicallyInstalledSystemMemory(PULONGLONG TotalMemoryInKilobytes)
    ex.RegisterImport("GetPhysicallyInstalledSystemMemory", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(0) == 0 || !e.WriteU64(e.Arg(0), QueryMemory().total_phys / 1024)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, 1);
        return true;
    });
}

} // namespace macky
